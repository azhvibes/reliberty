#include <stdafx.h>
#include "command_processor.h"

#include <cpu/guest_thread.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/logger.h>
#include <gpu/video.h>
#include <gpu/display_sync.h>

#include <array>
#include <memory>
#include <unordered_map>
#include <xxhash.h>
#include <filesystem>
#include <fstream>
#include <vector>
#include <atomic>
#include <thread>
#include <reports/crash_report.h>

namespace GpuCP
{
namespace
{
    // GPU registers are memory mapped at 0x7FC80000 (register index * 4). Here that is plain guest
    // memory, so the game's own MMIO reads/writes and this command processor share it directly.
    constexpr uint32_t kMmioBase = 0x7FC80000;
    constexpr uint32_t kRegisterCount = 0x6000;

    constexpr uint32_t REG_CP_RB_WPTR = 0x01C5;
    constexpr uint32_t REG_SCRATCH_UMSK = 0x01DC;
    constexpr uint32_t REG_SCRATCH_ADDR = 0x01DD;
    constexpr uint32_t REG_SCRATCH_REG0 = 0x0578;
    constexpr uint32_t REG_SCRATCH_REG7 = 0x057F;
    constexpr uint32_t REG_COHER_STATUS_HOST = 0x0A2F;

    // PM4 type 3 opcodes (Xenos).
    enum : uint32_t
    {
        PM4_NOP = 0x10,
        PM4_REG_RMW = 0x21,
        PM4_DRAW_INDX = 0x22,
        PM4_DRAW_INDX_2 = 0x36,
        PM4_WAIT_FOR_IDLE = 0x26,
        PM4_SET_CONSTANT = 0x2D,
        PM4_INDIRECT_BUFFER_PFD = 0x37,
        PM4_WAIT_REG_MEM = 0x3C,
        PM4_MEM_WRITE = 0x3D,
        PM4_REG_TO_MEM = 0x3E,
        PM4_INDIRECT_BUFFER = 0x3F,
        PM4_IM_LOAD = 0x27,
        PM4_LOAD_ALU_CONSTANT = 0x2F,
        PM4_IM_LOAD_IMMEDIATE = 0x2B,
        PM4_COND_WRITE = 0x45,
        PM4_EVENT_WRITE = 0x46,
        PM4_ME_INIT = 0x48,
        PM4_INTERRUPT = 0x54,
        PM4_SET_CONSTANT2 = 0x55,
        PM4_EVENT_WRITE_SHD = 0x58,
        PM4_EVENT_WRITE_CFL = 0x59,
        PM4_EVENT_WRITE_EXT = 0x5A,
        PM4_EVENT_WRITE_ZPD = 0x5B,
        PM4_SET_BIN_MASK = 0x50,
        PM4_SET_BIN_SELECT = 0x51,
        PM4_SET_BIN_MASK_LO = 0x60,
        PM4_SET_BIN_MASK_HI = 0x61,
        PM4_SET_BIN_SELECT_LO = 0x62,
        PM4_SET_BIN_SELECT_HI = 0x63,
    };

    uint32_t g_vertexShaderAddress = 0;
    uint32_t g_pixelShaderAddress = 0;
    std::atomic<uint32_t> g_lastResolveAddress{ 0 };

    std::mutex g_shaderMapMutex;
    std::unordered_map<uint32_t, std::shared_ptr<std::vector<uint8_t>>> g_microcodeToContainer;
    std::shared_ptr<std::vector<uint8_t>> MatchByContent(const uint32_t* microcode, uint32_t sizeDwords);
    std::atomic<uint32_t> g_shaderLoadHits{ 0 };
    std::atomic<uint32_t> g_shaderLoadMisses{ 0 };
    const uint32_t* g_vertexShaderImmediate = nullptr;
    const uint32_t* g_pixelShaderImmediate = nullptr;
    uint32_t g_vertexShaderImmediateSize = 0, g_pixelShaderImmediateSize = 0;
    std::atomic<uint32_t> g_immediateMatched{ 0 };
    std::atomic<uint32_t> g_immediateUnmatched{ 0 };

    // Predicated tiling: type 3 packets with bit 0 set only execute when (bin select & bin mask)
    // is non-zero. D3D uses this to run per-tile work (including CPU callback interrupts) once.
    uint64_t g_binMask = ~0ull;
    uint64_t g_binSelect = ~0ull;
    std::atomic<uint32_t> g_predicatedSkips{ 0 };
    bool g_packetTrace = false;
    // Display gamma ramp (DC_LUT), see WriteRegister.
    std::mutex g_gammaRampMutex;
    uint32_t g_gammaRamp[256]{};
    uint32_t g_gammaRampIndex = 0, g_gammaRampGeneration = 0;
    bool g_gammaRampValid = false, g_gammaRampDirty = false;
    // Constant loads seen in a traced frame, compared again with memory at the frame's swap.
    struct ConstantLoadCheck { uint32_t address, sizeDwords; std::vector<uint32_t> data; };
    std::vector<ConstantLoadCheck> g_constantLoadChecks;

    std::atomic<uint32_t> g_ringGuest{ 0 };
    std::atomic<uint32_t> g_ringDwords{ 0 };
    std::atomic<uint32_t> g_writebackGuest{ 0 };
    std::atomic<uint32_t> g_callback{ 0 };
    std::atomic<uint32_t> g_callbackData{ 0 };
    std::atomic<uint32_t> g_swapCounter{ 0 };
    std::atomic<bool> g_cpStarted{ false };
    std::atomic<bool> g_vblankStarted{ false };
    std::mutex g_interruptMutex;

    std::array<std::atomic<uint32_t>, 128> g_opcodeCounts{};
    std::atomic<uint32_t> g_packetCount{ 0 };
    std::atomic<uint32_t> g_interruptCount{ 0 };
    std::atomic<uint32_t> g_waitTimeouts{ 0 };
    std::atomic<uint32_t> g_queryEvents{ 0 }, g_queryEnds{ 0 };

    inline uint32_t* GuestU32(uint32_t guest)
    {
        return reinterpret_cast<uint32_t*>(g_memory.base + guest);
    }

    inline uint32_t ReadRegister(uint32_t index)
    {
        if (index >= kRegisterCount)
            return 0;
        return ByteSwap(*GuestU32(kMmioBase + index * 4));
    }

