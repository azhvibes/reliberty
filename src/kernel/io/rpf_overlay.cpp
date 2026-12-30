#include "rpf_overlay.h"
#include <game_info.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <kernel/aes_ecb.h>
#include <stb_image.h>
#include <app.h>
#include <kernel/memory.h>
#include <kernel/xex_aes_key.h>
#include <os/logger.h>
#include <user/game_menu_settings.h>

#ifndef _WIN32
#include <sys/utsname.h>
#endif

extern uint32_t g_executableImageBase;
extern uint32_t g_executableImageSize;

namespace
{
    constexpr const char* kExitLabel = "RL_EXIT";
    // The exit option's jump target: any screen single player never shows (it is never drawn, the
    // host exits on the switch). This multiplayer player settings screen draws nothing in single
    // player, so it cannot hold the graphics settings.
    constexpr const char* kExitScreen = "SCR_PLAYERSETTINGS_MALE_ZOMBIE";

    uint32_t Load32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; } // little endian (RPF, GXT)
    void Store32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

    // RAGE's string hash (Jenkins one-at-a-time over the lower-cased key), used for GXT keys.
    uint32_t AtStringHash(const char* text)
    {
        uint32_t hash = 0;
        for (const char* c = text; *c != 0; c++)
        {
            hash += uint8_t(std::tolower(uint8_t(*c)));
            hash += hash << 10;
            hash ^= hash >> 6;
        }
        hash += hash << 3;
        hash ^= hash >> 11;
        hash += hash << 15;
        return hash;
    }

    std::optional<std::array<uint8_t, 32>> RpfKey()
    {
        const auto* image = static_cast<const uint8_t*>(g_memory.Translate(g_executableImageBase));
        return XexAesKey::Find(image, g_executableImageSize);
    }

    // AES-256-ECB applied 16 times to the whole 16-byte blocks (the RPF table of contents).
    bool Aes16(const std::array<uint8_t, 32>& key, std::vector<uint8_t>& data, bool encrypt)
    {
        AesEcb256(key.data(), data.data(), data.size(), encrypt);
        return true;
    }

    std::atomic<const RpfOverlay::MenuScreens*> g_menuScreens{ nullptr }; // in an overlay, never freed

    // Game menu: "PC settings" (see below) and an "Exit to <platform>" option.
    // The console build ignores MENUOPT_QUIT, so the exit option jumps to kExitScreen instead and
    // the host watches for that (kernel/xam.cpp).
    std::optional<RpfOverlay::MenuScreens> PatchMenus(std::string& xml)
    {
        const size_t screen = xml.find("enum=\"SCR_GAME\"");
        const size_t end = screen == std::string::npos ? std::string::npos : xml.find("END_OF_MENU_OPTIONS", screen);
        const size_t list = xml.find("<sMenuScreen>");
        if (end == std::string::npos || list == std::string::npos)
            return std::nullopt;

        // Screen indices: the order of the <menu> / <menu360> entries the 360 build parses.
        int32_t index = 0, game = -1, exit = -1, settings = -1;
        for (size_t at = xml.find('<', list + 1); at != std::string::npos && at < xml.find("</sMenuScreen>", list); at = xml.find('<', at + 1))
        {
            const bool menu = xml.compare(at, 6, "<menu ") == 0 || xml.compare(at, 9, "<menu360 ") == 0;
            if (!menu)
                continue;
            const size_t tagEnd = xml.find('>', at);
            const std::string tag = xml.substr(at, tagEnd - at);
            if (tag.find("enum=\"SCR_GAME\"") != std::string::npos)
                game = index;
            else if (tag.find(fmt::format("enum=\"{}\"", kExitScreen)) != std::string::npos)
                exit = index;
            else if (tag.find(fmt::format("enum=\"{}\"", GameMenuSettings::kScreen)) != std::string::npos)
                settings = index;
            index++;
        }
        if (game < 0 || exit < 0)
            return std::nullopt;

        const size_t lineStart = xml.rfind('\n', end) + 1;
        // "PC settings" (user/game_menu_settings.h, its screen is set up below) and the exit option
        // last.
        const size_t valuesEnd = xml.find("</sMenuDisplayValue>");
        const size_t screenAt = xml.find(fmt::format("enum=\"{}\"", GameMenuSettings::kScreen));
        const bool pcSettings = settings >= 0 && valuesEnd != std::string::npos && screenAt != std::string::npos &&
            valuesEnd < screenAt && xml.find("</menu>", screenAt) != std::string::npos;
        xml.insert(lineStart, fmt::format("\t\t\t<options action=\"MENUOPT_JUMP_NEXT_MENU\" label=\"{}\" value=\"{}\" scaler=\"0\" displayValue=\"MENU_DISPLAY_NONE\"/>\r\n\r\n",
            kExitLabel, kExitScreen));
        if (pcSettings)
            xml.insert(lineStart, fmt::format("\t\t\t<options action=\"MENUOPT_JUMP_NEXT_MENU\" label=\"{}\" value=\"{}\" scaler=\"0\" displayValue=\"MENU_DISPLAY_NONE\"/>\r\n",
                GameMenuSettings::kScreenTitle, GameMenuSettings::kScreen));
        RpfOverlay::MenuScreens screens{ game, exit, -1 };

        // Pause > Game > PC settings: the ImGui settings window (ui/settings_menu.h) opens over a
        // screen of its own, the multiplayer Game tab, which single player never shows, its rows
        // replaced by one that jumps back to Game (the window covers it; the host puts the menu
        // back on Game when the window closes, see user/game_menu_settings.cpp). SCR_BASIC, the unused screen, doubles as the "no menu" screen index
        // and cannot be jumped to. B returns to Game.
        if (!pcSettings)
        {
            LOGN_WARNING("RpfOverlay: the settings screen was not found, no PC settings in the menu");
            return screens;
        }
        const size_t settingsAt = xml.find(fmt::format("enum=\"{}\"", GameMenuSettings::kScreen)); // (moved by the insert)
        const size_t screenTag = xml.rfind("<menu", settingsAt);
        const size_t rowsAt = xml.find('\n', settingsAt) + 1;
        const size_t screenClose = xml.find("</menu>", settingsAt);
        xml.replace(rowsAt, screenClose - rowsAt, fmt::format(
            "\t\t\t<options action=\"MENUOPT_JUMP_NEXT_MENU\" label=\"{}\" value=\"SCR_GAME\" scaler=\"0\" displayValue=\"MENU_DISPLAY_NONE\"/>\r\n"
            "\r\n\t\t\t<options action=\"END_OF_MENU_OPTIONS\" label=\"\" value=\"0\" scaler=\"0\" displayValue=\"0\"/>\r\n\t\t",
            GameMenuSettings::kScreenTitle));
        const std::string tag = xml.substr(screenTag, settingsAt - screenTag);
        if (const size_t header = tag.find("HeaderText=\""); header != std::string::npos)
        {
            const size_t value = screenTag + header + 12;
            xml.replace(value, xml.find('"', value) - value, GameMenuSettings::kScreenTitle);
        }
        screens.settings = settings;
        return screens;
    }

    // --skip-intro: the boot sequence (legal screen 6 s, R* Games 4 s, R* North 3.2 s, GTA IV logo
    // 3.2 s, a blank 0.9 s) is the first screens of loadingscreens_360.dat, before the loading
    // artwork (Flag INITIAL_MAIN), in each aspect section ([16:9], [4:3]). The game has read what it
    // needs ~1 s after start and only waits on these timers; it loads the save when they end.
    // Their durations become 1 ms; the screens and their flags (LEGAL, START_INTRO, END_INTRO) stay.
    bool PatchLoadingScreens(std::string& dat)
    {
        bool intro = false, changed = false;
        for (size_t at = 0; at < dat.size(); at = dat.find('\n', at) + 1)
        {
            if (dat.compare(at, 2, "[1") == 0 || dat.compare(at, 2, "[4") == 0) // [16:9], [4:3]
                intro = true;
            else if (dat.compare(at, 19, "Flag : INITIAL_MAIN") == 0)
                intro = false;
            else if (intro && dat.compare(at, 11, "Duration : ") == 0)
            {
                const size_t value = at + 11, end = dat.find_first_not_of("0123456789", value);
                dat.replace(value, end - value, "1");
                changed = true;
            }
            if (dat.find('\n', at) == std::string::npos)
                break;
        }
        return changed;
    }

    // GXT (version 4, 8-bit text): adds keys (RL_EXIT, RL_GFX) to the MAIN table. Layout: header, "TABL" +
    // size + {name[8], file offset}, then each table: "TKEY" + size + {data offset, hash},
    // "TDAT" + size + strings (non-MAIN tables start with their name). Tables are 4-byte aligned.
    bool PatchText(std::vector<uint8_t>& gxt, const std::vector<std::pair<std::string, std::string>>& keys)
    {
        if (gxt.size() < 12 || memcmp(gxt.data() + 4, "TABL", 4) != 0)
            return false;
        const uint32_t tablSize = Load32(gxt.data() + 8);
        const uint32_t tableCount = tablSize / 12;
        if (tableCount == 0 || 12 + tablSize > gxt.size() || memcmp(gxt.data() + 12, "MAIN", 4) != 0)
            return false;
        const uint32_t mainOffset = Load32(gxt.data() + 12 + 8);
        if (mainOffset + 8 > gxt.size() || memcmp(gxt.data() + mainOffset, "TKEY", 4) != 0)
            return false;
        const uint32_t keySize = Load32(gxt.data() + mainOffset + 4);
        const uint32_t datOffset = mainOffset + 8 + keySize;
        if (datOffset + 8 > gxt.size() || memcmp(gxt.data() + datOffset, "TDAT", 4) != 0)
            return false;
        const uint32_t datSize = Load32(gxt.data() + datOffset + 4);
        const uint32_t mainEnd = datOffset + 8 + datSize;
        const uint32_t nextTable = tableCount > 1 ? Load32(gxt.data() + 12 + 12 + 8) : uint32_t(gxt.size());
        if (mainEnd > nextTable || nextTable > gxt.size())
            return false;

        std::vector<uint8_t> out(gxt.begin(), gxt.begin() + mainOffset);
        auto put32 = [&](uint32_t v) { const size_t at = out.size(); out.resize(at + 4); Store32(out.data() + at, v); };
        out.insert(out.end(), { 'T', 'K', 'E', 'Y' });
        put32(keySize + 8 * uint32_t(keys.size()));
        out.insert(out.end(), gxt.begin() + mainOffset + 8, gxt.begin() + datOffset);
        uint32_t stringAt = datSize;          // the new strings follow the existing ones
        for (const auto& [key, text] : keys)
        {
            put32(stringAt);
            put32(AtStringHash(key.c_str()));
            stringAt += uint32_t(text.size()) + 1;
        }
        out.insert(out.end(), { 'T', 'D', 'A', 'T' });
        put32(stringAt);
        out.insert(out.end(), gxt.begin() + datOffset + 8, gxt.begin() + mainEnd);
        for (const auto& [key, text] : keys)
        {
            out.insert(out.end(), text.begin(), text.end());
            out.push_back(0);
        }
        while (out.size() % 4 != 0)
            out.push_back(0);

        // The other tables move by the same amount.
        const int64_t shift = int64_t(out.size()) - int64_t(nextTable);
        out.insert(out.end(), gxt.begin() + nextTable, gxt.end());
        for (uint32_t i = 1; i < tableCount; i++)
        {
            uint8_t* entry = out.data() + 12 + i * 12 + 8;
            Store32(entry, uint32_t(int64_t(Load32(entry)) + shift));
        }
        gxt = std::move(out);
        return true;
    }

    // `root`: the folder in the archive that holds data/ and text/ ("" or "common/").
    std::unique_ptr<RpfOverlay::Overlay> BuildCommon(const std::filesystem::path& path, const std::string& root)
    {
        std::ifstream file(path, std::ios::binary);
        uint8_t header[20];
        if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || memcmp(header, "RPF2", 4) != 0)
            return nullptr;
        const uint32_t tocSize = Load32(header + 4), entryCount = Load32(header + 8), encrypted = Load32(header + 16);
        const auto key = RpfKey();
        if (!key)
            return nullptr;

        auto overlay = std::make_unique<RpfOverlay::Overlay>();
        std::error_code ec;
        overlay->originalSize = std::filesystem::file_size(path, ec);
        std::vector<uint8_t> toc(tocSize);
        file.seekg(0x800);
        if (!file.read(reinterpret_cast<char*>(toc.data()), tocSize) || entryCount * 16 > tocSize)
            return nullptr;
        if (encrypted != 0 && !Aes16(*key, toc, false))
            return nullptr;

        // Full paths of the file entries (directories: word 2 = 0x80000000 | first child, word 3 = count).
        const char* names = reinterpret_cast<const char*>(toc.data() + entryCount * 16);
        const size_t namesSize = tocSize - entryCount * 16;
        std::map<std::string, uint32_t> files;
        std::function<void(uint32_t, const std::string&)> walk = [&](uint32_t index, const std::string& parent)
        {
            const uint8_t* e = toc.data() + index * 16;
            const uint32_t nameOffset = Load32(e);
            std::string name = index == 0 || nameOffset >= namesSize ? "" : std::string(names + nameOffset, strnlen(names + nameOffset, namesSize - nameOffset));
            const std::string full = parent.empty() ? name : parent + "/" + name;
            if (Load32(e + 8) & 0x80000000)
            {
                const uint32_t first = Load32(e + 8) & 0x7FFFFFFF, count = Load32(e + 12);
                for (uint32_t child = first; child < first + count && child < entryCount; child++)
                    walk(child, full);
            }
            else if (full.compare(0, root.size(), root) == 0)
                files[full.substr(root.size())] = index;
        };
        walk(0, "");

        auto readEntry = [&](uint32_t index) -> std::optional<std::vector<uint8_t>>
        {
            const uint8_t* e = toc.data() + index * 16;
            const uint32_t size = Load32(e + 4), offset = Load32(e + 8), stored = Load32(e + 12);
            if ((stored & 0xC0000000) == 0xC0000000) // resource
                return std::nullopt;
            std::vector<uint8_t> raw(stored & 0x3FFFFFFF);
            file.clear();
            file.seekg(offset);
            if (!file.read(reinterpret_cast<char*>(raw.data()), raw.size()))
                return std::nullopt;
            if (!(stored & 0x40000000))
                return raw;
            std::vector<uint8_t> data(size);
            const int n = stbi_zlib_decode_noheader_buffer(reinterpret_cast<char*>(data.data()), int(size),
                reinterpret_cast<const char*>(raw.data()), int(raw.size()));
            if (n != int(size))
                return std::nullopt;
            return data;
        };

        // Where each file's slot ends: the next entry's data (or the table of contents' end).
        auto slotEnd = [&](uint32_t index)
        {
            const uint32_t offset = Load32(toc.data() + index * 16 + 8);
            uint64_t end = overlay->originalSize;
            for (uint32_t i = 0; i < entryCount; i++)
            {
                const uint8_t* e = toc.data() + i * 16;
                const uint32_t w2 = Load32(e + 8), w3 = Load32(e + 12);
                if (w2 & 0x80000000)
                    continue;
                const uint32_t other = (w3 & 0xC0000000) == 0xC0000000 ? (w2 & 0x7FFFFF00) : w2;
                if (other > offset && other < end)
                    end = other;
            }
            return end;
        };
        uint64_t appendAt = (overlay->originalSize + 0x7FF) & ~uint64_t(0x7FF);
        auto replace = [&](uint32_t index, const std::vector<uint8_t>& data)
        {
            uint8_t* e = toc.data() + index * 16;
            uint64_t at = Load32(e + 8);
            if (at + data.size() > slotEnd(index))
            {
                at = appendAt;
                appendAt = (appendAt + data.size() + 0x7FF) & ~uint64_t(0x7FF);
            }
            Store32(e + 4, uint32_t(data.size()));
            Store32(e + 8, uint32_t(at));
            Store32(e + 12, uint32_t(data.size())); // stored uncompressed
            overlay->regions.emplace_back(at, data);
            return at;
        };

        uint32_t changed = 0;
        if (auto it = files.find("data/frontend_menus.xml"); it != files.end())
        {
            if (auto data = readEntry(it->second))
            {
                std::string xml(data->begin(), data->end());
                if (const auto screens = PatchMenus(xml))
                {
                    overlay->menu = screens;
                    overlay->menuBegin = replace(it->second, std::vector<uint8_t>(xml.begin(), xml.end()));
                    overlay->menuEnd = overlay->menuBegin + xml.size();
                    changed++;
                }
            }
        }
        if (auto it = files.find("data/loadingscreens_360.dat"); App::s_isSkipIntro && it != files.end())
        {
            if (auto data = readEntry(it->second))
            {
                std::string dat(data->begin(), data->end());
                if (PatchLoadingScreens(dat))
                {
                    replace(it->second, std::vector<uint8_t>(dat.begin(), dat.end()));
                    changed++;
                }
                else
                    LOGN_WARNING("RpfOverlay: no intro screens found in data/loadingscreens_360.dat, --skip-intro has no effect");
            }
        }
        const std::string label = std::string("Exit to ") + RpfOverlay::PlatformName();
        std::vector<std::pair<std::string, std::string>> keys{ { kExitLabel, label } };
        uint32_t textCount = 0;
        const auto* texts = GameMenuSettings::Texts(&textCount);
        for (uint32_t i = 0; i < textCount; i++)
            keys.emplace_back(texts[i].key, texts[i].text);
        for (auto& [name, index] : files)
        {
            if (name.rfind("text/", 0) != 0 || name.size() < 4 || name.compare(name.size() - 4, 4, ".gxt") != 0)
                continue;
            if (auto data = readEntry(index); data && PatchText(*data, keys))
            {
                // The added keys must fit the file's slot padding when they can: appending past
                // the archive's end grows what the game reads into memory at startup (one big
                // read of the whole archive), and appending all five .gxt files at once (+15 MB)
                // made it fail at startup (see docs/engine-notes.md). One relocated .gxt is
                // +~3 MB, which works - so only the languages whose padding is exhausted move.
                const uint32_t offset = Load32(toc.data() + index * 16 + 8);
                const uint64_t end = slotEnd(index);
                if (offset + data->size() > end)
                    LOGF_WARNING("RpfOverlay: {} does not fit its slot with the menu texts ({} bytes, slot holds {}); relocating it past the archive's end",
                        name, data->size(), end - offset);
                else if (end - (offset + data->size()) < 256)
                    LOGF_WARNING("RpfOverlay: {} fits its slot with only {} bytes to spare; the next menu texts will relocate it", name, end - (offset + data->size()));
                replace(index, *data); // moves the file past the archive's end when it does not fit
                changed++;
            }
            else
                LOGF_WARNING("RpfOverlay: could not add the menu label to {}", name);
        }
        if (changed == 0)
            return nullptr;

        if (encrypted != 0 && !Aes16(*key, toc, true))
            return nullptr;
        overlay->regions.emplace_back(0x800, std::move(toc));
        LOGF_UTILITY("RpfOverlay: {} file(s) changed in {} (\"{}\" in the Game menu), {} bytes added", changed,
            root.empty() ? path.filename().string() : path.parent_path().filename().string() + "/" + path.filename().string(), label, overlay->Size() - overlay->originalSize);
        return overlay;
    }
}

