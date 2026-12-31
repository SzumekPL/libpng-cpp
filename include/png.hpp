#pragma once
// C++17/C++23 RAII wrapper for libpng 1.6.59: info, decode and encode, in memory and in files, 8 and 16 bits.
//
// Built on libpng's full API, not on the simplified one (png_image_*). That one catches longjmp by itself, but it
// turns 16-bit samples into linear light with premultiplied alpha, converts 8-bit ones to sRGB, and gives no bit
// depth, no compression level and no text. So the jump is caught here, in one place: detail::guarded().

#include <png.h>

#include <algorithm>
#include <cerrno>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <share.h>
#endif

namespace png {

// Everything up to Bytes is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// libpng has no error codes, only texts: these are the wrapper's own. The text is in Error::message.
enum class errc {
    not_png = 1, // the data does not start like a PNG file
    truncated,   // the data ends too early
    corrupt,     // anything else that libpng refuses
    too_large,   // over the caller's maxBytes, or metadata over the wrapper's own limit
};

} // namespace png

template <>
struct std::is_error_code_enum<png::errc> : std::true_type {};

namespace png {

inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "libpng"; }
        std::string message(int c) const override
        {
            switch (static_cast<errc>(c)) {
            case errc::not_png: return "not a PNG file";
            case errc::truncated: return "the PNG data is cut short";
            case errc::corrupt: return "corrupt PNG data";
            case errc::too_large: return "the image needs more memory than allowed";
            }
            return "unknown error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == png::errc::truncated, e.code == std::errc::no_such_file_or_directory
    std::string message;  // libpng's own text for errc::corrupt ("IDAT: CRC error"), else what is wrong
};

// What the samples of a pixel are, in this order. Alpha is not premultiplied.
enum class PixelFormat { Gray, GrayAlpha, RGB, RGBA };

constexpr std::size_t channels(PixelFormat f) noexcept { return static_cast<std::size_t>(f) + 1; }

// How the file stores its pixels.
enum class ColorType {
    Gray = PNG_COLOR_TYPE_GRAY,
    RGB = PNG_COLOR_TYPE_RGB,
    Palette = PNG_COLOR_TYPE_PALETTE,
    GrayAlpha = PNG_COLOR_TYPE_GRAY_ALPHA,
    RGBA = PNG_COLOR_TYPE_RGB_ALPHA,
};

struct Info {
    int width;
    int height;
    ColorType colorType;
    int bitDepth;  // 1, 2, 4, 8 or 16 per sample; for Palette of the index, its colors always have 8
    bool hasAlpha; // an alpha channel, or transparency in a tRNS chunk
    bool interlaced;
};

// One text chunk, in UTF-8: Latin-1 from a file is converted, UTF-8 is not checked. decode() also returns keys that
// PNG forbids, and encode() refuses them.
struct Text {
    std::string key; // "Title", "Author", "Software", ...
    std::string text;
};

