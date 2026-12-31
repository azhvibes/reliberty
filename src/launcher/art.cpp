// The loading screens: textures/loadingscreens.xtd in xbox360.rpf (GTA IV) and in the episodes' DLC.rpf.
//
// An RPF2 archive has a table of contents, encrypted with the key in default.xex (kernel/xex_aes_key.h),
// and entries of which resources are "RSC05": the XDK's XMemCompress (LZX) stream of a structure part and
// a pixel part. An .xtd is a dictionary of Xenos textures, here 1024x1024 DXT1 and DXT5, tiled, which the
// game stretches to 16:9 and stacks: a painting and one or two layers in front of it.

#include "art.h"

#include <image.h>
#include <kernel/aes_ecb.h>
#include <kernel/xex_aes_key.h>
#include <lzx.h>
#include <mspack.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>

namespace
{
    using Bytes = std::vector<uint8_t>;

    // Big-endian reads that fail past the end.
    struct Reader
    {
        std::span<const uint8_t> data;
        bool failed = false;
        uint32_t U8(size_t at) { if (at >= data.size()) { failed = true; return 0; } return data[at]; }
        uint32_t U16(size_t at) { return (U8(at) << 8) | U8(at + 1); }
        uint32_t U32(size_t at) { return (U16(at) << 16) | U16(at + 2); }
        uint32_t U32Little(size_t at) { return U8(at) | (U8(at + 1) << 8) | (U8(at + 2) << 16) | (U8(at + 3) << 24); }
        std::string Text(size_t at)
        {
            std::string text;
            while (const uint32_t c = U8(at++))
                text += char(c);
            return text;
        }
    };

