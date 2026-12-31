#include <kernel/function.h>
#include <stdafx.h>

// XeCryptSha* streaming SHA-1 (imported by Episodes from Liberty City, not by GTA IV).
// Guest layout of XECRYPT_SHA_STATE: bytes hashed so far, the five state words, the partial block.
struct XeCryptShaState
{
    be<uint32_t> count;
    be<uint32_t> state[5];
    uint8_t buffer[64];
};
static_assert(sizeof(XeCryptShaState) == 0x58);

static void ShaTransform(XeCryptShaState* sha)
{
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t(sha->buffer[i * 4]) << 24) | (uint32_t(sha->buffer[i * 4 + 1]) << 16) | (uint32_t(sha->buffer[i * 4 + 2]) << 8) | sha->buffer[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = sha->state[0], b = sha->state[1], c = sha->state[2], d = sha->state[3], e = sha->state[4];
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
    sha->state[0] = sha->state[0] + a;
    sha->state[1] = sha->state[1] + b;
    sha->state[2] = sha->state[2] + c;
    sha->state[3] = sha->state[3] + d;
    sha->state[4] = sha->state[4] + e;
}

static void XeCryptShaInit(XeCryptShaState* sha)
{
    static constexpr uint32_t kInitial[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    sha->count = 0;
    for (int i = 0; i < 5; i++)
        sha->state[i] = kInitial[i];
}

static void XeCryptShaUpdate(XeCryptShaState* sha, const uint8_t* input, uint32_t size)
{
    uint32_t used = uint32_t(sha->count) & 63;
    sha->count = uint32_t(sha->count) + size;
    while (size != 0)
    {
        const uint32_t chunk = std::min(size, 64 - used);
        memcpy(sha->buffer + used, input, chunk);
        input += chunk;
        size -= chunk;
        used += chunk;
        if (used == 64)
        {
            ShaTransform(sha);
            used = 0;
        }
    }
}

static void XeCryptShaFinal(XeCryptShaState* sha, uint8_t* output, uint32_t outputSize)
{
    const uint64_t bits = uint64_t(uint32_t(sha->count)) * 8;
    static constexpr uint8_t kPadding[64] = { 0x80 };
    XeCryptShaUpdate(sha, kPadding, ((55 - uint32_t(sha->count)) & 63) + 1);
    uint8_t length[8];
    for (int i = 0; i < 8; i++)
        length[i] = uint8_t(bits >> (56 - i * 8));
    XeCryptShaUpdate(sha, length, 8);
    memcpy(output, sha->state, std::min(outputSize, 20u)); // the state is big endian already
}

GUEST_FUNCTION_HOOK(__imp__XeCryptShaInit, XeCryptShaInit);
GUEST_FUNCTION_HOOK(__imp__XeCryptShaUpdate, XeCryptShaUpdate);
GUEST_FUNCTION_HOOK(__imp__XeCryptShaFinal, XeCryptShaFinal);
