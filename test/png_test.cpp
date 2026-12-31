#undef NDEBUG // keep asserts in Release builds
#include <png.hpp>

#include <array>
#include <cassert>
#include <cerrno>
#include <climits>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <new>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#pragma warning(disable : 4611) // setjmp in C++: the functions with it here own no objects
#endif
#ifdef _WIN32
#include <io.h>
#include <sys/locking.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input. libpng has no error codes, only texts:
// errc::corrupt must come with the same text as in C. The pixels are compared twice: with raw libpng, and with
// values computed here from the samples that were put into the file.
// Deliberate differences (fixes):
//  1. "The data ends too early" and "not a PNG file" have codes of their own. C has a text, or nothing.
//  2. More bytes of pixels than maxBytes: too_large, before they are allocated. C allocates what the header asks for.
//  3. Metadata for which libpng needs over 64 MB in all: too_large. C keeps up to 998 text chunks of 8 MB each, leaves
//     out every one over that and says OK.
//  4. No memory for a chunk is an error. C leaves the chunk out (even tRNS, so the picture changes) and says OK.
//  5. encode() refuses a text key that is not valid. C writes a changed key. It also refuses a NUL in a text, where C
//     would stop, and keys with letters over 126, which C takes for Latin-1.
//  6. A view whose span is too small for its size, or whose stride is shorter than a row, is an error. C reads past it.
//  7. Compression levels are 0..9. C also takes -1, which is 6.
//  8. Nothing is printed. C prints warnings and errors on stderr; CTest fails when it sees one (CMakeLists.txt).

// Every C++ allocation, and through the wrapper every one of libpng, goes through here: to see the biggest one, to
// count what is alive, and to make one fail.
#if defined(__GNUC__) && !defined(__clang__) // GCC inlines only one of the pair and takes free() for a mismatch
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
std::size_t largest = 0, total = 0, failOver = SIZE_MAX;
long alive = 0, failAt = 0; // failAt: 1 is the next allocation, 0 none
void* operator new(std::size_t n, const std::nothrow_t&) noexcept
{
    if (n > largest)
        largest = n;
    if (n > failOver || (failAt > 0 && --failAt == 0))
        return nullptr;
    void* const p = std::malloc(n ? n : 1);
    alive += p != nullptr;
    total += n;
    return p;
}
void* operator new(std::size_t n)
{
    void* const p = ::operator new(n, std::nothrow);
    if (!p)
        throw std::bad_alloc();
    return p;
}
void operator delete(void* p) noexcept
{
    alive -= p != nullptr;
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }

namespace {

using png::Bytes;
using png::errc;
using png::PixelFormat;

int compared = 0, errors = 0;
constexpr std::size_t kMax = 1 << 20; // for damaged headers
constexpr PixelFormat kFormats[] = {PixelFormat::Gray, PixelFormat::GrayAlpha, PixelFormat::RGB, PixelFormat::RGBA};

bool is(const png::Error& e, std::error_code code) { return e.code == code && e.message == code.message() && !e.message.empty(); }
bool isInvalid(const png::Error& e) { return e.code == std::errc::invalid_argument && !e.message.empty() && e.message != e.code.message(); }

Bytes cut(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }
Bytes cat(std::initializer_list<Bytes> parts)
{
    Bytes all;
    for (const Bytes& p : parts)
        all.insert(all.end(), p.begin(), p.end());
    return all;
}

// --- Chunks by hand --------------------------------------------------------------------------------------------------

Bytes be32(std::size_t v) { return {static_cast<std::uint8_t>(v >> 24), static_cast<std::uint8_t>(v >> 16), static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)}; }
std::size_t be32At(const Bytes& b, std::size_t i) { return std::size_t{b[i]} << 24 | std::size_t{b[i + 1]} << 16 | std::size_t{b[i + 2]} << 8 | b[i + 3]; }
Bytes crc(const std::uint8_t* p, std::size_t n)
{
    std::uint32_t c = 0xFFFFFFFF;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0u);
    }
    return be32(c ^ 0xFFFFFFFF);
}
Bytes chunk(std::string_view name, const Bytes& body)
{
    const Bytes named = cat({Bytes(name.begin(), name.end()), body});
    return cat({be32(body.size()), named, crc(named.data(), named.size())});
}
const Bytes kSignature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
Bytes ihdr(std::size_t w, std::size_t h, int depth, int type, int interlaced = 0)
{
    return chunk("IHDR", cat({be32(w), be32(h), {static_cast<std::uint8_t>(depth), static_cast<std::uint8_t>(type), 0, 0, static_cast<std::uint8_t>(interlaced)}}));
}
struct Place {
    std::size_t at, size; // of a whole chunk
};
Place find(const Bytes& file, std::string_view name)
{
    for (std::size_t i = 8;; i += 12 + be32At(file, i))
        if (std::memcmp(&file[i + 4], name.data(), 4) == 0)
            return {i, 12 + be32At(file, i)};
}
Bytes insertBefore(const Bytes& file, std::string_view name, const Bytes& what)
{
    Bytes r = file;
    r.insert(r.begin() + static_cast<std::ptrdiff_t>(find(file, name).at), what.begin(), what.end());
    return r;
}
// Makes the checksum of the chunk around byte i right again, so that libpng looks at the damage behind it.
void fixCrc(Bytes& file, std::size_t i)
{
    for (std::size_t at = 8; at + 12 <= file.size();) {
        const std::size_t size = be32At(file, at);
        if (size > file.size() - at - 12)
            return;
        if (i < at + 12 + size) {
            const Bytes c = crc(&file[at + 4], size + 4);
            std::memcpy(&file[at + 8 + size], c.data(), 4);
            return;
        }
        at += 12 + size;
    }
}

// --- Files with known samples, written by raw libpng -----------------------------------------------------------------

struct Spec {
    int type = PNG_COLOR_TYPE_RGB, depth = 8;
    bool interlaced = false, trns = false;
    int width = 9, height = 9;
    png_fixed_point gamma = 0; // of a gAMA chunk, 100000 is linear
};
using Pixel = std::array<unsigned, 4>; // R, G, B, A in 8 bits, or in 16 when the file has 16
struct Made {
    Bytes file;
    std::vector<Pixel> truth;
};

[[noreturn]] void PNGCBAPI jump(png_structp p, png_const_charp) { png_longjmp(p, 1); }
void PNGCBAPI ignore(png_structp, png_const_charp) {}
void PNGCBAPI append(png_structp p, png_bytep from, std::size_t n)
{
    Bytes& out = *static_cast<Bytes*>(png_get_io_ptr(p));
    out.insert(out.end(), from, from + n);
}
void PNGCBAPI noFlush(png_structp) {}

