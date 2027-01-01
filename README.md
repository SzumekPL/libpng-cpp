<p align="center">
  <img width="541" src="docs/logo.svg" alt="libpng-cpp: png images for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-3b82f6?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/libpng-1.6.59-34d399?style=flat-square" alt="libpng 1.6.59">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 30 lines in C, 4 with libpng-cpp">

**The libpng you know, without the pain of C.**

A small C++17/C++23 wrapper for [libpng](https://github.com/pnggroup/libpng) 1.6.59, the C library that reads and writes PNG images.

- **Easy:** a file in, pixels in a `std::vector` out, 8 or 16 bits per sample.
- **Safe:** no `setjmp`/`longjmp` in your code, and a size limit against harmful files.
- **Clear:** errors are values (`std::expected`), or exceptions with `png::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 119278 cases compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(libpng-cpp)
target_link_libraries(my_app PRIVATE libpng_cpp::libpng_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(libpng_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE libpng_cpp::libpng_cpp)
```

The install puts the headers `png.h`, `pngconf.h`, `pnglibconf.h` and the two C++17 headers in the subfolder `libpng_cpp`, and names the C library (libpng together with zlib) `libpng_cpp_c`, so it does not overwrite the files of a system libpng or zlib.

</details>

### Step 2. Use it

```cpp
#include <png.hpp>
#include <cstdint>
#include <cstdio>
#include <vector>

int main()
{
    // 100 x 50 RGB pixels, one row after another
    const std::vector<std::uint8_t> pixels(100 * 50 * 3, 200);

    if (auto r = png::encodeFile("gray.png", {pixels, 100, 50, 100 * 3, png::PixelFormat::RGB}); !r) {
        std::fprintf(stderr, "encode: %s\n", r.error().message.c_str());
        return 1;
    }
    auto image = png::decodeFile("gray.png", 100'000'000); // at most 100 MB of pixels, RGBA by default
    if (!image) {
        std::fprintf(stderr, "decode: %s\n", image.error().message.c_str());
        return 1;
    }
    std::printf("%d x %d, %zu bytes\n", image->width, image->height, image->pixels.size());
}
```

In memory, with 16 bits and with text, here with exceptions (`png::orThrow` throws `std::system_error`):

```cpp
// a height map: samples are normal std::uint16_t, the wrapper takes care of the byte order
png::Image16 map = png::orThrow(png::decode<std::uint16_t>(file, 100'000'000, png::PixelFormat::Gray));
map.pixels[y * map.stride + x] += 100;
map.text.push_back({"Author", "Zażółć gęślą jaźń"}); // UTF-8
std::vector<std::uint8_t> out = png::orThrow(png::encode(map, 9)); // 9: the smallest file
```

## 📖 API

| Call | What it does |
|---|---|
| `png::info(data)` | Reads the header without decoding: `width`, `height`, `colorType`, `bitDepth`, `hasAlpha`, `interlaced`. |
| `png::decode(data, maxBytes, format = RGBA)` | Decodes to `png::Image` (8 bits). More bytes of pixels than `maxBytes` is the error `too_large`, before they are allocated. |
| `png::decode<std::uint16_t>(data, maxBytes, format = RGBA)` | The same, to `png::Image16` (16 bits). |
| `png::encode(view, level = 6)` | Writes the image as a PNG file and returns `png::Bytes`. Takes 8 and 16 bits. `level`: 0 (no compression), 1 (fast) – 9 (the smallest file). |
| `png::infoFile(path)`, `png::decodeFile(path, ...)`, `png::encodeFile(path, view, level = 6)` | The same with a file. The path is a `std::filesystem::path`, so letters outside ASCII work on Windows too. |
| `png::Image`, `png::Image16` | An image that owns its pixels: `pixels`, `width`, `height`, `stride`, `format`, `text`. It changes into a view by itself. |
| `png::ImageView`, `png::ImageView16` | The same with pixels owned by someone else (`png::span<const T>`). Row `y` starts at `pixels[y * stride]`; `stride` counts samples, not bytes. |
| `png::PixelFormat` | `Gray`, `GrayAlpha`, `RGB`, `RGBA`: the order of samples. The color is not multiplied by alpha. |
| `png::channels(format)` | The number of samples per pixel, 1–4. |
| `png::ColorType` | How the file is saved: `Gray`, `RGB`, `Palette`, `GrayAlpha`, `RGBA`. |
| `png::Text` | A text entry: `key` and `text` in UTF-8. Latin-1 from the file is converted. Text that the file calls UTF-8 is not checked. |
| `png::Input` | The input of `info` and `decode`: `std::string`, `std::vector<std::uint8_t>`, `std::span`, a literal, without a cast. |
| `png::Bytes` | `std::vector<std::uint8_t>` |
| `png::Result<T>` | `png::expected<T, png::Error>` |
| `png::expected`, `png::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `png::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

## 🖼️ What you get when decoding

- **Every file in every format.** Palette, 1, 2, 4, 8 and 16 bits, transparency from tRNS and interlacing (Adam7) need
  no settings.
- **16 bits** are `std::uint16_t` in the byte order of your machine. A PNG file is big-endian; the wrapper converts it.
- **Depth.** Fewer bits are stretched to the full range (a 4-bit 15 becomes 255, an 8-bit 255 becomes 65535). From 16 to
  8 bits the values are rounded.
- **Gamma and sRGB.** The samples are the same as in the file. The wrapper does not correct gamma and does not manage
  color: gAMA, sRGB, cHRM and iCCP are ignored. So height maps and other data pass without changes, but a rare file
  with a gamma other than sRGB will be too light or too dark.
- **Color to gray** is calculated by libpng: 0.21 R + 0.72 G + 0.07 B. This is the only place where the chunks gAMA,
  sRGB and cHRM change something.
- **A format without alpha** drops the alpha and does not mix with a background. Transparent pixels can hide any colors.
  `info().hasAlpha` tells you if there is alpha.
- **A file cut** in any place is the error `truncated`, also when one byte is missing at the end. You never get
  half of an image.
- **A wrong checksum** in the pixels, palette or header is an error. In a helper chunk (text, but also tRNS, which is
  transparency) libpng skips this chunk and decodes the rest, and the wrapper does the same.
- **Data after the end of the PNG** (after IEND) is ignored.

## 💾 Writing

- The file has the same format and depth as the image, without interlacing and without color chunks. Programs treat such
  a file as sRGB.
- A side of the image: 1–1000000 pixels (a libpng limit). The last row in a view does not have to be filled up to
  `stride`.
- A text key is 1–79 printable ASCII characters, without spaces at the ends and without double spaces. Text with only
  ASCII goes to tEXt, any other text goes to iTXt. The wrapper does not check if it is correct UTF-8.
- `decode` gives keys as they are in the file, also keys that are not allowed (e.g. with a letter outside ASCII).
  `encode` will not write such an image (`invalid_argument`) until you remove or change the entry in `text`.
- With wrong arguments `encodeFile` does not touch an existing file. After a system error, e.g. a full disk, an
  incomplete file can stay.

## 🚨 Errors

`result.error()` is `png::Error { std::error_code code; std::string message; }`. libpng has no error codes, only
texts, so the codes come from the wrapper (category `"libpng"`). Compare like this: `e.code == png::errc::truncated`.

| Code | When |
|---|---|
| `png::errc::not_png` | the data does not start like a PNG |
| `png::errc::truncated` | the data ends too early, also when it is empty |
| `png::errc::corrupt` | everything else that libpng rejects; `message` is its own text, e.g. `IDAT: CRC error` |
| `png::errc::too_large` | the pixels would take more than `maxBytes`, or libpng needs more than 64 MB for metadata (a long text counts about twice) |
| `std::errc::invalid_argument` | `encode`: level, size, view or text; `message` says what is wrong. A path with a NUL character |
| `std::errc::not_enough_memory` | libpng did not get memory |
| `std::errc::no_such_file_or_directory` and others from `errno` | an error when opening, reading or writing a file |

When there are several errors at once, `encode` reports the first one in this order: level, size, view, text.

## 🤔 Why not the simplified libpng API

libpng reports every error with `longjmp`, which skips C++ destructors. The simplified API (`png_image_*`) catches the
jump itself, but it is not enough: it changes 16 bits to linear light with color multiplied by alpha, converts 8 bits to
sRGB, does not give the bit depth, does not take a compression level and does not know texts. So the wrapper uses the
full API, and `setjmp` is in one small function (`detail::guarded`). Below it no object with a destructor is created.

## 🔍 Differences from the C API

The test compares the wrapper with raw libpng, mostly on bad data: 119278 cases, and 94225 of them end with an error.
It uses all color types and depths, with and without interlacing, files cut in every place, every byte damaged
in three ways (once with a wrong and once with a corrected checksum), false sizes, and no memory in every allocation,
one after another. The pixels are also compared with values calculated without libpng. The differences below are there
on purpose. They are fixes:

<details>
<summary><b>Show all 8 differences</b></summary>
<br>

1. **`truncated` and `not_png` have their own codes.** In C there is only a text.
2. **`maxBytes`.** C has no limit: a file of 100 bytes can ask for 8 TB.
3. **A limit of 64 MB for metadata, and an error above it.** All memory that libpng takes for metadata counts. A long
   text takes it about twice, so one text can have up to about 32 MB. C keeps up to 998 texts of 8 MB each (8 GB from
   a file of 8 MB) and skips bigger and further ones without an error. A damaged helper chunk that asks for more than
   64 MB because of the damage is also an error.
4. **No memory for a chunk is an error.** C skips such a chunk (even tRNS, so the image changes) and says that all is
   well.
5. **A wrong text key is an error.** C silently saves a changed key. A NUL character in the text, where C would cut it,
   is also an error.
6. **A too small buffer or `stride`** is an error. C reads outside the buffer.
7. **The compression level is 0–9.** C also takes -1, which means 6.
8. **Nothing is printed.** Without your own handler functions, C writes warnings and errors to stderr.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. With FetchContent, CMake downloads libpng (git, the
release tag from the first `GIT_TAG` in `CMakeLists.txt`) and zlib 1.4, and builds one static library from them,
without the libpng programs and tests. You do not need a system zlib or libpng. It also downloads two headers that
replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and
[span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR:
  GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan
  (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package
  and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer libpng release tag.
  If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue
  `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each
  release). You can also start it by hand (Actions → Upstream → Run workflow). It watches and updates the zlib tag in the same way.

</details>

## 🚧 Limits

- Not supported: APNG, reading in parts, writing with a palette, with interlacing or with 1, 2 and 4 bits, your own
  chunks and allocators, color profiles, gamma, resolution (pHYs), time (tIME) and EXIF.
- `info` does not return texts. The language from iTXt is ignored. About 4300 short texts fit in the limit of 64 MB, and
  about 1600 compressed texts longer than 1 KB. With more of them `decode` returns `too_large`.
- A harmful file can take about 1 s for each of its megabytes, because libpng unpacks a text before it rejects it.
  Limit the size of files from a source you do not trust.
- You can decode and write separate images in many threads at the same time.
- The result is a normal `std::vector`: when there is no memory for it, `decode` throws `std::bad_alloc`, and `encode`
  only when the image has texts.

## 📄 License

libpng has its own license (PNG Reference Library License version 2, file `LICENSE` in its source), and zlib has the zlib
license. Both allow any use, also in closed programs, and both libraries are linked statically here.
The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own
licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