    // Xenos endian swap modes (low 2 bits of addresses in many packets).
    inline uint32_t GpuSwap(uint32_t value, uint32_t endian)
    {
        switch (endian & 3)
        {
        case 1: return ((value & 0x00FF00FFu) << 8) | ((value & 0xFF00FF00u) >> 8); // 8in16
        case 2: return ByteSwap(value);                                              // 8in32
        case 3: return (value >> 16) | (value << 16);                                 // 16in32
        default: return value;
        }
    }

    // GPU memory accesses: the GPU is little endian; the endian mode makes it store values the
    // way the (big endian) CPU expects to read them.
    inline void StoreGpu(uint32_t address, uint32_t value)
    {
        *GuestU32(GpuToGuest(address & ~3u)) = GpuSwap(value, address & 3);
    }

    inline uint32_t LoadGpu(uint32_t address)
    {
        return GpuSwap(*GuestU32(GpuToGuest(address & ~3u)), address & 3);
    }

    ConstantDirty g_constantDirty{};

    void WriteRegister(uint32_t index, uint32_t value)
    {
        if (index >= kRegisterCount)
            return;

        // Display controller gamma ramp: D3D's SetGammaRamp writes the 256-entry table of the 8 bpc
        // scanout (DC_LUT_RW_INDEX 0x1922, then DC_LUT_30_COLOR 0x1925 = 10:10:10 red/green/blue,
        // the index auto-incrementing). The presenter applies it (see GetGammaRamp).
        if (index == 0x1922)
            g_gammaRampIndex = value & 0xFF;
        else if (index == 0x1925)
        {
            std::lock_guard lock(g_gammaRampMutex);
            if (g_gammaRamp[g_gammaRampIndex] != value || !g_gammaRampValid)
            {
                g_gammaRamp[g_gammaRampIndex] = value;
                g_gammaRampDirty = true;
            }
            if (g_gammaRampIndex == 0xFF && g_gammaRampDirty)
            {
                // Last entry: the table is complete.
                g_gammaRampValid = true;
                g_gammaRampDirty = false;
                ++g_gammaRampGeneration;
                const auto channel = [&](uint32_t i, uint32_t shift) { return (g_gammaRamp[i] >> shift) & 0x3FF; };
                LOGF_IMPL(Utility, "GpuCP", "display gamma ramp #{}: red at 16/64/128/192/255 = {} {} {} {} {} (of 1023), green {} {} {}, blue {} {} {}",
                    g_gammaRampGeneration, channel(16, 20), channel(64, 20), channel(128, 20), channel(192, 20), channel(255, 20),
                    channel(64, 10), channel(128, 10), channel(192, 10), channel(64, 0), channel(128, 0), channel(192, 0));
            }
            g_gammaRampIndex = (g_gammaRampIndex + 1) & 0xFF;
        }

        if (index >= 0x4000 && index < 0x4920)
        {
            if (index < 0x4400)
                g_constantDirty.vertex |= 1ull << ((index - 0x4000) >> 4);
            else if (index < 0x4800)
                g_constantDirty.pixel |= 1ull << ((index - 0x4400) >> 4);
            else if (index < 0x4800 + 32 * 6)
                g_constantDirty.fetch |= 1u << ((index - 0x4800) / 6);
            else if (index >= 0x4900)
                g_constantDirty.booleans = true;
        }

        if (index == REG_COHER_STATUS_HOST)
            value &= ~0x80000000u; // coherency request completes immediately

        *GuestU32(kMmioBase + index * 4) = ByteSwap(value);

        if (index >= REG_SCRATCH_REG0 && index <= REG_SCRATCH_REG7)
        {
            const uint32_t scratch = index - REG_SCRATCH_REG0;
            if ((ReadRegister(REG_SCRATCH_UMSK) >> scratch) & 1)
            {
                const uint32_t address = ReadRegister(REG_SCRATCH_ADDR) + scratch * 4;
                *GuestU32(GpuToGuest(address)) = ByteSwap(value);
            }
        }
    }

    // Bulk store of big endian data into the ALU/fetch constant registers (0x4000-0x48FF), which
    // have no side effects besides the dirty tracking: one copy instead of a call per register.
    bool WriteConstantsBigEndian(uint32_t first, const uint32_t* source, uint32_t count)
    {
        if (count == 0 || first < 0x4000 || first + count > 0x4900)
            return false;
        memcpy(GuestU32(kMmioBase + first * 4), source, size_t(count) * 4);
        const uint32_t last = first + count - 1;
        auto blockMask = [](uint32_t from, uint32_t to) // inclusive block range, 0..63
        {
            return (to >= 63 ? ~0ull : ((2ull << to) - 1)) & ~((1ull << from) - 1);
        };
        if (first < 0x4400)
            g_constantDirty.vertex |= blockMask((first - 0x4000) >> 4, (std::min<uint32_t>(last, 0x43FF) - 0x4000) >> 4);
        if (last >= 0x4400 && first < 0x4800)
            g_constantDirty.pixel |= blockMask((std::max<uint32_t>(first, 0x4400) - 0x4400) >> 4, (std::min<uint32_t>(last, 0x47FF) - 0x4400) >> 4);
        if (last >= 0x4800)
        {
            const uint32_t from = (std::max<uint32_t>(first, 0x4800) - 0x4800) / 6;
            const uint32_t to = std::min<uint32_t>((last - 0x4800) / 6, 31);
            for (uint32_t slot = from; slot <= to; slot++)
                g_constantDirty.fetch |= 1u << slot;
        }
        return true;
    }

    void DispatchInterrupt(uint32_t source, uint32_t cpu)
    {
        const uint32_t callback = g_callback.load();
        if (callback == 0 || g_memory.FindFunction(callback) == nullptr)
            return;

        std::lock_guard lock(g_interruptMutex);

        // The callback reads the processor number from the PCR (r13 + 0x10C).
        auto* ctx = GetPPCContext();
        uint8_t* pcr = g_memory.base + ctx->r13.u32;
        const uint8_t savedCpu = pcr[0x10C];
        pcr[0x10C] = uint8_t(cpu);

        GuestToHostFunction<void>(callback, source, g_callbackData.load());

        pcr[0x10C] = savedCpu;
        ++g_interruptCount;
    }

    bool CompareWait(uint32_t function, uint32_t value, uint32_t reference)
    {
        switch (function & 7)
        {
        case 0: return false;
        case 1: return value < reference;
        case 2: return value <= reference;
        case 3: return value == reference;
        case 4: return value != reference;
        case 5: return value >= reference;
        case 6: return value > reference;
        default: return true;
        }
    }

    // Reads dwords from either the ring buffer (wrapping) or a linear indirect buffer.
    struct Reader
    {
        uint32_t guestBase;
        uint32_t sizeDwords; // 0 = linear
        uint32_t position;
        uint32_t remaining;

