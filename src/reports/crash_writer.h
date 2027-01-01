#pragma once

// What the crash handlers of both systems share. It runs in a program that has just crashed: no
// allocation, no locks, no stdio, only a buffer on the stack and writes.

#include <build_id.h>
#include <cpu/ppc_context.h>
#include <game_info.h>
#include <kernel/memory.h>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace CrashReport
{
    class Writer
    {
    public:
        using Sink = void (*)(const char* data, size_t size);
        explicit Writer(Sink sink) : m_sink(sink) {}
        ~Writer() { Flush(); }

        Writer& operator<<(std::string_view text)
        {
            for (const char c : text)
            {
                if (m_size == sizeof(m_buffer))
                    Flush();
                m_buffer[m_size++] = c;
            }
            return *this;
        }
        Writer& operator<<(const char* text) { return *this << std::string_view(text); }

        Writer& Hex(uint64_t value, int digits = 1)
        {
            char text[16];
            int count = 0;
            do
                text[count++] = "0123456789abcdef"[value & 15];
            while ((value >>= 4) != 0 || count < digits);
            while (count != 0)
                *this << std::string_view(&text[--count], 1);
            return *this;
        }

        Writer& Dec(int64_t value)
        {
            char text[20];
            int count = 0;
            uint64_t rest = value < 0 ? 0 - uint64_t(value) : uint64_t(value);
            do
                text[count++] = char('0' + rest % 10);
            while ((rest /= 10) != 0);
            if (value < 0)
                *this << "-";
            while (count != 0)
                *this << std::string_view(&text[--count], 1);
            return *this;
        }

        void Flush()
        {
            if (m_size != 0)
                m_sink(m_buffer, m_size);
            m_size = 0;
        }

    private:
        Sink m_sink;
        size_t m_size = 0;
        char m_buffer[512];
    };

    inline void WriteHead(Writer& out)
    {
        out << "reliberty " << RELIBERTY_BUILD_ID << (Debug::kEnabled ? " (dev build), " : ", ") << g_game.id << "\n";
    }

    // " (guest 0x...)" for a host address inside the guest's memory.
    inline void WriteGuestAddress(Writer& out, uint64_t address)
    {
        const uint64_t base = reinterpret_cast<uint64_t>(g_memory.base);
        if (base != 0 && address >= base && address - base < PPC_MEMORY_SIZE)
            (out << " (guest 0x").Hex(address - base, 8) << ")";
    }

    // The recompiled function a guest address is in, as sub_XXXXXXXX+0x...
    inline void WriteGuestFunction(Writer& out, uint32_t address)
    {
        uint32_t function = 0;
        if (address >= g_game.codeBase && address - g_game.codeBase < g_game.codeSize)
            for (const PPCFuncMapping* it = PPCFuncMappings; it->guest != 0; it++)
                if (it->guest <= address && it->guest > function)
                    function = uint32_t(it->guest);
        (out << "0x").Hex(address, 8);
        if (function != 0)
        {
            (out << " sub_");
            for (int shift = 28; shift >= 0; shift -= 4)
                out << std::string_view(&"0123456789ABCDEF"[(function >> shift) & 15], 1);
            (out << "+0x").Hex(address - function);
        }
    }

    // ctr and the non-volatile registers are locals of the recompiled functions, so they are not here.
    inline void WriteGuest(Writer& out, const PPCContext* context)
    {
        if (context == nullptr)
        {
            out << "\nNot a guest thread.\n";
            return;
        }
        (out << "\nGuest registers: lr=0x").Hex(context->lr, 8);
        const std::pair<const char*, uint32_t> registers[] =
        {
            { "r1", context->r1.u32 }, { "r3", context->r3.u32 }, { "r4", context->r4.u32 }, { "r5", context->r5.u32 },
            { "r6", context->r6.u32 }, { "r7", context->r7.u32 }, { "r8", context->r8.u32 }, { "r13", context->r13.u32 },
        };
        for (const auto& [name, value] : registers)
            (out << " " << name << "=0x").Hex(value, 8);
        out << "\nGuest stack (return addresses):\n";
        const auto read = [](uint32_t address)
        {
            uint32_t value;
            memcpy(&value, g_memory.base + address, sizeof(value));
            return ByteSwap(value);
        };
        uint32_t sp = context->r1.u32;
        for (int i = 0; i < 32; i++)
        {
            if ((sp & 3) != 0 || sp < 0x10000 || sp > 0xDFFFFFFCu)
                break;
            const uint32_t next = read(sp);
            if (next <= sp || (next & 3) != 0 || next > 0xDFFFFFFCu)
                break;
            out << "  ";
            WriteGuestFunction(out, read(next - 8));
            out << "\n";
            sp = next;
        }
    }
}