unsigned next()
{
    static std::uint32_t seed = 1;
    seed = seed * 1664525u + 1013904223u;
    return seed >> 12;
}

int colors(const Spec& s) { return s.depth < 5 ? 1 << s.depth : 20; } // in the palette; the last one is always opaque

void writeRows(png_structp p, png_infop i, Bytes& out, const Spec& s, const png_color* palette, const std::uint8_t* alphas, const png_color_16* key, std::uint8_t** rows)
{
    if (setjmp(png_jmpbuf(p)))
        assert(!"libpng cannot write the test file");
    png_set_write_fn(p, &out, append, noFlush);
    png_set_IHDR(p, i, static_cast<png_uint_32>(s.width), static_cast<png_uint_32>(s.height), s.depth, s.type, s.interlaced ? PNG_INTERLACE_ADAM7 : PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
    const bool indexed = s.type == PNG_COLOR_TYPE_PALETTE;
    if (indexed)
        png_set_PLTE(p, i, palette, colors(s));
    if (s.trns)
        png_set_tRNS(p, i, indexed ? alphas : nullptr, indexed ? colors(s) - 1 : 0, indexed ? nullptr : key);
    if (s.gamma)
        png_set_gAMA_fixed(p, i, s.gamma);
    png_write_info(p, i);
    png_write_image(p, rows);
    png_write_end(p, i);
}

Made make(const Spec& s)
{
    const unsigned top = (1u << s.depth) - 1; // the largest sample
    const bool indexed = s.type == PNG_COLOR_TYPE_PALETTE, color = s.type & PNG_COLOR_MASK_COLOR, alpha = s.type & PNG_COLOR_MASK_ALPHA;
    const unsigned full = s.depth == 16 ? 65535 : 255;
    std::vector<png_color> palette(256);
    Bytes alphas(256);
    for (std::size_t n = 0; n < 256; ++n) {
        palette[n] = {static_cast<png_byte>(next()), static_cast<png_byte>(next()), static_cast<png_byte>(next())};
        alphas[n] = static_cast<std::uint8_t>(next());
    }
    // The transparent color is that of the first pixel, so that at least one has it.
    unsigned first[4] = {};
    Made made;
    std::vector<Bytes> rows(static_cast<std::size_t>(s.height));
    for (Bytes& row : rows) {
        unsigned bits = 0;
        int have = 0;
        const auto put = [&](unsigned v) {
            if (s.depth == 16) {
                row.push_back(static_cast<std::uint8_t>(v >> 8));
                row.push_back(static_cast<std::uint8_t>(v));
                return;
            }
            bits = bits << s.depth | v;
            have += s.depth;
            if (have == 8) {
                row.push_back(static_cast<std::uint8_t>(bits));
                bits = 0;
                have = 0;
            }
        };
        for (int x = 0; x < s.width; ++x) {
            unsigned v[4];
            for (unsigned& sample : v)
                sample = next() & top;
            if (made.truth.empty())
                std::memcpy(first, v, sizeof v);
            else if (next() % 5 == 0)
                v[0] = v[1] = v[2]; // gray, which libpng does not weigh
            Pixel p;
            if (indexed) {
                v[0] %= static_cast<unsigned>(colors(s));
                put(v[0]);
                const png_color& c = palette[v[0]];
                p = {c.red, c.green, c.blue, s.trns && v[0] + 1 < static_cast<unsigned>(colors(s)) ? alphas[v[0]] : 255u};
            } else {
                for (std::size_t n = 0; n < (color ? 3u : 1u); ++n)
                    put(v[n]);
                if (alpha)
                    put(v[3]);
                const auto wide = [&](unsigned sample) { return sample * (full / top); };
                p = {wide(v[0]), wide(v[color ? 1 : 0]), wide(v[color ? 2 : 0]), alpha ? wide(v[3]) : full};
                if (s.trns && v[0] == first[0] && (!color || (v[1] == first[1] && v[2] == first[2])))
                    p[3] = 0;
            }
            made.truth.push_back(p);
        }
        while (have != 0)
            put(0);
    }
    png_color_16 key{};
    key.red = key.gray = static_cast<png_uint_16>(first[0]);
    key.green = static_cast<png_uint_16>(first[1]);
    key.blue = static_cast<png_uint_16>(first[2]);
    std::vector<std::uint8_t*> pointers;
    for (Bytes& row : rows)
        pointers.push_back(row.data());
    png_structp p = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, jump, ignore);
    png_infop i = png_create_info_struct(p);
    writeRows(p, i, made.file, s, palette.data(), alphas.data(), &key, pointers.data());
    png_destroy_write_struct(&p, &i);
    return made;
}

std::vector<Spec> everyKind()
{
    std::vector<Spec> all;
    for (const bool interlaced : {false, true})
        for (const auto& [type, depths] : std::initializer_list<std::pair<int, std::vector<int>>>{
                 {PNG_COLOR_TYPE_GRAY, {1, 2, 4, 8, 16}}, {PNG_COLOR_TYPE_RGB, {8, 16}}, {PNG_COLOR_TYPE_PALETTE, {1, 2, 4, 8}}, {PNG_COLOR_TYPE_GRAY_ALPHA, {8, 16}}, {PNG_COLOR_TYPE_RGB_ALPHA, {8, 16}}})
            for (const int depth : depths)
                for (const bool trns : {false, true})
                    if (!trns || !(type & PNG_COLOR_MASK_ALPHA)) {
                        Spec s;
                        s.type = type;
                        s.depth = depth;
                        s.interlaced = interlaced;
                        s.trns = trns;
                        all.push_back(s);
                    }
    return all;
}

// What decode() must give, from the PNG standard and libpng's manual, without libpng.
template <class T>
std::vector<T> expected(const Made& made, int depth, PixelFormat format)
{
    std::vector<T> out;
    const auto put = [&](unsigned v) {
        if constexpr (sizeof(T) == 1)
            out.push_back(static_cast<T>(depth == 16 ? (v * 255 + 32895) >> 16 : v)); // rounded
        else
            out.push_back(static_cast<T>(depth == 16 ? v : v * 257));
    };
    for (const Pixel& p : made.truth) {
        if (format == PixelFormat::RGB || format == PixelFormat::RGBA)
            put(p[0]), put(p[1]), put(p[2]);
        else
            put(p[0] == p[1] && p[0] == p[2] ? p[0] : (6968 * p[0] + 23434 * p[1] + 2366 * p[2] + (depth == 16 ? 16384 : 0)) >> 15);
        if (format == PixelFormat::GrayAlpha || format == PixelFormat::RGBA)
            put(p[3]);
    }
    return out;
}