        uint32_t Read()
        {
            uint32_t index = position++;
            if (sizeDwords != 0)
                index %= sizeDwords;
            --remaining;
            return ByteSwap(*GuestU32(guestBase + index * 4));
        }

        uint32_t Peek(uint32_t offset) const
        {
            uint32_t index = position + offset;
            if (sizeDwords != 0)
                index %= sizeDwords;
            return ByteSwap(*GuestU32(guestBase + index * 4));
        }

        void Skip(uint32_t count)
        {
            position += count;
            remaining -= count;
        }
    };

    void ExecuteLinear(uint32_t guestAddress, uint32_t dwords, int depth);

    // Frame capture for offline analysis: `touch <debug dir>/capture` and the next complete frame
    // (from one VdSwap packet to the next) is written to <debug dir>/frame.bin as
    //   "LFRM" u32 version, u32 register count, register file (little endian dwords),
    //   then per packet: u32 depth, u32 dword count, packet dwords (header first).
    enum class CaptureState { Idle, Armed, Recording };
    CaptureState g_captureState = CaptureState::Idle;
    std::vector<uint32_t> g_capture;

    void CaptureSwapBoundary()
    {
        if (g_captureState == CaptureState::Armed)
        {
            g_capture.clear();
            g_capture.push_back(0x4D52464C); // "LFRM"
            g_capture.push_back(1);
            g_capture.push_back(kRegisterCount);
            for (uint32_t i = 0; i < kRegisterCount; i++)
                g_capture.push_back(ByteSwap(*GuestU32(kMmioBase + i * 4)));
            g_captureState = CaptureState::Recording;
        }
        else if (g_captureState == CaptureState::Recording)
        {
            std::ofstream out(Debug::Live("frame.bin"), std::ios::binary);
            out.write(reinterpret_cast<const char*>(g_capture.data()), g_capture.size() * sizeof(uint32_t));
            LOGF_IMPL(Utility, "GpuCP", "Captured one frame: {} dwords -> <debug dir>/frame.bin", g_capture.size());
            g_capture.clear();
            g_capture.shrink_to_fit();
            g_captureState = CaptureState::Idle;
        }
    }

    void CapturePacket(const Reader& reader, uint32_t packet, int depth)
    {
        uint32_t length = 1;
        switch (packet >> 30)
        {
        case 0: length = 1 + ((packet >> 16) & 0x3FFF) + 1; break;
        case 1: length = 3; break;
        case 3: length = 1 + ((packet >> 16) & 0x3FFF) + 1; break;
        }
        length = std::min(length, reader.remaining + 1);
        g_capture.push_back(uint32_t(depth));
        g_capture.push_back(length);
        g_capture.push_back(packet);
        for (uint32_t i = 1; i < length; i++)
            g_capture.push_back(reader.Peek(i - 1));
    }

