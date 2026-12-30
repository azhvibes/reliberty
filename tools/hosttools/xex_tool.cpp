// Build-time helper that reads the player's default.xex (runs on the build machine).
//
//   xex_tool aes-key <default.xex> <output file>   writes the 32-byte RPF archive key
//   xex_tool shaders <default.xex> <output dir>    writes every Xbox 360 shader container
//                                                  embedded in the executable (D3D's and the
//                                                  game's built-in shaders, which are not in the
//                                                  .fxc files) to <guest address>.xsh
//   xex_tool image <default.xex> <output file>     writes the loaded image (base address in the
//                                                  log), for reverse engineering
//   xex_tool rpf-shaders <default.xex> <common.rpf> <output dir>
//                                                  writes every shader container in the archive's
//                                                  shaders/fxl_final/*.fxc to <effect>/<index>.xsh
//   xex_tool dir-shaders <directory> <output dir>  the same for a directory of .fxc files
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include <image.h>
#include <kernel/aes_ecb.h>
#include <kernel/xex_aes_key.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG // stb_image's zlib decoder is all this needs
#include <stb_image.h>

static uint32_t LoadBE32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

static int WriteShaders(const Image& image, const std::filesystem::path& outputDir)
{
    std::filesystem::create_directories(outputDir);
    const uint8_t* data = image.data.get();
    uint32_t written = 0;

    for (uint32_t i = 0; i + 0x24 <= image.size; i++)
    {
        const uint32_t flags = LoadBE32(data + i);
        if ((flags & 0xFFFFFF00) != 0x102A1100 || (flags & 0xFF) > 1)
            continue;

        const uint32_t size = LoadBE32(data + i + 4) + LoadBE32(data + i + 8);
        const uint32_t constantTableOffset = LoadBE32(data + i + 0x0C);
        if (size < 0x24 || size > 0x10000 || i + size > image.size || LoadBE32(data + i + 0x1C) != 0 ||
            LoadBE32(data + i + 0x20) != 0 || constantTableOffset == 0 || constantTableOffset >= size)
            continue;

        char name[64];
        snprintf(name, sizeof(name), "%08zX.xsh", image.base + i);
        std::ofstream out(outputDir / name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(data + i), size);
        written++;
        i += size - 1;
    }

    printf("xex_tool: %u shader containers written to %s\n", written, outputDir.string().c_str());
    return 0;
}

static int WriteAesKey(const Image& image, const std::filesystem::path& outputFile)
{
    const auto key = XexAesKey::Find(image.data.get(), image.size);
    if (!key)
    {
        fprintf(stderr, "xex_tool: RPF key not found (is this GTA IV's default.xex?)\n");
        return 1;
    }
    std::filesystem::create_directories(outputFile.parent_path());
    std::ofstream out(outputFile, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(key->data()), key->size());
    printf("xex_tool: RPF key written to %s\n", outputFile.string().c_str());
    return 0;
}

static uint32_t LoadLE32(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Calls `visit(path, data)` for every file in a GTA IV RPF2 archive (Xbox 360). The table of
// contents is AES-256-ECB encrypted (16 passes) with the key from default.xex; file data is stored
// raw, or raw-deflate-compressed when bit 30 of the size field is set; resource files are passed
// as stored (RSC header kept).
static bool ReadRpf(const std::array<uint8_t, 32>& key, const std::vector<uint8_t>& archive,
    const std::function<void(const std::string&, const uint8_t*, size_t)>& visit)
{
    if (archive.size() < 0x800 || memcmp(archive.data(), "RPF2", 4) != 0)
        return false;
    const uint32_t tocSize = LoadLE32(&archive[4]);
    const uint32_t entryCount = LoadLE32(&archive[8]);
    const uint32_t encrypted = LoadLE32(&archive[16]);
    if (0x800 + size_t(tocSize) > archive.size() || size_t(entryCount) * 16 > tocSize)
        return false;
    std::vector<uint8_t> toc(archive.begin() + 0x800, archive.begin() + 0x800 + tocSize);
    if (encrypted != 0)
        AesEcb256(key.data(), toc.data(), toc.size(), false);

    const char* names = reinterpret_cast<const char*>(toc.data()) + size_t(entryCount) * 16;
    const size_t namesSize = toc.size() - size_t(entryCount) * 16;
    auto nameAt = [&](uint32_t offset) {
        return offset < namesSize ? std::string(names + offset, strnlen(names + offset, namesSize - offset)) : std::string();
    };
    auto slice = [&](size_t offset, size_t size) -> std::pair<const uint8_t*, size_t> {
        offset = std::min(offset, archive.size());
        return { archive.data() + offset, std::min(size, archive.size() - offset) };
    };

    std::function<void(uint32_t, const std::string&)> walk = [&](uint32_t index, const std::string& path)
    {
        const uint8_t* entry = &toc[size_t(index) * 16];
        const uint32_t word2 = LoadLE32(entry + 8), word3 = LoadLE32(entry + 12);
        const std::string name = index != 0 ? nameAt(LoadLE32(entry)) : std::string();
        const std::string full = path.empty() ? name : path + "/" + name;
        if (word2 & 0x80000000) // directory: (flag | first child index), child count
        {
            const uint32_t first = word2 & 0x7FFFFFFF;
            for (uint32_t child = first; child < first + word3 && child < entryCount; child++)
                walk(child, index != 0 ? full : std::string());
            return;
        }
        if ((word3 & 0xC0000000) == 0xC0000000) // resource file
        {
            const auto [data, size] = slice(word2 & 0x7FFFFF00, word3 & 0x1FFFFFFF);
            visit(full, data, size);
            return;
        }
        const auto [data, size] = slice(word2, word3 & 0xBFFFFFFF);
        if ((word3 & 0x40000000) == 0)
        {
            visit(full, data, size);
            return;
        }
        int inflatedSize = 0;
        char* inflated = stbi_zlib_decode_noheader_malloc(reinterpret_cast<const char*>(data), int(size), &inflatedSize);
        if (inflated != nullptr)
            visit(full, reinterpret_cast<const uint8_t*>(inflated), size_t(inflatedSize));
        free(inflated);
    };
    if (entryCount != 0)
        walk(0, std::string());
    return true;
}

// In RAGE's .fxc files each Xbox 360 shader container (flags 0x102A11xx) follows a 16-bit
// size at an arbitrary byte offset, while XenosRecomp only looks at 4-byte aligned offsets.
static uint32_t WriteEffectShaders(const uint8_t* data, size_t size, const std::filesystem::path& outputDir)
{
    uint32_t index = 0;
    for (size_t start = 0; start + 3 <= size;)
    {
        if (data[start] != 0x10 || data[start + 1] != 0x2A || data[start + 2] != 0x11)
        {
            start++;
            continue;
        }
        const size_t match = start;
        start += 3; // matches do not overlap
        if (match < 2 || match + 0x24 > size)
            continue;
        const size_t containerSize = size_t(LoadBE32(data + match + 4)) + LoadBE32(data + match + 8);
        const uint32_t sizePrefix = uint32_t(data[match - 2]) | (uint32_t(data[match - 1]) << 8);
        if (containerSize != sizePrefix || LoadBE32(data + match + 0x1C) != 0 || LoadBE32(data + match + 0x20) != 0 ||
            match + containerSize > size)
            continue;
        std::filesystem::create_directories(outputDir);
        std::ofstream out(outputDir / (std::to_string(index++) + ".xsh"), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data + match), std::streamsize(containerSize));
    }
    return index;
}