// --- info() and decode() against raw libpng --------------------------------------------------------------------------

// No destructor: raw libpng jumps over it.
struct CRead {
    const std::uint8_t* at;
    std::size_t left;
    std::size_t maxBytes;
    bool ok, ranOut, big;
    char error[256];
    png_uint_32 width, height;
    int type, depth, interlaced, texts;
    bool trns;
    std::size_t rowBytes;
    std::uint8_t* pixels;
    std::uint8_t** rows;
};
[[noreturn]] void PNGCBAPI keepText(png_structp p, png_const_charp text)
{
    std::snprintf(static_cast<CRead*>(png_get_error_ptr(p))->error, 256, "%s", text);
    png_longjmp(p, 1);
}
void PNGCBAPI readMemory(png_structp p, png_bytep to, std::size_t n)
{
    CRead& c = *static_cast<CRead*>(png_get_io_ptr(p));
    if (n > c.left) {
        c.ranOut = true;
        png_error(p, "read beyond end of data");
    }
    std::memcpy(to, c.at, n);
    c.at += n;
    c.left -= n;
}
// The recipe of libpng-manual.txt.
void cReadAll(png_structp p, png_infop i, CRead& c, bool pixels, bool color, bool alpha, bool deep)
{
    if (setjmp(png_jmpbuf(p)))
        return;
    png_set_read_fn(p, &c, readMemory);
    png_read_info(p, i);
    png_get_IHDR(p, i, &c.width, &c.height, &c.depth, &c.type, &c.interlaced, nullptr, nullptr);
    c.trns = png_get_valid(p, i, PNG_INFO_tRNS) != 0;
    c.ok = !pixels;
    if (!pixels)
        return;
    if (c.type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(p);
    if (c.type == PNG_COLOR_TYPE_GRAY && c.depth < 8)
        png_set_expand_gray_1_2_4_to_8(p);
    if (c.trns)
        png_set_tRNS_to_alpha(p);
    if (deep && c.depth < 16)
        png_set_expand_16(p);
    if (!deep && c.depth == 16)
        png_set_scale_16(p);
    if (color && !(c.type & PNG_COLOR_MASK_COLOR))
        png_set_gray_to_rgb(p);
    if (!color && (c.type & PNG_COLOR_MASK_COLOR))
        png_set_rgb_to_gray(p, PNG_ERROR_ACTION_NONE, PNG_RGB_TO_GRAY_DEFAULT, PNG_RGB_TO_GRAY_DEFAULT);
    const bool has = c.trns || (c.type & PNG_COLOR_MASK_ALPHA);
    if (alpha && !has)
        png_set_add_alpha(p, 0xFFFF, PNG_FILLER_AFTER);
    if (!alpha && has)
        png_set_strip_alpha(p);
    png_set_interlace_handling(p);
    png_read_update_info(p, i);
    c.rowBytes = png_get_rowbytes(p, i);
    if (std::uint64_t{c.rowBytes} * c.height > c.maxBytes) {
        c.big = true;
        return;
    }
    c.pixels = static_cast<std::uint8_t*>(std::calloc(c.height, c.rowBytes));
    c.rows = static_cast<std::uint8_t**>(std::calloc(c.height, sizeof *c.rows));
    for (png_uint_32 y = 0; y < c.height; ++y)
        c.rows[y] = c.pixels + c.rowBytes * y;
    png_read_image(p, c.rows);
    png_read_end(p, i);
    c.texts = png_get_text(p, i, nullptr, nullptr);
    c.ok = true;
}
CRead cRead(const Bytes& file, bool pixels, PixelFormat format, bool deep, std::size_t maxBytes)
{
    CRead c{};
    c.at = file.data();
    c.left = file.size();
    c.maxBytes = maxBytes;
    png_structp p = png_create_read_struct(PNG_LIBPNG_VER_STRING, &c, keepText, ignore);
    png_infop i = png_create_info_struct(p);
    cReadAll(p, i, c, pixels, format == PixelFormat::RGB || format == PixelFormat::RGBA, format == PixelFormat::GrayAlpha || format == PixelFormat::RGBA, deep);
    png_destroy_read_struct(&p, &i, nullptr);
    std::free(c.rows);
    return c;
}

void sameError(const CRead& c, const png::Error& e)
{
    ++errors;
    if (c.big)
        assert(is(e, errc::too_large)); // fix 2
    else if (c.ranOut)
        assert(is(e, errc::truncated)); // fix 1
    else if (std::string_view(c.error) == "Not a PNG file")
        assert(is(e, errc::not_png)); // fix 1
    else
        assert(e.code == errc::corrupt && e.message == c.error && !e.message.empty());
}

bool sameInfo(const Bytes& file)
{
    ++compared;
    const CRead c = cRead(file, false, PixelFormat::RGBA, false, 0);
    const auto ours = png::info(file);
    assert(ours.has_value() == c.ok);
    if (!ours) {
        sameError(c, ours.error());
        return false;
    }
    assert(ours->width == static_cast<int>(c.width) && ours->height == static_cast<int>(c.height) && ours->bitDepth == c.depth);
    assert(static_cast<int>(ours->colorType) == c.type && ours->interlaced == (c.interlaced != 0));
    assert(ours->hasAlpha == (c.trns || (c.type & PNG_COLOR_MASK_ALPHA)));
    return true;
}

// Returns the pixels, empty on an error.
template <class T>
std::vector<T> sameDecode(const Bytes& file, PixelFormat format, std::size_t maxBytes = kMax)
{
    ++compared;
    const CRead c = cRead(file, true, format, sizeof(T) == 2, maxBytes);
    auto ours = png::decode<T>(file, maxBytes, format);
    assert(ours.has_value() == c.ok);
    if (!ours) {
        sameError(c, ours.error());
        std::free(c.pixels);
        return {};
    }
    assert(ours->width == static_cast<int>(c.width) && ours->height == static_cast<int>(c.height) && ours->format == format);
    assert(ours->stride * sizeof(T) == c.rowBytes && ours->stride == c.width * png::channels(format));
    assert(ours->pixels.size() == ours->stride * c.height && static_cast<int>(ours->text.size()) == c.texts);
    for (std::size_t n = 0; n < ours->pixels.size(); ++n)
        assert(ours->pixels[n] == (sizeof(T) == 1 ? c.pixels[n] : c.pixels[2 * n] << 8 | c.pixels[2 * n + 1])); // PNG is big-endian
    std::free(c.pixels);
    return std::move(ours->pixels);
}

void decoding()
{
    for (const Spec& kind : everyKind())
        for (const auto& [width, height] : {std::pair(1, 1), std::pair(2, 9), std::pair(9, 3), std::pair(33, 17)})
            for (const png_fixed_point gamma : {0, 45455, 100000}) {
                Spec s = kind;
                s.width = width;
                s.height = height;
                s.gamma = gamma;
                const Made made = make(s);
                assert(sameInfo(made.file));
                const auto info = png::info(made.file);
                assert(info->width == width && info->height == height && static_cast<int>(info->colorType) == s.type && info->bitDepth == s.depth);
                assert(info->interlaced == s.interlaced && info->hasAlpha == (s.trns || (s.type & PNG_COLOR_MASK_ALPHA)));
                for (const PixelFormat format : kFormats) {
                    const auto bytes = sameDecode<std::uint8_t>(made.file, format);
                    const auto words = sameDecode<std::uint16_t>(made.file, format);
                    // A gAMA chunk changes nothing, except the weights of color to gray, which only raw libpng tells.
                    const bool weighed = gamma != 0 && (format == PixelFormat::Gray || format == PixelFormat::GrayAlpha) && (s.type & PNG_COLOR_MASK_COLOR);
                    assert(weighed || (bytes == expected<std::uint8_t>(made, s.depth, format) && words == expected<std::uint16_t>(made, s.depth, format)));

                    // fix 2: the limit, exactly and one below
                    assert(png::decode(made.file, bytes.size(), format) && png::decode<std::uint16_t>(made.file, words.size() * 2, format));
                    assert(is(png::decode(made.file, bytes.size() - 1, format).error(), errc::too_large));
                    assert(is(png::decode<std::uint16_t>(made.file, words.size() * 2 - 1, format).error(), errc::too_large));
                }

                // The simplified API agrees where it does not convert: 8 bits, and no gamma or that of sRGB.
                if (s.depth <= 8 && gamma != 100000) {
                    png_image image{};
                    image.version = PNG_IMAGE_VERSION;
                    assert(png_image_begin_read_from_memory(&image, made.file.data(), made.file.size()));
                    image.format = PNG_FORMAT_RGBA;
                    Bytes simple(PNG_IMAGE_SIZE(image));
                    assert(png_image_finish_read(&image, nullptr, simple.data(), 0, nullptr));
                    assert(simple == png::decode(made.file, kMax)->pixels);
                }
            }
    // Not from the file, but by default.
    assert(png::decode(make({}).file, kMax)->format == PixelFormat::RGBA && !png::decode({}, kMax));
}

void damage()
{
    int stillOk = 0;
    for (const Spec& kind : everyKind()) {
        Spec s = kind;
        s.width = 5;
        s.height = 6;
        s.gamma = 45455;
        Bytes file = make(s).file;
        file = insertBefore(file, "IDAT", chunk("tEXt", {'K', 0, 'v'}));
        file = insertBefore(file, "IEND", chunk("tEXt", {'L', 0, 'w'}));
        const PixelFormat format = kFormats[s.depth == 16 ? 2 + s.interlaced : s.depth % 3 + s.interlaced]; // 16 bits to gray: libpng takes 4 ms for its gamma tables
        const std::size_t infoEnd = find(file, "IDAT").at + 8; // info() reads no further
        const auto same = [&](const Bytes& bad, std::size_t changed = 0) {
            if (changed < infoEnd)
                sameInfo(bad);
            return s.trns ? !sameDecode<std::uint16_t>(bad, format).empty() : !sameDecode<std::uint8_t>(bad, format).empty();
        };
        assert(same(file) && same(cat({file, Bytes(20, 0xAA)})) && same(cat({file, file}))); // what follows the IEND is ignored
        for (std::size_t n = 0; n < file.size(); ++n) {
            assert(!same(cut(file, n)));
            for (const int mask : {0x01, 0x80, 0xFF}) {
                Bytes bad = file;
                bad[n] = static_cast<std::uint8_t>(bad[n] ^ mask);
                const bool wrongCrc = same(bad, n);
                stillOk += wrongCrc;
                // Damaged pixels never pass: every IDAT has a checksum.
                const Place idat = find(file, "IDAT");
                assert(!wrongCrc || n < idat.at || n >= idat.at + idat.size);
                fixCrc(bad, n);
                same(bad, n);
            }
        }
    }
    assert(stillOk > 100); // in the chunks that libpng may leave out

    // Not PNG at all, and too short to tell
    for (const Bytes& foreign : {Bytes(8), Bytes(100, 0xFF), Bytes{'G', 'I', 'F', '8', '9', 'a', 0, 0, 0, 0}})
        sameInfo(foreign), sameDecode<std::uint8_t>(foreign, PixelFormat::RGB);
    assert(is(png::info("GIF8").error(), errc::not_png) && is(png::decode(std::string("nope"), 1).error(), errc::not_png));
    assert(is(png::info({}).error(), errc::truncated) && is(png::decode({}, 1).error(), errc::truncated) && is(png::info("\x89PNG").error(), errc::truncated));
    Bytes text = make({}).file;
    text.erase(text.begin() + 4); // a transfer in text mode ate the CR; libpng's own words for it
    assert(!sameInfo(text) && png::info(text).error().message == "PNG file corrupted by ASCII conversion");
}

// --- Forged headers and the use of memory ----------------------------------------------------------------------------

template <class F>
bool throwsBadAlloc(F f)
{
    try {
        f();
    } catch (const std::bad_alloc&) {
        return true;
    }
    return false;
}

// A compressed text chunk made by libpng, with the key "k".
Bytes compressedText(int compression, std::string text)
{
    char key[] = "k", none[] = "";
    png_text t{};
    t.compression = compression;
    t.key = key;
    t.text = text.data();
    t.lang = t.lang_key = none;
    Bytes file;
    png_structp p = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop i = png_create_info_struct(p);
    png_set_write_fn(p, &file, append, noFlush);
    png_set_IHDR(p, i, 1, 1, 8, 0, 0, 0, 0);
    png_set_text(p, i, &t, 1);
    png_write_info(p, i);
    png_destroy_write_struct(&p, &i);
    const Place z = find(file, compression == PNG_TEXT_COMPRESSION_zTXt ? "zTXt" : "iTXt");
    return Bytes(file.begin() + static_cast<std::ptrdiff_t>(z.at), file.begin() + static_cast<std::ptrdiff_t>(z.at + z.size));
}

void limits()
{
    const Bytes idat = make({}).file; // any
    const auto with = [&](std::size_t w, std::size_t h) {
        const Place p = find(idat, "IDAT");
        return cat({kSignature, ihdr(w, h, 16, PNG_COLOR_TYPE_RGB_ALPHA), Bytes(idat.begin() + static_cast<std::ptrdiff_t>(p.at), idat.end())});
    };
    largest = 0;
    // Sizes that libpng refuses: 0, over 1000000, over 2^31 - 1.
    for (const std::size_t bad : {std::size_t{0}, std::size_t{1000001}, std::size_t{0x7FFFFFFF}, std::size_t{0x80000000}, std::size_t{0xFFFFFFFF}})
        for (const Bytes& file : {with(bad, 1), with(1, bad), with(bad, bad)}) {
            assert(!sameInfo(file) && sameDecode<std::uint16_t>(file, PixelFormat::RGBA).empty());
            assert(png::decode(file, SIZE_MAX).error().code == errc::corrupt);
        }
    // Sizes that it takes, over the limit. 65536 x 65536 x 4 and x 8 are 0 in 32 bits.
    for (const auto& [w, h] : {std::pair(1000000, 1000000), std::pair(65536, 65536), std::pair(1000000, 1), std::pair(1, 1000000)}) {
        const Bytes file = with(static_cast<std::size_t>(w), static_cast<std::size_t>(h));
        const auto info = png::info(file);
        assert(info && info->width == w && info->height == h);
        for (const std::size_t limit : {std::size_t{0}, std::size_t{1}, std::size_t{999999}}) {
            assert(is(png::decode(file, limit).error(), errc::too_large) && is(png::decode<std::uint16_t>(file, limit).error(), errc::too_large));
            assert(is(png::decode(file, limit, PixelFormat::Gray).error(), errc::too_large));
        }
    }
    assert(largest < 20000);
    // No limit from the caller: std::bad_alloc, or too_large where a std::vector cannot be so big.
    const Bytes huge = with(1000000, 1000000);
    const long before = alive;
    failOver = std::size_t{1} << 28;
    if constexpr (sizeof(std::size_t) == 4)
        assert(is(png::decode(huge, SIZE_MAX).error(), errc::too_large) && is(png::decode<std::uint16_t>(with(65536, 8192), SIZE_MAX, PixelFormat::GrayAlpha).error(), errc::too_large));
    else
        assert(throwsBadAlloc([&] { (void)png::decode(huge, SIZE_MAX); }));
    failOver = SIZE_MAX;
    assert(alive == before);

    // The widest rows that libpng allows fit into the wrapper's limit for its memory, interlaced ones too.
    for (const bool interlaced : {false, true}) {
        const Made wide = make({PNG_COLOR_TYPE_RGB_ALPHA, 16, interlaced, false, 1000000, 1});
        assert(png::decode<std::uint16_t>(wide.file, 8000000)->pixels == expected<std::uint16_t>(wide, 16, PixelFormat::RGBA));
    }

    // fix 3: small compressed chunks that grow to 7 MB each. A few are fine, many are not.
    const std::string big(7000000, 'x');
    const Bytes bomb = compressedText(PNG_TEXT_COMPRESSION_zTXt, big);
    assert(bomb.size() < 50000);
    const Bytes file = make({}).file;
    const auto two = png::decode(insertBefore(file, "IDAT", cat({bomb, bomb})), kMax);
    assert(two && two->text.size() == 2 && two->text[1].text == big);
    Bytes many;
    for (int n = 0; n < 100; ++n)
        many.insert(many.end(), bomb.begin(), bomb.end());
    const Bytes inFront = insertBefore(file, "IDAT", many), behind = insertBefore(file, "IEND", many);
    total = 0;
    assert(is(png::info(inFront).error(), errc::too_large) && png::info(behind));
    assert(is(png::decode(inFront, kMax).error(), errc::too_large) && is(png::decode(behind, kMax).error(), errc::too_large));
    assert(total < 3 * (std::size_t{70} << 20));
}

// Every allocation of a call fails once. The result is always "no memory", never a picture without its tRNS, and
// nothing leaks. No exception goes through libpng: what only libpng allocates for never throws, and none is still
// being handled afterwards, as it would be after a jump out of a catch.
template <class F>
void everyAllocationFails(int atLeast, bool mayThrow, F call)
{
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    (void)atLeast, (void)mayThrow, (void)call; // the containers of a Debug build allocate in noexcept constructors
#else
    const long before = alive;
    for (int n = 1;; ++n) {
        failAt = n;
        bool ok = false;
        const bool thrown = throwsBadAlloc([&] {
            const auto r = call();
            ok = r.has_value();
            assert(ok || is(r.error(), std::make_error_code(std::errc::not_enough_memory)));
        });
        const bool reached = failAt == 0;
        failAt = 0;
        assert(alive == before && reached == (thrown || !ok));
        assert((mayThrow || !thrown) && !std::current_exception());
        if (!reached) {
            assert(n > atLeast);
            return;
        }
    }
#endif
}

void noMemory()
{
    Spec s;
    s.type = PNG_COLOR_TYPE_PALETTE;
    s.trns = s.interlaced = true;
    s.gamma = 45455;
    Bytes file = make(s).file;
    file = insertBefore(file, "IDAT", chunk("tEXt", cat({{'K', 0}, Bytes(100, 'v')})));
    file = insertBefore(file, "IEND", chunk("iTXt", cat({{'L', 0, 0, 0, 0, 0}, Bytes(100, 'v')})));
    everyAllocationFails(10, true, [&] { return png::decode(file, kMax); });
    everyAllocationFails(10, true, [&] { return png::decode(file, kMax, PixelFormat::GrayAlpha); });
    everyAllocationFails(4, false, [&] { return png::info(file); });
    const Bytes pixels(40000, 7);
    const std::vector<png::Text> text{{"Key", std::string(100, 'v')}, {"Key", "\xC5\xBB" + std::string(100, 'v')}};
    everyAllocationFails(10, true, [&] { return png::encode({pixels, 100, 100, 400, PixelFormat::RGBA, text}, 1); });
    everyAllocationFails(10, false, [&] { return png::encode({pixels, 100, 100, 400, PixelFormat::RGBA}, 1); });
}

// --- encode() against raw libpng -------------------------------------------------------------------------------------

struct CWrite {
    Bytes out;
    char error[256] = {};
    int warnings = 0;
};
[[noreturn]] void PNGCBAPI writeError(png_structp p, png_const_charp text)
{
    std::snprintf(static_cast<CWrite*>(png_get_error_ptr(p))->error, 256, "%s", text);
    png_longjmp(p, 1);
}
void PNGCBAPI countWarning(png_structp p, png_const_charp) { ++static_cast<CWrite*>(png_get_error_ptr(p))->warnings; }

// rows: big-endian when depth is 16. False on an error.
bool cWriteAll(png_structp p, png_infop i, CWrite& c, int width, int height, int depth, int type, int level, png_textp text, std::uint8_t** rows)
{
    if (setjmp(png_jmpbuf(p)))
        return false;
    png_set_write_fn(p, &c.out, append, noFlush);
    png_set_compression_level(p, level);
    png_set_IHDR(p, i, static_cast<png_uint_32>(width), static_cast<png_uint_32>(height), depth, type, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
    if (text)
        png_set_text(p, i, text, 1);
    png_set_rows(p, i, rows);
    png_write_png(p, i, PNG_TRANSFORM_IDENTITY, nullptr);
    return true;
}
bool cWrite(CWrite& c, int width, int height, int depth, PixelFormat format, int level, png_textp text, std::uint8_t** rows)
{
    constexpr int types[] = {PNG_COLOR_TYPE_GRAY, PNG_COLOR_TYPE_GRAY_ALPHA, PNG_COLOR_TYPE_RGB, PNG_COLOR_TYPE_RGB_ALPHA};
    png_structp p = png_create_write_struct(PNG_LIBPNG_VER_STRING, &c, writeError, countWarning);
    png_infop i = png_create_info_struct(p);
    const bool ok = cWriteAll(p, i, c, width, height, depth, types[static_cast<int>(format)], level, text, rows);
    png_destroy_write_struct(&p, &i);
    return ok;
}

template <class T>
void encodingAs()
{
    std::set<std::size_t> sizes;
    for (const int width : {1, 2, 7, 40})
        for (const int height : {1, 2, 30})
            for (const PixelFormat format : kFormats)
                for (const std::size_t padding : {0, 3})
                    for (int level = 0; level <= 9; ++level) {
                        const std::size_t row = static_cast<std::size_t>(width) * png::channels(format), stride = row + padding;
                        std::vector<T> pixels(stride * static_cast<std::size_t>(height - 1) + row); // exactly what the view needs
                        std::vector<T> tight;
                        std::vector<Bytes> bigEndian;
                        for (std::size_t n = 0; n < pixels.size(); ++n) {
                            pixels[n] = static_cast<T>(n % 7 == 0 ? next() : n * 100);
                            if (n % stride == 0)
                                bigEndian.emplace_back();
                            if (n % stride < row) {
                                tight.push_back(pixels[n]);
                                if constexpr (sizeof(T) == 2)
                                    bigEndian.back().push_back(static_cast<std::uint8_t>(pixels[n] >> 8));
                                bigEndian.back().push_back(static_cast<std::uint8_t>(pixels[n]));
                            }
                        }
                        std::vector<std::uint8_t*> rows;
                        for (Bytes& r : bigEndian)
                            rows.push_back(r.data());
                        CWrite raw;
                        assert(cWrite(raw, width, height, 8 * static_cast<int>(sizeof(T)), format, level, nullptr, rows.data()));
                        ++compared;
                        const png::BasicImageView<T> view{pixels, width, height, stride, format};
                        const auto ours = png::encode(view, level);
                        assert(ours && *ours == raw.out);
                        if (width == 40 && height == 30 && format == PixelFormat::RGB)
                            sizes.insert(ours->size());
                        // Lossless, and an Image goes straight back into encode().
                        const auto back = png::decode<T>(*ours, kMax, format);
                        assert(back && back->pixels == tight && *png::encode(*back, level) == *ours);
                        assert(level != 6 || *png::encode(view) == *ours);

                        // fix 6: one sample too few, a stride that is too short, or huge
                        const auto refused = [&](std::size_t samples, std::size_t badStride) {
                            const png::span<const T> all(pixels);
                            ++errors;
                            return isInvalid(png::encode(png::BasicImageView<T>{all.first(samples), width, height, badStride, format}, level).error());
                        };
                        assert(refused(pixels.size() - 1, stride) && refused(0, stride) && refused(pixels.size(), row - 1) && refused(pixels.size(), 0));
                        if (height > 1)
                            assert(refused(pixels.size(), stride + 1) && refused(pixels.size(), SIZE_MAX) && refused(pixels.size(), SIZE_MAX / 2 + 1) && refused(pixels.size(), SIZE_MAX / static_cast<std::size_t>(height - 1) + 1));
                    }
    assert(sizes.size() > 3); // the level reaches zlib
}

void encoding()
{
    encodingAs<std::uint8_t>();
    encodingAs<std::uint16_t>();

    // Sizes and levels that C refuses too; with several errors at once the level comes first, then the size.
    std::uint8_t row[4] = {};
    std::uint8_t* rows[1] = {row};
    const Bytes pixels(4);
    const auto message = [&](int w, int h, int level) {
        const auto r = png::encode({pixels, w, h, 4, PixelFormat::RGBA}, level);
        assert(!r && isInvalid(r.error()));
        ++errors;
        return r.error().message;
    };
    for (const int bad : {0, -1, INT_MIN, PNG_USER_WIDTH_MAX + 1, INT_MAX})
        for (const auto& [w, h] : {std::pair(bad, 1), std::pair(1, bad), std::pair(bad, bad)}) {
            CWrite raw;
            assert(!cWrite(raw, w, h, 8, PixelFormat::RGBA, 6, nullptr, rows) && message(w, h, 6).find("width or height") != std::string::npos);
        }
    for (const int bad : {-2, 10, INT_MIN, INT_MAX, -1}) {
        CWrite raw;
        assert(cWrite(raw, 1, 1, 8, PixelFormat::RGBA, bad, nullptr, rows) == (bad == -1)); // fix 7
        assert(message(1, 1, bad).find("level") != std::string::npos && message(0, 0, bad) == message(1, 1, bad));
    }
    const Bytes widest(PNG_USER_WIDTH_MAX, 5);
    assert(png::decode(*png::encode({widest, PNG_USER_WIDTH_MAX, 1, PNG_USER_WIDTH_MAX, PixelFormat::Gray}), widest.size(), PixelFormat::Gray)->pixels == widest);
    assert(png::decode(*png::encode({widest, 1, PNG_USER_HEIGHT_MAX, 1, PixelFormat::Gray}), widest.size(), PixelFormat::Gray)->pixels == widest);
}

// --- Text ------------------------------------------------------------------------------------------------------------

void texts()
{
    const Bytes pixel{1, 2, 3};
    const auto encode = [&](const png::Text& t) { return png::encode({pixel, 1, 1, 3, PixelFormat::RGB, {&t, 1}}); };

    // Written and read back, by both; ASCII as tEXt, the rest as iTXt.
    const std::vector<png::Text> written{{"Title", "plain"}, {"Author", "Za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87 g\xC4\x99\xC5\x9Bl\xC4\x85"}, {"Comment", ""}, {"Title", "two\nlines, \x7F"}, {std::string(79, 'k'), "x"}};
    const Bytes file = *png::encode({pixel, 1, 1, 3, PixelFormat::RGB, written});
    const png::Image image = *png::decode(file, 100);
    assert(image.text.size() == written.size());
    for (std::size_t n = 0; n < written.size(); ++n)
        assert(image.text[n].key == written[n].key && image.text[n].text == written[n].text);
    assert(*png::encode(png::decode(file, 100, PixelFormat::RGB).value()) == file); // the text stays with the picture
    assert(find(file, "iTXt").at > find(file, "tEXt").at && find(file, "IDAT").at > find(file, "iTXt").at);

    // The other kinds, before and after the pixels: Latin-1 becomes UTF-8, iTXt stays, the language is dropped.
    Bytes other = make({}).file;
    other = insertBefore(other, "IDAT", chunk("tEXt", {'K', 0xE9, 0, 0xA9, 'a', 0xFF, 0x80}));
    other = insertBefore(other, "IEND", chunk("iTXt", {'I', 0, 0, 0, 'p', 'l', 0, 'J', 0, 0xC5, 0xBC}));
    const Bytes stored{0x78, 0x01, 0x01, 0x02, 0x00, 0xFD, 0xFF, 0xF3, 'z', 0x02, 0x62, 0x01, 0x6E}; // zlib, not compressed: F3 'z'
    other = insertBefore(other, "IEND", chunk("zTXt", cat({{'Z', 0, 0}, stored})));
    sameDecode<std::uint8_t>(other, PixelFormat::RGB);
    const auto read = png::decode(other, kMax)->text;
    assert(read.size() == 3 && read[0].key == "K\xC3\xA9" && read[0].text == "\xC2\xA9" "a\xC3\xBF\xC2\x80");
    assert(read[1].key == "I" && read[1].text == "\xC5\xBC" && read[2].key == "Z" && read[2].text == "\xC3\xB3z");
    assert(png::encode(*png::decode(other, kMax)).error().code == std::errc::invalid_argument); // that first key

    // Compressed ones are read too, and UTF-8 is not converted a second time.
    const std::string polish = "\xC5\xBB\xC3\xB3\xC5\x82w";
    const Bytes one = make({}).file;
    const auto itxt = png::decode(insertBefore(one, "IEND", compressedText(PNG_ITXT_COMPRESSION_zTXt, polish)), kMax)->text;
    assert(itxt.size() == 1 && itxt[0].key == "k" && itxt[0].text == polish);

    // fix 3: libpng's own limits, 8 MB in a chunk and 998 chunks, leave the rest out and say OK. Here it all comes back,
    // or it is an error.
    const auto again = [&](const std::vector<png::Text>& text) { return png::decode(*png::encode({pixel, 1, 1, 3, PixelFormat::RGB, text}, 1), 100); };
    const std::string nine(9000000, 'a');
    const auto large = again({{"K", nine}, {"L", polish + nine}, {"M", "last"}})->text;
    assert(large.size() == 3 && large[0].text == nine && large[1].text == polish + nine && large[2].text == "last");
    const auto packed = png::decode(insertBefore(one, "IDAT", compressedText(PNG_TEXT_COMPRESSION_zTXt, nine)), kMax)->text;
    assert(packed.size() == 1 && packed[0].text == nine);
    assert(again(std::vector<png::Text>(1200, {"K", "v"}))->text.size() == 1200);
    const auto tooMuch = again({{"K", std::string(40000000, 'a')}}), tooMany = again(std::vector<png::Text>(20000, {"K", "v"}));
    assert(is(tooMuch.error(), errc::too_large) && is(tooMany.error(), errc::too_large));

    // fix 5: keys. Taken as they are, or refused; C changes them with a warning, or takes letters over 160.
    std::uint8_t row[3] = {};
    std::uint8_t* rows[1] = {row};
    std::vector<std::string> keys{"", " ", "a", "a b", " a", "a ", "a  b", "a\nb", "a\tb", "\x7F", "~", "a\x80", "\xC4\x85", "\xC3\xA9", std::string(79, 'k'), std::string(80, 'k'), std::string(200, 'k')};
    int refused = 0;
    for (const std::string& key : keys) {
        CWrite raw;
        std::string copy = key, value = "v";
        png_text t{};
        t.compression = PNG_TEXT_COMPRESSION_NONE;
        t.key = copy.data();
        t.text = value.data();
        const bool cTakes = cWrite(raw, 1, 1, 8, PixelFormat::RGB, 6, &t, rows) && raw.warnings == 0;
        const auto ours = encode({key, "v"});
        assert(ours.has_value() == (cTakes && key != "\xC3\xA9"));
        if (ours)
            assert(png::decode(*ours, 100)->text[0].key == key);
        else
            assert(isInvalid(ours.error()) && ++refused);
    }
    assert(refused == 13);
    using namespace std::string_literals;
    assert(isInvalid(encode({"a\0b"s, "v"}).error()) && isInvalid(encode({"a", "v\0w"s}).error()) && isInvalid(encode({"a", "\0"s}).error()));
}

// --- Files -----------------------------------------------------------------------------------------------------------

Bytes slurp(const std::filesystem::path& path)
{
    Bytes all;
    const png::detail::File f = png::detail::openFile(path, false);
    assert(f);
    for (int c; (c = std::fgetc(f.get())) != EOF;)
        all.push_back(static_cast<std::uint8_t>(c));
    return all;
}
void spill(const std::filesystem::path& path, const Bytes& bytes)
{
    const png::detail::File f = png::detail::openFile(path, true);
    assert(f && (bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f.get()) == bytes.size()));
}

void files()
{
    namespace fs = std::filesystem;
    // Polish, a letter of no Polish code page, and a number: tests that run at the same time have folders of their own.
    const fs::path dir = L"png_test za\u017C\u00F3\u0142\u0107 g\u0119\u015Bl\u0105 \u65E5 " + std::to_wstring(std::random_device{}());
    fs::create_directory(dir);
    const fs::path path = dir / L"ja\u017A\u0144.png";

    const Made made = make({PNG_COLOR_TYPE_RGB_ALPHA, 16, true, false, 200, 100});
    spill(path, cat({made.file, Bytes(5000, 1)}));
    const auto words = png::decodeFile<std::uint16_t>(path, kMax);
    assert(words && words->pixels == expected<std::uint16_t>(made, 16, PixelFormat::RGBA));
    assert(png::decodeFile(path, kMax, PixelFormat::Gray)->pixels == png::decode(made.file, kMax, PixelFormat::Gray)->pixels);
    assert(png::infoFile(path)->width == 200 && is(png::decodeFile(path, 79999).error(), errc::too_large) && png::decodeFile(path, 80000));

    assert(png::encodeFile(path, *words, 1) && slurp(path) == *png::encode(*words, 1)); // over a longer file
    const png::Image bytes = *png::decode(made.file, kMax);
    assert(png::encodeFile(path, bytes) && slurp(path) == *png::encode(bytes));

    // Wrong arguments do not touch the file.
    const Bytes before = slurp(path);
    assert(isInvalid(png::encodeFile(path, bytes, 10).error()) && isInvalid(png::encodeFile(path, png::ImageView{{}, 1, 1, 1, PixelFormat::Gray}).error()));
    assert(slurp(path) == before);

    // Damaged files give the same errors as the same bytes in memory.
    for (const std::size_t n : {std::size_t{0}, std::size_t{3}, std::size_t{8}, std::size_t{40}, before.size() / 2, before.size() - 1}) {
        spill(path, cut(before, n));
        assert(is(png::decodeFile(path, kMax).error(), errc::truncated) && (n >= 41 || is(png::infoFile(path).error(), errc::truncated)));
    }
    Bytes bad = before;
    bad[find(bad, "IDAT").at + 20] ^= 1;
    spill(path, bad);
    assert(png::decodeFile(path, kMax).error().message == png::decode(bad, kMax).error().message && png::decode(bad, kMax).error().code == errc::corrupt);
    spill(path, Bytes(100));
    assert(is(png::infoFile(path).error(), errc::not_png));

    // Errors of the system, also with a stale errno.
    const auto fails = [&](const fs::path& p, std::error_code code) {
        errno = ERANGE;
        assert(is(png::infoFile(p).error(), code));
        errno = ERANGE;
        assert(is(png::decodeFile(p, kMax).error(), code));
    };
    const std::error_code missing(ENOENT, std::generic_category());
    fails(dir / "missing.png", missing);
    assert(!png::infoFile("") && !png::encodeFile("", bytes)); // ENOENT or EINVAL, as the system likes
    assert(is(png::encodeFile(dir / "missing" / "a.png", bytes).error(), missing));
#ifdef _WIN32
    const std::error_code directory(EACCES, std::generic_category());
#else
    const std::error_code directory(EISDIR, std::generic_category());
#endif
    fails(dir, directory);
    assert(is(png::encodeFile(dir, bytes).error(), directory));
    // Errors while reading and writing. A small picture stays in the buffer of the FILE, so only fclose() can fail.
    const png::ImageView pixel{png::span<const std::uint8_t>(bytes.pixels).first(4), 1, 1, 4, PixelFormat::RGBA};
#ifdef _WIN32
    {
        spill(path, made.file);
        const png::detail::File other = png::detail::openFile(path, false); // locks what all others read and write
        assert(_locking(_fileno(other.get()), _LK_NBLCK, 1 << 30) == 0);
        const std::error_code locked(EACCES, std::generic_category());
        fails(path, locked);
        assert(is(png::encodeFile(path, bytes).error(), locked) && is(png::encodeFile(path, pixel).error(), locked));
    }
#elif defined(__linux__)
    const std::error_code full(ENOSPC, std::generic_category());
    assert(is(png::encodeFile("/dev/full", bytes).error(), full) && is(png::encodeFile("/dev/full", pixel).error(), full));
#endif
    // C would stop at the NUL, and open the wrong file.
    fs::path::string_type nul = path.native();
    nul.push_back(0);
    nul.push_back('x');
    fails(nul, std::error_code(EINVAL, std::generic_category()));
    assert(is(png::encodeFile(nul, bytes).error(), std::error_code(EINVAL, std::generic_category())));
    fs::remove_all(dir); // works on Windows only when every file is closed
    assert(!fs::exists(dir));
}

// --- Types and errors ------------------------------------------------------------------------------------------------

template <class T>
bool throwsSame(png::Result<T> r)
{
    const png::Error error = r.error();
    try {
        (void)png::orThrow(std::move(r));
    } catch (const std::system_error& e) {
        const std::string what = e.what();
        return e.code() == error.code && what.find(error.message) != what.npos && what.find(error.message) == what.rfind(error.message);
    }
    return false;
}

void errorCodes()
{
    std::set<std::string> own;
    for (const errc e : {errc::not_png, errc::truncated, errc::corrupt, errc::too_large}) {
        own.insert(make_error_code(e).message());
        assert(make_error_code(e)); // none is "no error"
    }
    assert(own.size() == 4 && !own.count(png::category().message(0)) && png::category().message(0) == png::category().message(5));
    assert(std::string_view(png::category().name()) == "libpng");
    assert(throwsSame(png::info({})) && throwsSame(png::info(cat({kSignature, ihdr(0, 1, 8, 0)}))) && throwsSame(png::encode(png::ImageView{{}, 0, 0, 0, PixelFormat::RGB})));
    assert(png::orThrow(png::info(make({}).file)).width == 9);

    // What can be read without a cast, and a buffer that cannot.
    static_assert(std::is_convertible_v<std::string, png::Input> && std::is_convertible_v<Bytes, png::Input> && std::is_convertible_v<std::array<std::uint8_t, 4>, png::Input>);
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(png::Input(noNul.text).size() == 3); // not read past its end
    assert(png::Input("a\0b").size() == 3 && png::Input("").empty()); // only the NUL at the end is not data
    static_assert(!std::is_constructible_v<png::Input, const char*> && !std::is_constructible_v<png::Input, char*>);
    static_assert(!std::is_convertible_v<char (&)[8], png::Input> && !std::is_convertible_v<std::vector<int>, png::Input>);
    const Bytes file = make({}).file;
    const std::string text(file.begin(), file.end());
    assert(png::info(text) && png::info(std::string_view(text)) && png::info({file.data(), file.size()}) && png::info({file.data(), file.data() + file.size()}));
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

    errorCodes();
    decoding();
    std::printf("info and decode same as C API: %d cases (%d errors)\n", compared, errors);
    damage();
    std::printf("and cut or damaged files: %d cases (%d errors)\n", compared, errors);
    limits();
    noMemory();
    encoding();
    texts();
    std::printf("and encode: %d cases (%d errors)\n", compared, errors);
    files();
    std::puts("all tests passed");
}