    // Executes one packet. Returns false if the packet does not fit in what is left.
    bool ExecutePacket(Reader& reader, int depth)
    {
        if (reader.remaining == 0)
            return false;

        const uint32_t packet = reader.Read();
        const uint32_t type = packet >> 30;
        ++g_packetCount;

        if (g_captureState != CaptureState::Idle && type == 3 && ((packet >> 8) & 0x7F) == PM4_NOP &&
            reader.remaining != 0 && reader.Peek(0) == 0x53574150u) // 'SWAP'
        {
            CaptureSwapBoundary();
        }
        if (type == 3 && ((packet >> 8) & 0x7F) == PM4_NOP && reader.remaining != 0 && reader.Peek(0) == 0x53574150u)
        {
            if (!g_constantLoadChecks.empty())
            {
                uint32_t changed = 0;
                for (const auto& check : g_constantLoadChecks)
                {
                    const uint32_t* now = GuestU32(GpuToGuest(check.address));
                    if (memcmp(now, check.data.data(), check.data.size() * 4) != 0)
                    {
                        if (changed++ < 40)
                            LOGF_IMPL(Utility, "GpuCP", "const load @0x{:08X} changed by the swap: first now {:.4g} {:.4g} {:.4g} {:.4g} (was {:.4g} {:.4g} {:.4g} {:.4g})", check.address,
                                std::bit_cast<float>(ByteSwap(now[0])), std::bit_cast<float>(ByteSwap(now[1])), std::bit_cast<float>(ByteSwap(now[2])), std::bit_cast<float>(ByteSwap(now[3])),
                                std::bit_cast<float>(ByteSwap(check.data[0])), std::bit_cast<float>(ByteSwap(check.data[1])),
                                std::bit_cast<float>(ByteSwap(check.data[2])), std::bit_cast<float>(ByteSwap(check.data[3])));
                    }
                }
                LOGF_IMPL(Utility, "GpuCP", "traced frame: {} VS constant loads from c64+, {} changed in memory by the swap", g_constantLoadChecks.size(), changed);
                g_constantLoadChecks.clear();
            }
            Video::XenosSwap();
        }
        if (g_captureState == CaptureState::Recording && packet != 0)
            CapturePacket(reader, packet, depth);

        if (packet == 0)
            return true; // padding

        switch (type)
        {
        case 0:
        {
            const uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
            const uint32_t baseIndex = packet & 0x7FFF;
            const bool oneRegister = (packet >> 15) & 1;
            if (count > reader.remaining)
                return false;
            if (g_packetTrace && baseIndex < 0x4400 && baseIndex + count > 0x4100)
                LOGF_IMPL(Utility, "GpuCP", "type0 write -> reg 0x{:04X} (c{}) count {}{}", baseIndex, (baseIndex - 0x4000) / 4, count, oneRegister ? " one register" : "");
            if (!oneRegister && reader.sizeDwords == 0 &&
                WriteConstantsBigEndian(baseIndex, GuestU32(reader.guestBase + reader.position * 4), count))
            {
                reader.Skip(count);
                return true;
            }
            for (uint32_t i = 0; i < count; i++)
                WriteRegister(oneRegister ? baseIndex : baseIndex + i, reader.Read());
            return true;
        }

        case 1:
        {
            if (reader.remaining < 2)
                return false;
            const uint32_t value1 = reader.Read();
            const uint32_t value2 = reader.Read();
            WriteRegister(packet & 0x7FF, value1);
            WriteRegister((packet >> 11) & 0x7FF, value2);
            return true;
        }

        case 2:
            return true;

        case 3:
        {
            const uint32_t opcode = (packet >> 8) & 0x7F;
            const uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
            if (count > reader.remaining)
                return false;

            ++g_opcodeCounts[opcode];
            const uint32_t end = reader.position + count;
            const uint32_t packetAddress = reader.sizeDwords == 0 ? reader.guestBase + (reader.position - 1) * 4 : 0;

            if (g_packetTrace && (opcode == PM4_DRAW_INDX || opcode == PM4_DRAW_INDX_2 || opcode == PM4_INDIRECT_BUFFER ||
                opcode == PM4_INDIRECT_BUFFER_PFD || (opcode >= 0x50 && opcode <= 0x63) || opcode == 0x54 ||
                opcode == PM4_WAIT_REG_MEM || opcode == PM4_MEM_WRITE || opcode == PM4_EVENT_WRITE))
            {
                LOGF_IMPL(Utility, "GpuCP", "pkt d{} @0x{:08X} op 0x{:02X} pred {} sel {:X} mask {:X} skip {} a0 {:08X} a1 {:08X} mode {} surf {:X} col {:X}",
                    depth, packetAddress, opcode, packet & 1, g_binSelect, g_binMask, (packet & 1) && (g_binSelect & g_binMask) == 0,
                    reader.Peek(0), count > 1 ? reader.Peek(1) : 0, ReadRegister(0x2208) & 7, ReadRegister(0x2000), ReadRegister(0x2001));
            }

            if ((packet & 1) && (g_binSelect & g_binMask) == 0)
            {
                ++g_predicatedSkips;
                static const bool s_predLog = Debug::Get("XENOS_PRED_LOG") != nullptr;
                if (s_predLog)
                    LOGF_IMPL(Utility, "GpuCP", "predskip swap {} ps 0x{:08X} vs 0x{:08X} sel {:016X} mask {:016X} @0x{:08X}", g_swapCounter.load(),
                        g_pixelShaderAddress, g_vertexShaderAddress, g_binSelect, g_binMask, packetAddress);
                reader.Skip(count);
                return true;
            }

            switch (opcode)
            {
            case PM4_INDIRECT_BUFFER:
            case PM4_INDIRECT_BUFFER_PFD:
            {
                const uint32_t address = reader.Read();
                const uint32_t length = reader.Read() & 0xFFFFF;
                if (depth < 4)
                    ExecuteLinear(GpuToGuest(address), length, depth + 1);
                break;
            }

            case PM4_IM_LOAD:
            case PM4_IM_LOAD_IMMEDIATE:
            {
                // Shader microcode load: dword 1 = address | type (0 VS, 1 PS), dword 2 = start << 16 | size.
                const uint32_t addressType = reader.Read();
                const uint32_t sizeDwords = reader.Read() & 0xFFFF;
                const uint8_t* microcode = nullptr;
                if (opcode == PM4_IM_LOAD)
                    microcode = reinterpret_cast<const uint8_t*>(GuestU32(GpuToGuest(addressType & ~3u)));
                else if (sizeDwords <= reader.remaining && reader.sizeDwords == 0)
                    microcode = reinterpret_cast<const uint8_t*>(GuestU32(reader.guestBase + reader.position * 4));

                if (opcode == PM4_IM_LOAD)
                {
                    const uint32_t address = addressType & 0x1FFFFFFC;
                    ((addressType & 3) ? g_pixelShaderAddress : g_vertexShaderAddress) = address;
                    ((addressType & 3) ? g_pixelShaderImmediate : g_vertexShaderImmediate) = nullptr;
                    if (FindShaderContainer(address) == nullptr && sizeDwords != 0)
                    {
                        const auto* words = GuestU32(GpuToGuest(address));
                        std::lock_guard lock(g_shaderMapMutex);
                        if (auto match = MatchByContent(words, sizeDwords))
                            g_microcodeToContainer[address] = match;
                    }
                }
                else
                {
                    // Microcode embedded in the packet. D3D does this for its own shaders, but also for
                    // game shaders. Match by content; the key is the packet data's guest address
                    // (>= 0x20000000, so it cannot collide with IM_LOAD's physical addresses and
                    // GpuToGuest leaves it unchanged), valid while this draw is translated.
                    uint32_t key = 0;
                    if (microcode != nullptr && sizeDwords != 0)
                    {
                        const uint32_t guest = reader.guestBase + reader.position * 4;
                        std::lock_guard lock(g_shaderMapMutex);
                        if (auto match = MatchByContent(reinterpret_cast<const uint32_t*>(microcode), sizeDwords))
                        {
                            g_microcodeToContainer[guest] = match;
                            key = guest;
                            ++g_immediateMatched;
                        }
                        else
                        {
                            g_microcodeToContainer.erase(guest);
                            ++g_immediateUnmatched;

                            // Debug: each distinct unmatched immediate shader once, with its microcode.
                            static const bool s_debug = Debug::Get("XENOS_DEBUG") != nullptr;
                            static std::unordered_map<uint64_t, uint32_t> s_unmatched;
                            if (s_debug)
                            {
                                const uint64_t hash = XXH3_64bits(microcode, sizeDwords * 4);
                                auto [it, inserted] = s_unmatched.try_emplace(hash, 0);
                                if (++it->second == 1 || it->second == 1000 || it->second == 100000)
                                {
                                    LOGF_IMPL(Utility, "GpuCP", "unmatched immediate {} hash 0x{:016X} size {} count {}", (addressType & 3) ? "PS" : "VS", hash, sizeDwords, it->second);
                                    if (inserted)
                                    {
                                        if (FILE* f = OpenHostFile(Debug::LiveDirectory() / fmt::format("ucode-{:016X}.bin", hash), "wb"))
                                        {
                                            fwrite(microcode, 4, sizeDwords, f);
                                            fclose(f);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    ((addressType & 3) ? g_pixelShaderAddress : g_vertexShaderAddress) = key;
                    if (addressType & 3)
                    {
                        g_pixelShaderImmediate = key == 0 ? reinterpret_cast<const uint32_t*>(microcode) : nullptr;
                        g_pixelShaderImmediateSize = sizeDwords;
                    }
                    else
                    {
                        g_vertexShaderImmediate = key == 0 ? reinterpret_cast<const uint32_t*>(microcode) : nullptr;
                        g_vertexShaderImmediateSize = sizeDwords;
                    }
                }

                if (microcode != nullptr && sizeDwords != 0)
                {
                    // The address map already decided a hit. Hashing the microcode here was only for
                    // the miss log, and a draw-distance view reloads ~15k shaders a frame.
                    const bool hit = opcode == PM4_IM_LOAD && FindShaderContainer(addressType & 0x1FFFFFFC) != nullptr;
                    const uint32_t n = hit ? ++g_shaderLoadHits : ++g_shaderLoadMisses;
                    if (!hit && n <= 10)
                    {
                        const uint64_t hash = XXH3_64bits(microcode, sizeDwords * 4);
                        LOGF_IMPL(Utility, "GpuCP", "{} {} microcode not matched: addr=0x{:08X} size={} dwords hash=0x{:016X}",
                            opcode == PM4_IM_LOAD ? "IM_LOAD" : "IM_LOAD_IMMEDIATE", (addressType & 3) ? "PS" : "VS",
                            addressType & ~3u, sizeDwords, hash);
                    }
                }
                break;
            }

            case PM4_LOAD_ALU_CONSTANT:
            {
                // Constants loaded from memory (big endian guest data).
                const uint32_t address = reader.Read() & 0x3FFFFFFF;
                const uint32_t offsetType = reader.Read();
                const uint32_t sizeDwords = reader.Read() & 0xFFF;
                uint32_t base = 0;
                switch ((offsetType >> 16) & 0xFF)
                {
                case 0: base = 0x4000; break;
                case 1: base = 0x4800; break;
                case 2: base = 0x4900; break;
                case 3: base = 0x4908; break;
                case 4: base = 0x2000; break;
                }
                const uint32_t index = offsetType & 0x7FF;
                const uint32_t* source = GuestU32(GpuToGuest(address));
                // Packet trace: VS constant loads from c64 up (bone palettes), with the first values read,
                // and remembered to be read again at the end of the frame (data that changes meanwhile
                // was not ready, or was already reused, when the load executed).
                if (g_packetTrace && base == 0x4000 && index < 256 * 4 && index + sizeDwords > 64 * 4)
                {
                    auto f = [&](uint32_t i) { return i < sizeDwords ? std::bit_cast<float>(ByteSwap(source[i])) : 0.0f; };
                    LOGF_IMPL(Utility, "GpuCP", "load alu const @0x{:08X} -> c{} dwords {} (to c{}) first {:.4g} {:.4g} {:.4g} {:.4g} | {:.4g} {:.4g} {:.4g} {:.4g}",
                        address, index / 4, sizeDwords, (index + sizeDwords - 1) / 4, f(0), f(1), f(2), f(3), f(8), f(9), f(10), f(11));
                    g_constantLoadChecks.push_back({ address, sizeDwords, std::vector<uint32_t>(source, source + std::min<uint32_t>(sizeDwords, 64)) });
                }
                if (!WriteConstantsBigEndian(base + index, source, sizeDwords))
                {
                    for (uint32_t i = 0; i < sizeDwords; i++)
                        WriteRegister(base + index + i, ByteSwap(source[i]));
                }
                break;
            }

            case PM4_DRAW_INDX:
            case PM4_DRAW_INDX_2:
            {
                if (opcode == PM4_DRAW_INDX)
                    reader.Read(); // viz query
                const uint32_t initiator = reader.Read();
                DrawInfo info{};
                info.packetAddress = packetAddress;
                info.predicated = packet & 1;
                info.primitiveType = initiator & 0x3F;
                info.count = initiator >> 16;
                info.index32 = (initiator >> 11) & 1;
                info.vertexShaderAddress = g_vertexShaderAddress;
                info.pixelShaderAddress = g_pixelShaderAddress;
                info.vertexShaderImmediate = g_vertexShaderAddress == 0 ? g_vertexShaderImmediate : nullptr;
                info.vertexShaderImmediateSize = g_vertexShaderImmediateSize;
                info.pixelShaderImmediate = g_pixelShaderAddress == 0 ? g_pixelShaderImmediate : nullptr;
                info.pixelShaderImmediateSize = g_pixelShaderImmediateSize;
                const uint32_t sourceSelect = (initiator >> 6) & 3;
                if (sourceSelect == 0 && opcode == PM4_DRAW_INDX) // DMA indices
                {
                    info.indexAddress = reader.Read() & 0x1FFFFFFF;
                    info.indexEndian = reader.Read() >> 30;
                }
                else if (sourceSelect == 1)
                {
                    break; // immediate indices: not used by GTA IV draws we translate yet
                }

                if ((ReadRegister(0x2208) & 7) == 6) // resolve (EDRAM copy)
                    g_lastResolveAddress = ReadRegister(0x2319) & 0x1FFFFFFF;

                Video::XenosDraw(info);
                break;
            }

            case PM4_MEM_WRITE:
            {
                uint32_t address = reader.Read();
                for (uint32_t i = 1; i < count; i++, address += 4)
                    StoreGpu(address, reader.Read());
                break;
            }

            case PM4_EVENT_WRITE_SHD:
            case PM4_EVENT_WRITE_CFL:
            {
                const uint32_t initiator = reader.Read();
                const uint32_t address = reader.Read();
                const uint32_t value = reader.Read();
                StoreGpu(address, ((initiator >> 31) & 1) ? g_swapCounter.load() : value);
                break;
            }

            case PM4_EVENT_WRITE_ZPD:
            {
                // Occlusion queries: D3D issues this at query begin and end; the GPU writes the depth
                // sample counts (struct of 8 little-endian dwords: total A/B, z fail A/B, z pass A/B,
                // stencil fail A/B) to RB_SAMPLE_COUNT_ADDR. At D3DISSUE_END D3D first stores
                // 0xFFFFFEED into z pass A/B and waits for it to change.
                reader.Read(); // initiator
                const uint32_t countAddress = ReadRegister(0x2325); // RB_SAMPLE_COUNT_ADDR
                if (countAddress == 0)
                    break;
                uint32_t* counts = GuestU32(GpuToGuest(countAddress & ~3u));
                const uint32_t kFinished = ByteSwap(0xFFFFFEEDu); // as raw memory
                const bool end = (counts[4] == kFinished && counts[5] == kFinished) || (counts[2] == kFinished && counts[3] == kFinished);
                ++g_queryEvents;
                if (end)
                    ++g_queryEnds;
                static uint32_t s_logged = 0;
                if (s_logged < 24)
                {
                    ++s_logged;
                    LOGF_IMPL(Utility, "GpuCP", "query {} at 0x{:08X} (swap {}): {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", end ? "end" : "begin",
                        countAddress, g_swapCounter.load(), counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7]);
                }
                // RELIBERTY_XENOS_QUERY_FAKE=<n>: Xenia's workaround, a fixed number of passed samples at
                // each end, zeros at begin. (GTA IV has not been seen to issue these.)
                static const int s_fake = [] { const char* v = Debug::Get("XENOS_QUERY_FAKE"); return v != nullptr ? atoi(v) : -1; }();
                if (s_fake >= 0)
                {
                    memset(counts, 0, 8 * sizeof(uint32_t));
                    if (end)
                        counts[0] = counts[4] = uint32_t(s_fake); // little endian, as the GPU writes
                }
                break;
            }

            case PM4_EVENT_WRITE_EXT:
            {
                reader.Read(); // initiator
                const uint32_t address = reader.Read();
                // Screen extents (min/max x, y, z) as 16-bit values: report the full 1280x720 target.
                const uint16_t extents[6] = { 0, uint16_t(1280 >> 3), 0, uint16_t(720 >> 3), 0, 1 };
                for (uint32_t i = 0; i < 3; i++)
                    StoreGpu((address & ~3u) + i * 4 | 1, extents[i * 2] | (uint32_t(extents[i * 2 + 1]) << 16));
                break;
            }

            case PM4_WAIT_REG_MEM:
            case PM4_COND_WRITE:
            {
                const uint32_t waitInfo = reader.Read();
                const uint32_t pollAddress = reader.Read();
                const uint32_t reference = reader.Read();
                const uint32_t mask = reader.Read();

                auto poll = [&]() {
                    const uint32_t value = (waitInfo & 0x10) ? LoadGpu(pollAddress) : ReadRegister(pollAddress);
                    return CompareWait(waitInfo, value & mask, reference);
                };

                if (opcode == PM4_COND_WRITE)
                {
                    const uint32_t writeAddress = reader.Read();
                    const uint32_t writeData = reader.Read();
                    if (poll())
                    {
                        if (waitInfo & 0x100)
                            StoreGpu(writeAddress, writeData);
                        else
                            WriteRegister(writeAddress, writeData);
                    }
                }
                else
                {
                    // The real CP blocks here; give up after a while instead of hanging forever.
                    const auto waitStart = std::chrono::steady_clock::now();
                    const auto deadline = waitStart + std::chrono::seconds(2);
                    const bool timeline = DisplaySync::TimelineEnabled() && !poll();
                    if (timeline)
                        DisplaySync::Timeline("cpwait", pollAddress);
                    while (!poll())
                    {
                        if (std::chrono::steady_clock::now() > deadline)
                        {
                            if (++g_waitTimeouts <= 20)
                            {
                                LOGF_IMPL(Utility, "GpuCP", "WAIT_REG_MEM timeout: info=0x{:X} addr=0x{:08X} ref=0x{:X} mask=0x{:X}",
                                    waitInfo, pollAddress, reference, mask);
                            }
                            break;
                        }
                        std::this_thread::yield();
                    }
                    if (timeline)
                        DisplaySync::Timeline("cpwaitdone", std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart).count());
                }
                break;
            }

            case PM4_REG_RMW:
            {
                const uint32_t info = reader.Read();
                uint32_t andMask = reader.Read();
                uint32_t orMask = reader.Read();
                if ((info >> 31) & 1)
                    andMask = ReadRegister(andMask & 0x1FFF);
                if ((info >> 30) & 1)
                    orMask = ReadRegister(orMask & 0x1FFF);
                const uint32_t index = info & 0x1FFF;
                WriteRegister(index, (ReadRegister(index) & andMask) | orMask);
                break;
            }

            case PM4_REG_TO_MEM:
            {
                const uint32_t index = reader.Read() & 0x1FFF;
                const uint32_t address = reader.Read();
                StoreGpu(address, ReadRegister(index));
                break;
            }

            case PM4_INTERRUPT:
            {
                const uint32_t cpuMask = reader.Read();
                for (uint32_t cpu = 0; cpu < 6; cpu++)
                {
                    if ((cpuMask >> cpu) & 1)
                        DispatchInterrupt(1, cpu);
                }
                break;
            }

            case PM4_SET_CONSTANT:
            {
                const uint32_t offsetType = reader.Read();
                const uint32_t index = offsetType & 0x7FF;
                uint32_t base = 0;
                switch ((offsetType >> 16) & 0xFF)
                {
                case 0: base = 0x4000; break; // ALU
                case 1: base = 0x4800; break; // fetch
                case 2: base = 0x4900; break; // bool
                case 3: base = 0x4908; break; // loop
                case 4: base = 0x2000; break; // registers
                }
                if (g_packetTrace && base == 0x4000 && index < 256 * 4 && index + count - 1 > 64 * 4)
                    LOGF_IMPL(Utility, "GpuCP", "set const -> c{} dwords {} (to c{})", index / 4, count - 1, (index + count - 2) / 4);
                // Linear (indirect buffer) data is contiguous big endian: bulk copy constants.
                if (reader.sizeDwords == 0 && count > 1 &&
                    WriteConstantsBigEndian(base + index, GuestU32(reader.guestBase + reader.position * 4), count - 1))
                {
                    reader.Skip(count - 1);
                    break;
                }
                for (uint32_t i = 1; i < count; i++)
                    WriteRegister(base + index + i - 1, reader.Read());
                break;
            }

            case PM4_SET_CONSTANT2:
            {
                const uint32_t index = reader.Read() & 0xFFFF;
                for (uint32_t i = 1; i < count; i++)
                    WriteRegister(index + i - 1, reader.Read());
                break;
            }

            case PM4_SET_BIN_MASK:
            {
                const uint64_t hi = reader.Read();
                g_binMask = (hi << 32) | reader.Read();
                break;
            }

            case PM4_SET_BIN_SELECT:
            {
                const uint64_t hi = reader.Read();
                g_binSelect = (hi << 32) | reader.Read();
                break;
            }

            case PM4_SET_BIN_MASK_LO:
                g_binMask = (g_binMask & 0xFFFFFFFF00000000ull) | reader.Read();
                break;

            case PM4_SET_BIN_MASK_HI:
                g_binMask = (g_binMask & 0xFFFFFFFFull) | (uint64_t(reader.Read()) << 32);
                break;

            case PM4_SET_BIN_SELECT_LO:
                g_binSelect = (g_binSelect & 0xFFFFFFFF00000000ull) | reader.Read();
                break;

            case PM4_SET_BIN_SELECT_HI:
                g_binSelect = (g_binSelect & 0xFFFFFFFFull) | (uint64_t(reader.Read()) << 32);
                break;

            default:
                // Drawing, state loading, binning, NOPs etc.: nothing to do without a renderer.
                break;
            }

            // Skip whatever the handler did not consume.
            if (reader.position < end)
                reader.Skip(end - reader.position);
            return true;
        }
        }

        return true;
    }

    void ExecuteLinear(uint32_t guestAddress, uint32_t dwords, int depth)
    {
        Reader reader{ guestAddress, 0, 0, dwords };
        while (reader.remaining != 0)
        {
            if (!ExecutePacket(reader, depth))
                break;
        }
    }

    void CommandProcessorThread()
    {
        CrashReport::InitThread();
        GuestThreadContext ctx(1);
        uint32_t readIndex = 0;
        auto lastStats = std::chrono::steady_clock::now();
        auto lastCaptureCheck = lastStats;

        LOG_IMPL(Utility, "GpuCP", "Command processor thread started");

        while (true)
        {
            const uint32_t ringDwords = g_ringDwords.load();
            const uint32_t ringGuest = g_ringGuest.load();
            const uint32_t writeIndex = ReadRegister(REG_CP_RB_WPTR) % (ringDwords ? ringDwords : 1);

            if (ringDwords != 0 && writeIndex != readIndex)
            {
                const uint32_t available = (writeIndex + ringDwords - readIndex) % ringDwords;
                Reader reader{ ringGuest, ringDwords, readIndex, available };
                while (reader.remaining != 0)
                {
                    const uint32_t before = reader.position;
                    if (!ExecutePacket(reader, 0))
                    {
                        reader.position = before; // incomplete packet: wait for more
                        break;
                    }
                }
                readIndex = reader.position % ringDwords;

                if (const uint32_t writeback = g_writebackGuest.load())
                    *GuestU32(writeback) = ByteSwap(readIndex);
            }
            else
            {
                // Timeline: runs of an empty ring (the CP waiting for the game) over 0.3 ms.
                if (DisplaySync::TimelineEnabled())
                {
                    static auto s_idleStart = std::chrono::steady_clock::time_point{}, s_idleLast = s_idleStart;
                    const auto now = std::chrono::steady_clock::now();
                    if (now - s_idleLast > std::chrono::milliseconds(1))
                    {
                        if (s_idleLast - s_idleStart > std::chrono::microseconds(300))
                            DisplaySync::Timeline("cpidle_us", std::chrono::duration_cast<std::chrono::microseconds>(s_idleLast - s_idleStart).count());
                        s_idleStart = now;
                    }
                    s_idleLast = now;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - lastCaptureCheck > std::chrono::seconds(1))
            {
                lastCaptureCheck = now;
                std::error_code ec;
                if (g_captureState == CaptureState::Idle && Debug::LiveExists("capture") &&
                    std::filesystem::remove(Debug::Live("capture").c_str(), ec))
                {
                    g_captureState = CaptureState::Armed;
                    LOG_IMPL(Utility, "GpuCP", "Frame capture armed");
                }
            }

            if (now - lastStats > std::chrono::seconds(10))
            {
                lastStats = now;
                std::string top;
                for (uint32_t i = 0; i < g_opcodeCounts.size(); i++)
                {
                    if (const uint32_t n = g_opcodeCounts[i].load())
                        top += fmt::format(" {:02X}:{}", i, n);
                }
                LOGF_IMPL(Utility, "GpuCP", "packets={} interrupts={} swaps={} waitTimeouts={} predicatedSkips={} shaderLoads={}/{} matched immediate={}/{} matched rptr={} opcodes:{}",
                    g_packetCount.load(), g_interruptCount.load(), g_swapCounter.load(), g_waitTimeouts.load(), g_predicatedSkips.load(),
                    g_shaderLoadHits.load(), g_shaderLoadHits.load() + g_shaderLoadMisses.load(),
                    g_immediateMatched.load(), g_immediateMatched.load() + g_immediateUnmatched.load(), readIndex, top);
            }
        }
    }

    void VblankThread()
    {
        GuestThreadContext ctx(2);
        LOG_IMPL(Utility, "GpuCP", "VBlank thread started");

        // 60 Hz, or a whole number of display refreshes locked to them (gpu/display_sync.h).
        using namespace std::chrono;
        int64_t next = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
        while (true)
        {
            next = DisplaySync::NextVblank(next);
            DisplaySync::WaitUntil(next);
            DispatchInterrupt(0, 2);
            DisplaySync::Timeline("vblank");
        }
    }

    void PresetDisplayRegisters()
    {
        // Values the hardware reports (as used by Xenia): interrupt status, scanline, resolution.
        *GuestU32(kMmioBase + 0x6544) = ByteSwap(1u);          // vblank interrupt pending
        *GuestU32(kMmioBase + 0x6530) = ByteSwap(0x2D0u);      // scanline
        *GuestU32(kMmioBase + 0x6584) = ByteSwap(0x050002D0u); // 1280x720
        *GuestU32(kMmioBase + 0x3C00) = ByteSwap(0x08100748u);
        *GuestU32(kMmioBase + 0x3C04) = ByteSwap(0x0000200Eu);
    }
}

uint32_t GpuToGuest(uint32_t gpuAddress)
{
    if (gpuAddress < 0x20000000)
        return gpuAddress + 0xA0000000;
    return gpuAddress;
}

void InitializeRingBuffer(uint32_t ringAddress, uint32_t sizeLog2)
{
    // The size is given as log2 of the size in quadwords.
    g_ringGuest = GpuToGuest(ringAddress);
    g_ringDwords = (1u << (sizeLog2 + 3)) / 4;
    PresetDisplayRegisters();

    LOGF_IMPL(Utility, "GpuCP", "Ring buffer at 0x{:08X} (gpu 0x{:08X}), {} bytes",
        g_ringGuest.load(), ringAddress, g_ringDwords.load() * 4);

    if (!g_cpStarted.exchange(true))
        std::thread(CommandProcessorThread).detach();
}

void EnableReadPointerWriteBack(uint32_t writebackAddress, uint32_t blockSizeLog2)
{
    g_writebackGuest = GpuToGuest(writebackAddress);
    *GuestU32(g_writebackGuest.load()) = 0;
    LOGF_IMPL(Utility, "GpuCP", "Read pointer writeback at 0x{:08X} (gpu 0x{:08X})", g_writebackGuest.load(), writebackAddress);
}

void SetInterruptCallback(uint32_t callback, uint32_t userData)
{
    g_callback = callback;
    g_callbackData = userData;
    PresetDisplayRegisters();

    LOGF_IMPL(Utility, "GpuCP", "Interrupt callback 0x{:08X} data 0x{:08X}", callback, userData);

    if (callback != 0 && !g_vblankStarted.exchange(true))
        std::thread(VblankThread).detach();
}

void WriteSwapPacket(uint32_t bufferAddress)
{
    if (bufferAddress == 0)
        return;

    // Type 3 NOP covering the 64 reserved dwords (header + 63).
    uint32_t* dwords = GuestU32(bufferAddress);
    dwords[0] = ByteSwap(uint32_t((3u << 30) | ((63u - 1) << 16) | (PM4_NOP << 8)));
    dwords[1] = ByteSwap(0x53574150u); // 'SWAP'
    for (uint32_t i = 2; i < 64; i++)
        dwords[i] = 0;

    ++g_swapCounter;
}

namespace
{
    // Content index for shader microcode that shows up at addresses D3D did not create it at
    // (bound vertex shader copies, moved allocations): keyed by size and the leading control flow
    // words, verified ignoring the vertex fetch instructions D3D patches.
    std::unordered_multimap<uint64_t, std::shared_ptr<std::vector<uint8_t>>> g_contentIndex;

    struct ContainerView
    {
        const uint8_t* data;
        uint32_t virtualSize, physicalSize, physicalOffset;
        bool isVertexShader;
    };

    ContainerView ViewContainer(const std::vector<uint8_t>& c)
    {
        auto be32 = [&](size_t offset) { uint32_t v; memcpy(&v, c.data() + offset, 4); return ByteSwap(v); };
        ContainerView view{};
        view.data = c.data();
        view.virtualSize = be32(4);
        view.physicalSize = be32(8);
        view.isVertexShader = (be32(0) & 1) != 0;
        const uint32_t shaderOffset = be32(24);
        view.physicalOffset = shaderOffset + 4 <= c.size() ? be32(shaderOffset) : 0;
        return view;
    }

    uint64_t ContentKey(const uint32_t* words, uint32_t sizeDwords)
    {
        const uint32_t n = std::min<uint32_t>(sizeDwords, 6);
        return XXH3_64bits(words, n * 4) ^ (uint64_t(sizeDwords) << 40);
    }

    std::shared_ptr<std::vector<uint8_t>> MatchByContent(const uint32_t* microcode, uint32_t sizeDwords)
    {
        auto [begin, end] = g_contentIndex.equal_range(ContentKey(microcode, sizeDwords));
        for (auto it = begin; it != end; ++it)
        {
            const auto& container = *it->second;
            const ContainerView view = ViewContainer(container);
            const auto* words = reinterpret_cast<const uint32_t*>(view.data + view.virtualSize + view.physicalOffset);
            if (view.physicalOffset + sizeDwords * 4 > view.physicalSize)
                continue;

            std::vector<bool> masked(sizeDwords, false);
            bool sameFetchRegisters = true;
            if (view.isVertexShader)
            {
                // D3D rewrites the vertex fetches for the bound declaration and also reorders them
                // (grouped by stream), so whole fetch slots are skipped; instead the set of
                // registers they write must be the same.
                auto be32 = [&](size_t offset) { uint32_t v; memcpy(&v, container.data() + offset, 4); return ByteSwap(v); };
                const uint32_t shaderOffset = be32(24);
                const uint32_t field18 = be32(shaderOffset + 24);
                const uint32_t elementCount = be32(shaderOffset + 28);
                std::vector<uint32_t> originalRegisters, patchedRegisters;
                for (uint32_t e = 0; e < elementCount && e < 64; e++)
                {
                    const uint32_t address = be32(shaderOffset + 36 + (field18 + e) * 4) & 0xFFF;
                    if (address * 3 + 2 >= sizeDwords)
                        continue;
                    for (uint32_t j = 0; j < 3; j++)
                        masked[address * 3 + j] = true;
                    originalRegisters.push_back((ByteSwap(words[address * 3]) >> 12) & 0x3F);
                    patchedRegisters.push_back((ByteSwap(microcode[address * 3]) >> 12) & 0x3F);
                }
                std::sort(originalRegisters.begin(), originalRegisters.end());
                std::sort(patchedRegisters.begin(), patchedRegisters.end());
                sameFetchRegisters = originalRegisters == patchedRegisters;
            }

            // D3D also disables exports the bound pixel shader doesn't read (shadow and depth-only
            // passes): it only clears write mask/export bits of those ALU instructions, so words
            // that differ only by cleared bits are accepted (up to two instructions' worth).
            bool same = sameFetchRegisters;
            uint32_t prunedWords = 0;
            for (uint32_t i = 0; i < sizeDwords && same; i++)
            {
                if (masked[i] || words[i] == microcode[i])
                    continue;
                const uint32_t original = ByteSwap(words[i]), live = ByteSwap(microcode[i]);
                same = (live & ~original) == 0 && ++prunedWords <= 6;
            }
            if (same)
                return it->second;
        }
        return nullptr;
    }
}

void RegisterShaderMicrocode(uint32_t microcodeAddress, const uint8_t* container, uint32_t containerSize)
{
    auto copy = std::make_shared<std::vector<uint8_t>>(container, container + containerSize);
    std::lock_guard lock(g_shaderMapMutex);
    {
        const ContainerView view = ViewContainer(*copy);
        const auto* words = reinterpret_cast<const uint32_t*>(copy->data() + view.virtualSize + view.physicalOffset);
        g_contentIndex.emplace(ContentKey(words, (view.physicalSize - view.physicalOffset) / 4), copy);
    }
    // Copies stay alive (shared_ptr is never released while the address may still be drawn with).
    static std::vector<std::shared_ptr<std::vector<uint8_t>>> s_keepAlive;
    s_keepAlive.push_back(copy);
    g_microcodeToContainer[microcodeAddress] = copy;
}

const uint8_t* FindShaderContainer(uint32_t microcodeAddress)
{
    std::lock_guard lock(g_shaderMapMutex);
    auto it = g_microcodeToContainer.find(microcodeAddress);
    return it != g_microcodeToContainer.end() ? it->second->data() : nullptr;
}

uint64_t GetBinSelect()
{
    return g_binSelect;
}

ConstantDirty TakeConstantDirty()
{
    const ConstantDirty dirty = g_constantDirty;
    g_constantDirty = {};
    return dirty;
}

uint64_t GetBinMask()
{
    return g_binMask;
}

void SetPacketTrace(bool enable)
{
    g_packetTrace = enable;
}

bool GetGammaRamp(uint32_t (&ramp)[256])
{
    std::lock_guard lock(g_gammaRampMutex);
    if (!g_gammaRampValid)
        return false;
    memcpy(ramp, g_gammaRamp, sizeof(ramp));
    return true;
}

uint32_t GetLastResolveAddress()
{
    return g_lastResolveAddress.load();
}
}