using Bytes = std::vector<std::uint8_t>;

} // namespace png

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace png { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace png { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What the functions read: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// Pixels owned by someone else, T is std::uint8_t or std::uint16_t (in the machine's own byte order).
// Row y starts at pixels[y * stride]; the last row needs no padding after it.
template <class T>
struct BasicImageView {
    span<const T> pixels;
    int width;
    int height;
    std::size_t stride; // samples (not bytes) from one row to the next, at least width * channels(format)
    PixelFormat format;
    span<const Text> text = {};
};
using ImageView = BasicImageView<std::uint8_t>;
using ImageView16 = BasicImageView<std::uint16_t>;

// A decoded picture that owns its pixels, with no padding between the rows.
template <class T>
struct BasicImage {
    std::vector<T> pixels;
    int width = 0;
    int height = 0;
    std::size_t stride = 0;
    PixelFormat format = PixelFormat::RGBA;
    std::vector<Text> text;

    operator BasicImageView<T>() const { return {pixels, width, height, stride, format, text}; }
};
using Image = BasicImage<std::uint8_t>;
using Image16 = BasicImage<std::uint16_t>;

namespace detail {

inline unexpected<Error> fail(std::error_code code) { return unexpected<Error>(Error{code, code.message()}); }
inline unexpected<Error> fail(std::error_code code, const char* why) { return unexpected<Error>(Error{code, why}); }
inline unexpected<Error> invalid(const char* why) { return fail(std::make_error_code(std::errc::invalid_argument), why); }

struct Close {
    void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using File = std::unique_ptr<std::FILE, Close>;

// Null with errno on an error. The path is not converted to a narrow string on Windows, so any letters work.
inline File openFile(const std::filesystem::path& path, bool write)
{
    if (path.native().find(std::filesystem::path::value_type()) != std::filesystem::path::string_type::npos) {
        errno = EINVAL; // C would stop at the NUL and open another file
        return {};
    }
#ifdef _WIN32
    return File(_wfsopen(path.c_str(), write ? L"wb" : L"rb", _SH_DENYNO));
#else
    return File(std::fopen(path.c_str(), write ? "wb" : "rb"));
#endif
}
inline std::error_code lastError() { return {errno ? errno : EIO, std::generic_category()}; }

// What libpng may allocate while reading, all together. Without this a file of 8 MB could make it keep 8 GB of
// compressed text. The widest rows it allows, 1000000 pixels, need 16 MB of it. A long text counts about twice:
// libpng reads it into a buffer, then copies it.
constexpr std::size_t metadataLimit = std::size_t{64} << 20;

// What one call shares with its callbacks.
struct Session {
    std::error_code otherwise;     // the code for an error that comes with nothing but libpng's text
    std::size_t memory = SIZE_MAX; // what libpng may still allocate
    Input in = {};                 // read from here, or from the file when there is one
    std::FILE* file = nullptr;
    Bytes* out = nullptr;
    std::error_code reason = {};   // set by a callback that knows better than libpng's text
    char message[256] = {};        // libpng makes texts of up to 214 characters

    unexpected<Error> error() const { return reason ? fail(reason) : fail(otherwise, message); }
};

[[noreturn]] inline void PNGCBAPI onError(png_structp png, png_const_charp message)
{
    Session& s = *static_cast<Session*>(png_get_error_ptr(png));
    std::snprintf(s.message, sizeof s.message, "%s", message); // no std::string: the jump would skip its destructor
    png_longjmp(png, 1);
}
inline void PNGCBAPI onWarning(png_structp, png_const_charp) {} // without this libpng prints on stderr

// operator new, so that a program that replaces it sees this memory too.
inline png_voidp PNGCBAPI onMalloc(png_structp png, png_alloc_size_t size)
{
    Session& s = *static_cast<Session*>(png_get_mem_ptr(png));
    void* const p = size > s.memory ? nullptr : ::operator new(size, std::nothrow);
    if (p)
        s.memory -= size; // never given back: many chunks one after another count too
    else if (!s.reason)
        s.reason = size > s.memory ? make_error_code(errc::too_large) : std::make_error_code(std::errc::not_enough_memory);
    return p;
}
inline void PNGCBAPI onFree(png_structp, png_voidp p) { ::operator delete(p); }

inline void PNGCBAPI onRead(png_structp png, png_bytep to, std::size_t size)
{
    Session& s = *static_cast<Session*>(png_get_io_ptr(png));
    if (s.reason) // no memory for a chunk: libpng would only leave the chunk out and go on
        png_error(png, "");
    if (s.file) {
        if (std::fread(to, 1, size, s.file) == size)
            return;
        s.reason = std::ferror(s.file) ? lastError() : make_error_code(errc::truncated);
    } else if (size <= s.in.size()) {
        std::memcpy(to, s.in.data(), size);
        s.in = Input(s.in.data() + size, s.in.size() - size);
        return;
    } else {
        s.reason = errc::truncated;
    }
    png_error(png, "");
}

inline void PNGCBAPI onWrite(png_structp png, png_bytep from, std::size_t size)
{
    Session& s = *static_cast<Session*>(png_get_io_ptr(png));
    try { // an exception must not go through C
        s.out->insert(s.out->end(), from, from + size);
        return;
    } catch (...) {
        s.reason = std::make_error_code(std::errc::not_enough_memory);
    }
    png_error(png, ""); // only here, when the exception is already destroyed
}
inline void PNGCBAPI onFlush(png_structp) {} // without this libpng would take the Session for a FILE*

// Owns the C handles, for writing when the session has an output. info is null when there was no memory.
struct Handle {
    bool write;
    png_structp png;
    png_infop info;

    explicit Handle(Session& s)
        : write(s.out != nullptr),
          png((write ? png_create_write_struct_2 : png_create_read_struct_2)(PNG_LIBPNG_VER_STRING, &s, onError,
                                                                             onWarning, &s, onMalloc, onFree)),
          info(png_create_info_struct(png))
    {
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle()
    {
        if (write)
            png_destroy_write_struct(&png, &info);
        else
            png_destroy_read_struct(&png, &info, nullptr);
    }
};

// The only place with setjmp. libpng reports every error with a longjmp back to here, and a jump over an object with
// a destructor is undefined behaviour. So f, and all that it calls, must not create one: f gets everything by
// reference from a caller that is above the jump, where RAII works as usual. False on an error: see Session.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4611) // "interaction between '_setjmp' and C++ object destruction": see above
#endif
template <class F>
bool guarded(const Handle& h, const F& f)
{
    static_assert(std::is_trivially_destructible_v<F>);
    if (!h.info)
        return false;
    if (setjmp(png_jmpbuf(h.png))) // alone in its if: C allows it in few other places
        return false;
    f();
    return true;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

inline Session reading(Input in, std::FILE* file)
{
    Session s{errc::corrupt};
    s.memory = metadataLimit;
    s.in = in;
    s.file = file;
    return s;
}

// Reads up to the first byte of the pixels.
inline bool readHeader(const Handle& h, Session& s)
{
    return guarded(h, [&] {
        png_set_read_fn(h.png, &s, onRead);
        png_byte start[4];
        onRead(h.png, start, sizeof start);
        if (png_sig_cmp(start, 0, sizeof start) != 0) {
            s.reason = errc::not_png;
            png_error(h.png, "");
        }
        png_set_sig_bytes(h.png, sizeof start);
        // No limits of its own, 998 texts and 8 MB in each: it leaves out what is over them and says OK. Over
        // metadataLimit is an error (but a 32-bit program still loses a text that unpacks to over 4 GB).
        png_set_chunk_cache_max(h.png, 0);
        png_set_chunk_malloc_max(h.png, 0);
        png_read_info(h.png, h.info);
    });
}

inline bool hasAlpha(const Handle& h)
{
    return (png_get_color_type(h.png, h.info) & PNG_COLOR_MASK_ALPHA) != 0 ||
           png_get_valid(h.png, h.info, PNG_INFO_tRNS) != 0;
}

inline Result<Info> info(Session s)
{
    const Handle h(s);
    if (!readHeader(h, s))
        return s.error();
    return Info{static_cast<int>(png_get_image_width(h.png, h.info)),
                static_cast<int>(png_get_image_height(h.png, h.info)),
                static_cast<ColorType>(png_get_color_type(h.png, h.info)),
                png_get_bit_depth(h.png, h.info),
                hasAlpha(h),
                png_get_interlace_type(h.png, h.info) != PNG_INTERLACE_NONE};
}

inline bool littleEndian() noexcept
{
    const std::uint16_t one = 1;
    unsigned char first;
    std::memcpy(&first, &one, 1);
    return first == 1;
}

inline std::string fromLatin1(const char* s)
{
    std::string utf8;
    for (; *s; ++s) {
        const auto c = static_cast<unsigned char>(*s);
        if (c < 0x80) {
            utf8 += *s;
        } else {
            utf8 += static_cast<char>(0xC0 | c >> 6);
            utf8 += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return utf8;
}

template <class T>
Result<BasicImage<T>> decode(Session s, std::size_t maxBytes, PixelFormat format)
{
    static_assert(std::is_same_v<T, std::uint8_t> || std::is_same_v<T, std::uint16_t>, "8 or 16 bits per sample");
    const Handle h(s);
    if (!readHeader(h, s))
        return s.error();

    BasicImage<T> image;
    const png_uint_32 width = png_get_image_width(h.png, h.info), height = png_get_image_height(h.png, h.info);
    const std::uint64_t rowBytes = std::uint64_t{width} * channels(format) * sizeof(T); // below 2^34
    // Divided, so that nothing overflows. No std::vector can be over PTRDIFF_MAX.
    if (rowBytes > std::min<std::size_t>(maxBytes, PTRDIFF_MAX) / height) // libpng refuses a height of 0
        return fail(errc::too_large);
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);
    image.stride = static_cast<std::size_t>(rowBytes) / sizeof(T);
    image.format = format;
    image.pixels.resize(image.stride * height);

    const bool ok = guarded(h, [&] {
        const bool fileColor = (png_get_color_type(h.png, h.info) & PNG_COLOR_MASK_COLOR) != 0; // or a palette
        const bool color = format == PixelFormat::RGB || format == PixelFormat::RGBA;
        const bool alpha = format == PixelFormat::GrayAlpha || format == PixelFormat::RGBA;
        png_set_expand(h.png); // palette to RGB, 1, 2 and 4 bits to 8, tRNS to alpha
        if constexpr (sizeof(T) == 1) {
            png_set_scale_16(h.png);
        } else {
            png_set_expand_16(h.png);
            if (littleEndian())
                png_set_swap(h.png);
        }
        if (color)
            png_set_gray_to_rgb(h.png);
        else if (fileColor)
            png_set_rgb_to_gray_fixed(h.png, PNG_ERROR_ACTION_NONE, -1, -1); // libpng's own weights
        if (!alpha)
            png_set_strip_alpha(h.png);
        else if (!hasAlpha(h))
            png_set_add_alpha(h.png, 0xFFFF, PNG_FILLER_AFTER);
        const int passes = png_set_interlace_handling(h.png);
        png_read_update_info(h.png, h.info);
        if (png_get_rowbytes(h.png, h.info) != rowBytes) // never, but libpng would write past the end
            png_error(h.png, "unexpected row size");
        for (int pass = 0; pass < passes; ++pass)
            for (png_uint_32 y = 0; y < height; ++y)
                png_read_row(h.png, reinterpret_cast<png_bytep>(image.pixels.data() + image.stride * y), nullptr);
        png_read_end(h.png, h.info); // a file without its end is an error too, and there can be more text
    });
    if (!ok)
        return s.error();

    png_textp text = nullptr;
    const int count = png_get_text(h.png, h.info, &text, nullptr);
    for (int i = 0; i < count; ++i)
        image.text.push_back({fromLatin1(text[i].key), text[i].compression >= PNG_ITXT_COMPRESSION_NONE
                                                           ? std::string(text[i].text) // already UTF-8
                                                           : fromLatin1(text[i].text)});
    return image;
}

// The rules of the PNG standard, without the letters over 126, which would be Latin-1. libpng does not refuse a
// bad key: it writes another one.
inline bool validKey(const std::string& k)
{
    return !k.empty() && k.size() <= 79 && k.front() != ' ' && k.back() != ' ' && k.find("  ") == k.npos &&
           std::all_of(k.begin(), k.end(), [](char c) { return c >= ' ' && c <= '~'; });
}

template <class T>
Result<Bytes> encode(const BasicImageView<T>& image, int level)
{
    if (level < 0 || level > 9)
        return invalid("the compression level is not in 0..9");
    if (image.width < 1 || image.width > PNG_USER_WIDTH_MAX || image.height < 1 || image.height > PNG_USER_HEIGHT_MAX)
        return invalid("the width or height is not in 1..1000000");
    const std::size_t row = static_cast<std::size_t>(image.width) * channels(image.format);
    const auto rows = static_cast<std::size_t>(image.height);
    if (image.stride < row || image.pixels.size() < row || (image.pixels.size() - row) / image.stride < rows - 1)
        return invalid("the pixel buffer is too small for the width, height, stride and format");

    std::vector<png_text> text;
    for (const Text& t : image.text) {
        if (!validKey(t.key))
            return invalid("a text key is not 1..79 printable ASCII characters with single spaces only inside");
        if (t.text.find('\0') != t.text.npos)
            return invalid("a text has a NUL character");
        const bool ascii = std::all_of(t.text.begin(), t.text.end(), [](char c) { return (c & 0x80) == 0; });
        png_text p{};
        p.compression = ascii ? PNG_TEXT_COMPRESSION_NONE : PNG_ITXT_COMPRESSION_NONE; // tEXt is Latin-1, iTXt UTF-8
        p.key = const_cast<char*>(t.key.c_str());
        p.text = const_cast<char*>(t.text.c_str());
        p.lang = p.lang_key = const_cast<char*>(""); // libpng gives a NULL to memcpy
        text.push_back(p);
    }

    Bytes out;
    Session s{std::make_error_code(std::errc::invalid_argument)};
    s.out = &out;
    const Handle h(s);
    const bool ok = guarded(h, [&] {
        constexpr int types[] = {PNG_COLOR_TYPE_GRAY, PNG_COLOR_TYPE_GRAY_ALPHA, PNG_COLOR_TYPE_RGB, PNG_COLOR_TYPE_RGB_ALPHA};
        png_set_write_fn(h.png, &s, onWrite, onFlush);
        png_set_compression_level(h.png, level);
        png_set_IHDR(h.png, h.info, static_cast<png_uint_32>(image.width), static_cast<png_uint_32>(image.height),
                     8 * static_cast<int>(sizeof(T)), types[static_cast<int>(image.format)], PNG_INTERLACE_NONE,
                     PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
        if (!text.empty())
            png_set_text(h.png, h.info, text.data(), static_cast<int>(text.size()));
        png_write_info(h.png, h.info);
        if constexpr (sizeof(T) == 2)
            if (littleEndian())
                png_set_swap(h.png);
        for (std::size_t y = 0; y < rows; ++y)
            png_write_row(h.png, reinterpret_cast<png_const_bytep>(image.pixels.data() + image.stride * y));
        png_write_end(h.png, h.info);
    });
    if (!ok)
        return s.error();
    return out;
}

inline Result<void> save(const std::filesystem::path& path, const Result<Bytes>& png)
{
    if (!png)
        return unexpected<Error>(png.error());
    File f = openFile(path, true);
    if (!f || std::fwrite(png->data(), 1, png->size(), f.get()) != png->size() || std::fclose(f.release()) != 0)
        return fail(lastError());
    return {};
}

} // namespace detail

// What the file says before its pixels, without decoding them: what follows can still be cut or corrupt.
// Errors: not_png, truncated, corrupt (also a side of 0 or over 1000000), too_large (libpng would need over 64 MB for
// the metadata; a long text counts about twice), std::errc::not_enough_memory.
inline Result<Info> info(Input data) { return detail::info(detail::reading(data, nullptr)); }

// The same from a file. Errors: also what the system says (std::errc::no_such_file_or_directory, ...).
inline Result<Info> infoFile(const std::filesystem::path& path)
{
    const detail::File f = detail::openFile(path, false);
    return f ? detail::info(detail::reading({}, f.get())) : detail::fail(detail::lastError());
}

// Decodes a whole PNG file into 8-bit samples, or 16-bit ones with decode<std::uint16_t>(...).
//
// maxBytes limits the memory for the pixels, width * height * channels * sizeof(sample), because the size in the
// header can be forged: a file of 100 bytes may ask for terabytes. It is checked before the pixels are allocated.
//
// Every kind of PNG gives every format. The samples are those of the file, with no gamma correction and no color
// management: the gAMA, sRGB, cHRM and iCCP chunks are ignored. Fewer bits are stretched to the full range (4-bit 15
// is 255), 16 bits are rounded to 8. Without alpha in the format the alpha is dropped, not blended. Color to gray
// uses libpng's weights (0.21 R + 0.72 G + 0.07 B), and that is the one place where those chunks count.
//
// Interlaced files are the same as others. Data after the end of the PNG is ignored. A file that is cut anywhere, or
// has a wrong checksum in the pixels, is an error: never half a picture. But damage in a chunk that is not
// necessary (text, and also tRNS) only leaves that chunk out, as in C, unless it now asks for over 64 MB: too_large.
//
// Errors: as for info(), too_large also over maxBytes. Like any std::vector, the output can throw std::bad_alloc.
template <class T = std::uint8_t>
Result<BasicImage<T>> decode(Input data, std::size_t maxBytes, PixelFormat format = PixelFormat::RGBA)
{
    return detail::decode<T>(detail::reading(data, nullptr), maxBytes, format);
}

// The same from a file, which is read piece by piece.
template <class T = std::uint8_t>
Result<BasicImage<T>> decodeFile(const std::filesystem::path& path, std::size_t maxBytes,
                                 PixelFormat format = PixelFormat::RGBA)
{
    const detail::File f = detail::openFile(path, false);
    return f ? detail::decode<T>(detail::reading({}, f.get()), maxBytes, format) : detail::fail(detail::lastError());
}

// Encodes a picture into a PNG file with the same format and bit depth, not interlaced, and with no color chunks:
// programs take such a file for sRGB. level: 0 only stores, 1 fast .. 9 smallest.
// Errors: std::errc::invalid_argument (Error::message says what is wrong), not_enough_memory. With texts it can also
// throw std::bad_alloc.
inline Result<Bytes> encode(const ImageView& image, int level = 6) { return detail::encode(image, level); }
inline Result<Bytes> encode(const ImageView16& image, int level = 6) { return detail::encode(image, level); }

// The same into a file, which is not touched when the arguments are wrong. After an error of the system, such as a
// full disk, an incomplete file may stay.
inline Result<void> encodeFile(const std::filesystem::path& path, const ImageView& image, int level = 6)
{
    return detail::save(path, encode(image, level));
}
inline Result<void> encodeFile(const std::filesystem::path& path, const ImageView16& image, int level = 6)
{
    return detail::save(path, encode(image, level));
}

}} // namespace png::cxx23 or png::cxx17