std::optional<RpfOverlay::MenuScreens> RpfOverlay::MenuExitScreens()
{
    const MenuScreens* screens = g_menuScreens.load(std::memory_order_acquire);
    return screens != nullptr ? std::optional(*screens) : std::nullopt;
}

const char* RpfOverlay::PlatformName()
{
#ifdef _WIN32
    return "Windows";
#else
    static const std::string s_name = []
    {
        utsname info{};
        return uname(&info) == 0 && info.sysname[0] != 0 ? std::string(info.sysname) : std::string("Linux");
    }();
    return s_name.c_str();
#endif
}

const RpfOverlay::Overlay* RpfOverlay::Get(const std::filesystem::path& archive)
{
    static std::mutex s_mutex;
    static std::map<std::filesystem::path, std::unique_ptr<Overlay>> s_overlays;

    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(archive, ec);
    std::lock_guard lock(s_mutex);
    auto it = s_overlays.find(canonical);
    if (it == s_overlays.end())
    {
        std::string name = canonical.filename().string();
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        std::unique_ptr<Overlay> overlay;
        if (name == "common.rpf")
            overlay = BuildCommon(canonical, "");
        else if (g_game.episodeArchives && name == "dlc.rpf")
            overlay = BuildCommon(canonical, "common/");
        it = s_overlays.emplace(canonical, std::move(overlay)).first;
        if (name == "common.rpf" && it->second != nullptr && it->second->menu)
            g_menuScreens.store(&*it->second->menu, std::memory_order_release);
    }
    return it->second.get();
}

uint32_t RpfOverlay::ApplyToRead(const Overlay& overlay, uint64_t offset, uint8_t* buffer, uint32_t length, uint32_t bytesRead)
{
    const uint64_t end = offset + length;
    const uint64_t size = overlay.Size();
    if (overlay.menu && offset < overlay.menuEnd && end > overlay.menuBegin)
        g_menuScreens.store(&*overlay.menu, std::memory_order_release);
    // Past the end of the real file: zeros unless a region covers it.
    if (end > overlay.originalSize && size > overlay.originalSize)
    {
        const uint64_t from = std::max(offset, overlay.originalSize), to = std::min(end, size);
        if (to > from)
            memset(buffer + (from - offset), 0, to - from);
    }
    for (const auto& [at, data] : overlay.regions)
    {
        const uint64_t from = std::max(offset, at), to = std::min(end, at + data.size());
        if (to > from)
            memcpy(buffer + (from - offset), data.data() + (from - at), to - from);
    }
    const uint64_t validEnd = std::min(end, size);
    return validEnd > offset ? std::max<uint32_t>(bytesRead, uint32_t(validEnd - offset)) : bytesRead;
}
