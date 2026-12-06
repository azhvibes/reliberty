// svg_to_ico <in.svg> <out.ico>: the Windows icon of reliberty-builder.exe from docs/logo (built for
// the build machine; container-build.sh runs it before the Windows host tools are built). Each
// size is a PNG entry, which Windows reads since Vista.
// svg_to_ico --png <size> <in.svg> <out.png>: one PNG, the AppImage's icon (make_appimage.sh).

#include "svg.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

int main(int argc, char** argv)
{
    const bool png = argc == 5 && std::string_view(argv[1]) == "--png";
    if (argc != 3 && !png)
    {
        fprintf(stderr, "usage: svg_to_ico <in.svg> <out.ico> | svg_to_ico --png <size> <in.svg> <out.png>\n");
        return 1;
    }
    const char* input = png ? argv[3] : argv[1];
    const char* output = png ? argv[4] : argv[2];
    std::ifstream in(input, std::ios::binary);
    std::ostringstream svg;
    svg << in.rdbuf();

    if (png)
    {
        const Svg::Image image = Svg::Rasterize(svg.str(), atoi(argv[2]));
        if (image.rgba.empty())
        {
            fprintf(stderr, "svg_to_ico: cannot read %s\n", input);
            return 1;
        }
        return stbi_write_png(output, image.width, image.height, 4, image.rgba.data(), image.width * 4) ? 0 : 1;
    }

    const int sizes[] = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };
    std::vector<std::vector<unsigned char>> images;
    for (int size : sizes)
    {
        const Svg::Image image = Svg::Rasterize(svg.str(), size);
        if (image.rgba.empty())
        {
            fprintf(stderr, "svg_to_ico: cannot read %s\n", input);
            return 1;
        }
        int length = 0;
        unsigned char* png = stbi_write_png_to_mem(image.rgba.data(), image.width * 4, image.width, image.height, 4, &length);
        images.emplace_back(png, png + length);
        STBIW_FREE(png);
    }

    std::vector<unsigned char> ico;
    auto u16 = [&](unsigned value) { ico.push_back(value & 0xFF); ico.push_back((value >> 8) & 0xFF); };
    auto u32 = [&](unsigned value) { u16(value & 0xFFFF); u16(value >> 16); };
    u16(0);
    u16(1); // icon
    u16(unsigned(images.size()));
    unsigned offset = 6 + 16 * unsigned(images.size());
    for (size_t i = 0; i < images.size(); i++)
    {
        ico.push_back(sizes[i] >= 256 ? 0 : sizes[i]); // 0 means 256
        ico.push_back(sizes[i] >= 256 ? 0 : sizes[i]);
        ico.push_back(0); // no palette
        ico.push_back(0);
        u16(1);  // planes
        u16(32); // bits per pixel
        u32(unsigned(images[i].size()));
        u32(offset);
        offset += unsigned(images[i].size());
    }
    for (const auto& image : images)
        ico.insert(ico.end(), image.begin(), image.end());

    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(ico.data()), std::streamsize(ico.size()));
    return out ? 0 : 1;
}