    Bytes ReadFile(const std::filesystem::path& path, uint64_t offset = 0, size_t size = SIZE_MAX)
    {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in)
            return {};
        const uint64_t length = uint64_t(in.tellg());
        if (offset >= length)
            return {};
        Bytes bytes(size_t(std::min<uint64_t>(size, length - offset)));
        in.seekg(std::streamoff(offset));
        in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
        return in ? bytes : Bytes();
    }

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return text;
    }

    // Any case: copies of a disc differ in it.
    std::filesystem::path Find(std::filesystem::path folder, std::initializer_list<const char*> names)
    {
        for (const char* name : names)
        {
            std::error_code ec;
            std::filesystem::path next;
            for (const auto& entry : std::filesystem::directory_iterator(folder, ec))
                if (Lower(entry.path().filename().string()) == name)
                    next = entry.path();
            if (next.empty())
                return {};
            folder = next;
        }
        return folder;
    }

    std::optional<std::array<uint8_t, 32>> ArchiveKey(const std::filesystem::path& gameFiles)
    {
        // The same in every version of the game: the first one found will do.
        static std::mutex s_mutex;
        static std::optional<std::array<uint8_t, 32>> s_key;
        std::lock_guard lock(s_mutex);
        if (!s_key)
        {
            const Bytes xex = ReadFile(Find(gameFiles, { "default.xex" }));
            if (xex.size() < 0x1000 || memcmp(xex.data(), "XEX2", 4) != 0)
                return std::nullopt;
            const Image image = Image::ParseImage(xex.data(), xex.size());
            if (image.data != nullptr)
                s_key = XexAesKey::Find(image.data.get(), image.size);
        }
        return s_key;
    }

    // An entry of the archive, by its path in lower case.
    Bytes ReadEntry(const std::filesystem::path& archive, const std::array<uint8_t, 32>& key, std::string_view wanted)
    {
        const Bytes header = ReadFile(archive, 0, 0x800);
        Reader h{ header };
        if (header.size() < 20 || memcmp(header.data(), "RPF2", 4) != 0)
            return {};
        const uint32_t tocSize = h.U32Little(4), count = h.U32Little(8), encrypted = h.U32Little(16);
        if (tocSize > (1u << 26) || uint64_t(count) * 16 > tocSize)
            return {};
        Bytes toc = ReadFile(archive, 0x800, tocSize);
        if (encrypted != 0)
            AesEcb256(key.data(), toc.data(), toc.size(), false);

        Reader t{ toc };
        const size_t names = size_t(count) * 16;
        uint32_t folder = 0;
        while (!t.failed)
        {
            const size_t slash = wanted.find('/');
            const std::string_view part = wanted.substr(0, slash);
            const uint32_t first = t.U32Little(folder * 16 + 8) & 0x7FFFFFFF, children = t.U32Little(folder * 16 + 12);
            uint32_t found = UINT32_MAX;
            for (uint32_t i = first; i < first + children && i < count && found == UINT32_MAX; i++)
                if (Lower(t.Text(names + t.U32Little(i * 16))) == part)
                    found = i;
            if (found == UINT32_MAX)
                return {};
            const uint32_t offset = t.U32Little(found * 16 + 8), size = t.U32Little(found * 16 + 12);
            const bool isFolder = (offset >> 31) != 0;
            if (slash == std::string_view::npos)
                return isFolder ? Bytes() : ReadFile(archive, offset & 0x7FFFFF00, size & 0x1FFFFFFF); // a resource
            if (!isFolder)
                return {};
            folder = found;
            wanted.remove_prefix(slash + 1);
        }
        return {};
    }

    // libmspack reads and writes through callbacks.
    struct Memory
    {
        uint8_t* data;
        size_t size, at;
    };

    void IgnoreMessage(mspack_file*, const char*, ...) {}

    struct Resource
    {
        Bytes data; // the structure, then the pixels
        size_t pixels = 0;
    };

    std::optional<Resource> Unpack(const Bytes& file)
    {
        Reader r{ file };
        if (file.size() < 20 || memcmp(file.data(), "RSC\x05", 4) != 0)
            return std::nullopt;
        const uint32_t flags = r.U32Little(8);
        const size_t structure = size_t(flags & 0x7FF) << (((flags >> 11) & 15) + 8);
        const size_t pixels = size_t((flags >> 15) & 0x7FF) << (((flags >> 26) & 15) + 8);
        const size_t total = structure + pixels, end = std::min<size_t>(file.size(), 20 + size_t(r.U32(16)));
        if (total == 0 || total > (size_t(1) << 28))
            return std::nullopt;

        // The stream's blocks: compressed size, or 0xFF, uncompressed size, compressed size.
        Bytes stream;
        stream.reserve(end);
        for (size_t at = 20; at + 2 < end;)
        {
            size_t size;
            if (file[at] == 0xFF)
            {
                size = r.U16(at + 3);
                at += 5;
            }
            else
            {
                size = r.U16(at);
                at += 2;
            }
            if (size == 0 || at + size > end)
                break;
            stream.insert(stream.end(), file.begin() + std::ptrdiff_t(at), file.begin() + std::ptrdiff_t(at + size));
            at += size;
        }

        Resource resource;
        resource.data.resize(total);
        resource.pixels = structure;
        mspack_system system{};
        system.read = [](mspack_file* f, void* buffer, int bytes)
        {
            Memory& m = *reinterpret_cast<Memory*>(f);
            const size_t n = std::min(size_t(bytes), m.size - m.at);
            memcpy(buffer, m.data + m.at, n);
            m.at += n;
            return int(n);
        };
        system.write = [](mspack_file* f, void* buffer, int bytes)
        {
            Memory& m = *reinterpret_cast<Memory*>(f);
            const size_t n = std::min(size_t(bytes), m.size - m.at);
            memcpy(m.data + m.at, buffer, n);
            m.at += n;
            return bytes;
        };
        system.alloc = [](mspack_system*, size_t bytes) { return calloc(1, bytes); };
        system.free = [](void* memory) { free(memory); };
        system.copy = [](void* from, void* to, size_t bytes) { memcpy(to, from, bytes); };
        system.message = IgnoreMessage;
        Memory in{ stream.data(), stream.size(), 0 }, out{ resource.data.data(), total, 0 };
        lzxd_stream* lzx = lzxd_init(&system, reinterpret_cast<mspack_file*>(&in), reinterpret_cast<mspack_file*>(&out), 17, 0, 0x10000, off_t(total), 0);
        if (lzx == nullptr)
            return std::nullopt;
        lzxd_decompress(lzx, off_t(total)); // the last block can end early: what is there counts
        lzxd_free(lzx);
        if (out.at < structure)
            return std::nullopt;
        return resource;
    }

    struct Texture
    {
        int width = 0, height = 0;
        std::vector<uint8_t> pixels; // RGBA
    };

    // Where a block of a tiled surface is, in blocks (XGAddress2DTiledOffset).
    uint32_t TiledOffset(uint32_t x, uint32_t y, uint32_t width, uint32_t blockBytes)
    {
        const uint32_t aligned = (width + 31) & ~31u, log = (blockBytes >> 2) + ((blockBytes >> 1) >> (blockBytes >> 2));
        const uint32_t macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log + 7);
        const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << log;
        const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + log)) + ((y & 1) << 4);
        return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> log;
    }

    void DecodeBlock(const uint8_t* block, bool alpha, uint8_t* out, size_t pitch)
    {
        const uint8_t* color = alpha ? block + 8 : block;
        const auto expand = [](uint32_t c, int* rgb)
        {
            rgb[0] = int((c >> 11) * 255 / 31);
            rgb[1] = int(((c >> 5) & 63) * 255 / 63);
            rgb[2] = int((c & 31) * 255 / 31);
        };
        const uint32_t c0 = color[0] | (color[1] << 8), c1 = color[2] | (color[3] << 8);
        int palette[4][4] = {};
        expand(c0, palette[0]);
        expand(c1, palette[1]);
        const bool four = alpha || c0 > c1;
        for (int i = 0; i < 3; i++)
        {
            palette[2][i] = four ? (2 * palette[0][i] + palette[1][i]) / 3 : (palette[0][i] + palette[1][i]) / 2;
            palette[3][i] = four ? (palette[0][i] + 2 * palette[1][i]) / 3 : 0;
        }
        palette[0][3] = palette[1][3] = palette[2][3] = 255;
        palette[3][3] = four ? 255 : 0;
        const uint32_t indices = color[4] | (color[5] << 8) | (color[6] << 16) | (uint32_t(color[7]) << 24);

        int alphas[8] = {};
        uint64_t alphaIndices = 0;
        if (alpha)
        {
            alphas[0] = block[0];
            alphas[1] = block[1];
            for (int i = 2; i < 8; i++)
                alphas[i] = alphas[0] > alphas[1] ? ((8 - i) * alphas[0] + (i - 1) * alphas[1]) / 7
                    : i < 6 ? ((6 - i) * alphas[0] + (i - 1) * alphas[1]) / 5 : i == 6 ? 0 : 255;
            for (int i = 0; i < 6; i++)
                alphaIndices |= uint64_t(block[2 + i]) << (8 * i);
        }
        for (int i = 0; i < 16; i++)
        {
            uint8_t* pixel = out + size_t(i / 4) * pitch + size_t(i % 4) * 4;
            const int* entry = palette[(indices >> (2 * i)) & 3];
            for (int k = 0; k < 4; k++)
                pixel[k] = uint8_t(entry[k]);
            if (alpha)
                pixel[3] = uint8_t(alphas[(alphaIndices >> (3 * i)) & 7]);
        }
    }

    // The texture of that name ("1_2") in the dictionary.
    std::optional<Texture> Decode(const Resource& resource, std::string_view wanted)
    {
        Reader r{ resource.data };
        constexpr uint32_t kOffset = 0x0FFFFFFF; // pointers have the resource's segment on top
        const uint32_t count = r.U16(0x1C), list = r.U32(0x18) & kOffset;
        for (uint32_t i = 0; i < count && !r.failed; i++)
        {
            const uint32_t entry = r.U32(list + 4 * i) & kOffset;
            std::string name = Lower(r.Text(r.U32(entry + 0x14) & kOffset));
            if (const size_t at = name.find_last_of("/\\:"); at != std::string::npos)
                name.erase(0, at + 1);
            if (name != std::string(wanted) + ".dds" && name != wanted)
                continue;

            Texture texture;
            texture.width = int(r.U16(entry + 0x1C));
            texture.height = int(r.U16(entry + 0x1E));
            const uint32_t d3d = r.U32(entry + 0x18) & kOffset, fetch0 = r.U32(d3d + 0x1C), fetch1 = r.U32(d3d + 0x20);
            const uint32_t format = fetch1 & 63, base = fetch1 & 0x0FFFF000;
            const bool swapped = ((fetch1 >> 6) & 3) == 1, tiled = (fetch0 >> 31) != 0;
            if (r.failed || (format != 18 && format != 20) || texture.width <= 0 || texture.height <= 0 || texture.width > 4096 || texture.height > 4096)
                return std::nullopt;
            const uint32_t blockBytes = format == 18 ? 8 : 16;
            const uint32_t across = uint32_t(texture.width + 3) / 4, down = uint32_t(texture.height + 3) / 4;
            const uint32_t pitch = std::max(((fetch0 >> 22) & 0x1FF) * 32 / 4, across);
            const size_t rowBytes = size_t(across) * 16;
            std::vector<uint8_t> pixels(rowBytes * down * 4);
            for (uint32_t y = 0; y < down; y++)
            {
                for (uint32_t x = 0; x < across; x++)
                {
                    const size_t from = resource.pixels + base + size_t(tiled ? TiledOffset(x, y, pitch, blockBytes) : y * pitch + x) * blockBytes;
                    if (from + blockBytes > resource.data.size())
                        return std::nullopt;
                    uint8_t block[16];
                    for (uint32_t k = 0; k < blockBytes; k++)
                        block[k] = resource.data[from + (swapped ? k ^ 1 : k)];
                    DecodeBlock(block, format == 20, pixels.data() + size_t(y) * 4 * rowBytes + size_t(x) * 16, rowBytes);
                }
            }
            texture.width = int(across * 4);
            texture.height = int(down * 4);
            texture.pixels = std::move(pixels);
            return texture;
        }
        return std::nullopt;
    }

    // Draws the texture over the picture at (left, top), scaled to width x height, its colours times
    // `brightness`.
    void Composite(Art::Picture& picture, const Texture& texture, float left, float top, float width, float height, float brightness)
    {
        const int x0 = std::max(0, int(std::floor(left))), x1 = std::min(picture.width, int(std::ceil(left + width)));
        const int y0 = std::max(0, int(std::floor(top))), y1 = std::min(picture.height, int(std::ceil(top + height)));
        const float stepX = float(texture.width) / width, stepY = float(texture.height) / height;
        for (int y = y0; y < y1; y++)
        {
            const float v = (float(y) + 0.5f - top) * stepY - 0.5f;
            const int row = int(std::floor(v)), rowA = std::clamp(row, 0, texture.height - 1), rowB = std::clamp(row + 1, 0, texture.height - 1);
            const float fy = v - float(row);
            for (int x = x0; x < x1; x++)
            {
                const float u = (float(x) + 0.5f - left) * stepX - 0.5f;
                const int column = int(std::floor(u)), columnA = std::clamp(column, 0, texture.width - 1), columnB = std::clamp(column + 1, 0, texture.width - 1);
                const float fx = u - float(column);
                const uint8_t* corners[4] = {
                    &texture.pixels[(size_t(rowA) * size_t(texture.width) + size_t(columnA)) * 4], &texture.pixels[(size_t(rowA) * size_t(texture.width) + size_t(columnB)) * 4],
                    &texture.pixels[(size_t(rowB) * size_t(texture.width) + size_t(columnA)) * 4], &texture.pixels[(size_t(rowB) * size_t(texture.width) + size_t(columnB)) * 4] };
                const float weights[4] = { (1.0f - fx) * (1.0f - fy), fx * (1.0f - fy), (1.0f - fx) * fy, fx * fy };
                float color[3] = {}, alpha = 0.0f; // colours weighted by alpha, or edges get the hidden pixels' colour
                for (int i = 0; i < 4; i++)
                {
                    const float a = weights[i] * float(corners[i][3]) / 255.0f;
                    alpha += a;
                    for (int k = 0; k < 3; k++)
                        color[k] += a * float(corners[i][k]);
                }
                uint8_t* out = &picture.pixels[(size_t(y) * size_t(picture.width) + size_t(x)) * 4];
                for (int k = 0; k < 3; k++)
                    out[k] = uint8_t(std::clamp(color[k] * brightness + float(out[k]) * (1.0f - alpha) + 0.5f, 0.0f, 255.0f));
            }
        }
    }

    // What the pictures are made of. The layers are moved so that their people stand clear of the menu.
    struct Scene
    {
        const char* game;        // the key's start
        const char* painting;
        std::array<const char*, 2> layers;
        float brightness;        // of the painting
        float shift;             // of the layers, in picture widths
    };
    constexpr Scene kScenes[] =
    {
        { "gta4-", "1_1", { "1_2", "1_3" }, 0.6f, 0.0f },
        { "tlad-", "3_1", { "3_2", nullptr }, 0.32f, -0.22f },
        { "tbogt-", "5_1", { "3_2", nullptr }, 0.7f, -0.02f },
    };
}

