#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its macros (min, max, RGB) must not break png.hpp
#endif
#include <png.hpp>

int main()
{
    const png::Bytes pixels{255, 0, 0, 255, 0, 255, 0, 128}; // 2 x 1, RGBA
    const auto file = png::encode({pixels, 2, 1, 8, png::PixelFormat::RGBA});
    if (!file)
        return 1;
    const auto image = png::decode(*file, pixels.size());
    return image && image->pixels == pixels ? 0 : 1;
}