// Loose effects (Episodes from Liberty City's update/shaders/fxl_final).
static int WriteDirectoryShaders(const std::filesystem::path& directory, const std::filesystem::path& outputDir)
{
    uint32_t written = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
    {
        if (entry.path().extension() != ".fxc")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        written += WriteEffectShaders(data.data(), data.size(), outputDir / entry.path().stem());
    }
    printf("xex_tool: %u shaders from %s written to %s\n", written, directory.string().c_str(), outputDir.string().c_str());
    return written != 0 ? 0 : 1;
}

static int WriteRpfShaders(const Image& image, const char* archivePath, const std::filesystem::path& outputDir)
{
    const auto key = XexAesKey::Find(image.data.get(), image.size);
    if (!key)
    {
        fprintf(stderr, "xex_tool: RPF key not found (is this GTA IV's default.xex?)\n");
        return 1;
    }
    std::ifstream in(archivePath, std::ios::binary);
    const std::vector<uint8_t> archive((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    uint32_t written = 0;
    const std::string prefix = "shaders/fxl_final/", suffix = ".fxc";
    const bool ok = ReadRpf(*key, archive, [&](const std::string& path, const uint8_t* data, size_t size)
    {
        if (path.compare(0, prefix.size(), prefix) != 0 || path.size() < suffix.size() ||
            path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0)
            return;
        written += WriteEffectShaders(data, size, outputDir / std::filesystem::path(path).stem());
    });
    if (!ok)
    {
        fprintf(stderr, "xex_tool: %s is not an RPF2 archive\n", archivePath);
        return 1;
    }
    printf("xex_tool: %u shaders from %s written to %s\n", written, archivePath, outputDir.string().c_str());
    return 0;
}

static int WriteImage(const Image& image, const std::filesystem::path& outputFile)
{
    std::ofstream out(outputFile, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(image.data.get()), image.size);
    printf("xex_tool: image 0x%08zX, %zu bytes, written to %s\n", size_t(image.base), size_t(image.size), outputFile.string().c_str());
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 4 && strcmp(argv[1], "dir-shaders") == 0)
        return WriteDirectoryShaders(argv[2], argv[3]);

    const bool rpf = argc == 5 && strcmp(argv[1], "rpf-shaders") == 0;
    if (!rpf && (argc != 4 || (strcmp(argv[1], "aes-key") != 0 && strcmp(argv[1], "shaders") != 0 && strcmp(argv[1], "image") != 0)))
    {
        fprintf(stderr, "Usage: xex_tool aes-key <default.xex> <output file>\n"
                        "       xex_tool shaders <default.xex> <output dir>\n"
                        "       xex_tool image <default.xex> <output file>\n"
                        "       xex_tool rpf-shaders <default.xex> <common.rpf> <output dir>\n");
        return 1;
    }

    std::ifstream in(argv[2], std::ios::binary);
    std::vector<uint8_t> xex((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const Image image = Image::ParseImage(xex.data(), xex.size());
    if (image.data == nullptr)
    {
        fprintf(stderr, "xex_tool: failed to load %s\n", argv[2]);
        return 1;
    }

    if (rpf)
        return WriteRpfShaders(image, argv[3], argv[4]);
    if (strcmp(argv[1], "image") == 0)
        return WriteImage(image, argv[3]);
    return strcmp(argv[1], "aes-key") == 0 ? WriteAesKey(image, argv[3]) : WriteShaders(image, argv[3]);
}
