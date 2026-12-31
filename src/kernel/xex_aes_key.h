#pragma once

// GTA IV's RPF archives are encrypted with an AES-256 key stored in the game executable. The
// key is found by its SHA-1 (the approach SparkIV/OpenIV use), so no offsets are hard-coded and
// the key itself never has to be distributed: the engine and the build both read it from the
// player's own default.xex.
//
// Header-only so the build's host tool (tools/hosttools/xex_tool.cpp) can use it as well.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <algorithm>

namespace XexAesKey
{
    // SHA-1 of exactly 32 bytes: one 64-byte block (data, 0x80, zeros, bit length 256).
    inline std::array<uint8_t, 20> Sha1Of32(const uint8_t* data)
    {
        auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
        uint32_t w[80];
        for (int i = 0; i < 8; i++)
            w[i] = (uint32_t(data[i * 4]) << 24) | (uint32_t(data[i * 4 + 1]) << 16) | (uint32_t(data[i * 4 + 2]) << 8) | data[i * 4 + 3];
        w[8] = 0x80000000;
        for (int i = 9; i < 15; i++)
            w[i] = 0;
        w[15] = 256;
        for (int i = 16; i < 80; i++)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++)
        {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;

        std::array<uint8_t, 20> digest{};
        for (int i = 0; i < 5; i++)
            for (int j = 0; j < 4; j++)
                digest[i * 4 + j] = uint8_t(h[i] >> (24 - j * 8));
        return digest;
    }

    // Searches the loaded (decrypted, decompressed) executable image for the RPF key.
    inline std::optional<std::array<uint8_t, 32>> Find(const uint8_t* image, size_t size)
    {
        static constexpr std::array<uint8_t, 20> kKeySha1 =
        {
            0xDE, 0xA3, 0x75, 0xEF, 0x1E, 0x6E, 0xF2, 0x22, 0x3A, 0x12,
            0x21, 0xC2, 0xC5, 0x75, 0xC4, 0x7B, 0xF1, 0x7E, 0xFA, 0x5E
        };

        // A key is 32 random bytes, hardly any of them equal, which is true of little else in the image:
        // those places first, which takes a tenth of the time, then the others.
        const auto looksRandom = [](const uint8_t* data)
        {
            uint64_t seen[4] = {};
            for (int i = 0; i < 32; i++)
                seen[data[i] >> 6] |= uint64_t(1) << (data[i] & 63);
            return std::popcount(seen[0]) + std::popcount(seen[1]) + std::popcount(seen[2]) + std::popcount(seen[3]) >= 27;
        };
        for (const bool random : { true, false })
        {
            for (size_t offset = 0; offset + 32 <= size; offset += 4) // PowerPC data is word aligned
            {
                if (looksRandom(image + offset) == random && Sha1Of32(image + offset) == kKeySha1)
                {
                    std::array<uint8_t, 32> key;
                    std::copy(image + offset, image + offset + 32, key.begin());
                    return key;
                }
            }
        }
        return std::nullopt;
    }
}