std::optional<Art::Picture> Art::Load(const std::filesystem::path& gameFiles, const std::string& key, int height)
{
    const Scene* scene = nullptr;
    for (const Scene& candidate : kScenes)
        if (key.starts_with(candidate.game))
            scene = &candidate;
    if (scene == nullptr || gameFiles.empty() || height <= 0)
        return std::nullopt;

    const auto archiveKey = ArchiveKey(gameFiles);
    if (!archiveKey)
        return std::nullopt;
    const std::string_view game = scene->game;
    const Bytes file = game == "gta4-" ? ReadEntry(Find(gameFiles, { "xbox360.rpf" }), *archiveKey, "textures/loadingscreens.xtd")
        : ReadEntry(Find(gameFiles, { game == "tlad-" ? "dlc1" : "dlc2", "dlc.rpf" }), *archiveKey, "xbox360/textures/loadingscreens.xtd");
    const auto resource = Unpack(file);
    if (!resource)
        return std::nullopt;

    const auto painting = Decode(*resource, scene->painting);
    if (!painting)
        return std::nullopt;
    Picture picture;
    picture.height = height;
    picture.width = height * 16 / 9;
    picture.pixels.assign(size_t(picture.width) * size_t(picture.height) * 4, 255);
    const float w = float(picture.width), h = float(picture.height);
    Composite(picture, *painting, -0.045f * w, -0.045f * h, 1.09f * w, 1.09f * h, scene->brightness);
    for (const char* name : scene->layers)
        if (name != nullptr)
            if (const auto layer = Decode(*resource, name))
                Composite(picture, *layer, (scene->shift - 0.01f) * w, 0.0f, 1.02f * w, 1.02f * h, 1.0f);
    return picture;
}
