#pragma once

// Which game a default.xex is, from its header alone (the first few KB; nothing is decrypted).
//
// Header-only and without other dependencies, so reliberty-builder can use it as well.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <vector>

struct XexIdentity
{
    uint32_t mediaId = 0;   // differs between the pressings and versions of a game
    uint32_t titleId = 0;   // 545407F2 for both GTA IV and Episodes from Liberty City
    uint32_t imageSize = 0;
    uint32_t regions = 0;   // 0x000000FF North America, 0x0000FF00 Japan/Asia, 0x00FF0000 Europe; all: region-free

    static std::optional<XexIdentity> Read(const std::filesystem::path& xex)
    {
        std::ifstream in(xex, std::ios::binary);
        std::vector<uint8_t> data(0x4000);
        in.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size()));
        data.resize(size_t(in.gcount()));
        const auto word = [&](size_t at) -> uint32_t
        {
            if (at > data.size() || data.size() - at < 4)
                return 0;
            return (uint32_t(data[at]) << 24) | (uint32_t(data[at + 1]) << 16) | (uint32_t(data[at + 2]) << 8) | data[at + 3];
        };
        if (word(0) != 0x58455832) // XEX2
            return std::nullopt;

        XexIdentity identity;
        const size_t security = word(0x10);
        identity.imageSize = word(security + 4);
        identity.regions = word(security + 0x178);
        constexpr uint32_t kExecutionInfo = 0x00040006; // media ID, version, base version, title ID
        for (uint32_t i = 0; i < word(0x14) && i < 64; i++)
        {
            if (word(0x18 + i * 8) == kExecutionInfo)
            {
                const size_t info = word(0x1C + i * 8);
                identity.mediaId = word(info);
                identity.titleId = word(info + 12);
            }
        }
        return identity;
    }
};
