#include "image_decoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <jpeglib.h>
#include <png.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#define SLATE_HAVE_MMAP 1
#endif
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define SLATE_IMG_X86 1
#endif

namespace slate {
namespace {

using Offset = std::uint64_t;
constexpr std::size_t io_buffer_size = 64 * 1024;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
constexpr bool little_endian_host = true;
#else
constexpr bool little_endian_host = false;
#endif

#ifdef SLATE_HAVE_MMAP
struct MmapBuffer {
    void* ptr;
    std::size_t bytes;
};
static const cairo_user_data_key_t mmap_key{};
#endif

// Allocate large image surfaces via anonymous mmap so freeing them returns pages
// immediately to the OS via munmap(), bypassing glibc's sticky per-thread heap arenas!
CairoSurface make_surface(cairo_format_t fmt, int w, int h) {
    if (w <= 0 || h <= 0) return {};
#ifdef SLATE_HAVE_MMAP
    const int stride = cairo_format_stride_for_width(fmt, w);
    if (stride > 0) {
        const std::size_t bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        if (bytes >= 128 * 1024) {
            void* mem = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (mem != MAP_FAILED) {
                auto* raw = cairo_image_surface_create_for_data(
                    static_cast<unsigned char*>(mem), fmt, w, h, stride);
                if (raw && cairo_surface_status(raw) == CAIRO_STATUS_SUCCESS) {
                    auto* info = new MmapBuffer{mem, bytes};
                    if (cairo_surface_set_user_data(raw, &mmap_key, info, +[](void* data) {
                        auto* b = static_cast<MmapBuffer*>(data);
                        ::munmap(b->ptr, b->bytes);
                        delete b;
                    }) == CAIRO_STATUS_SUCCESS) {
                        return CairoSurface(raw, &cairo_surface_destroy);
                    }
                    delete info;
                }
                if (raw) cairo_surface_destroy(raw);
                ::munmap(mem, bytes);
            }
        }
    }
#endif
    auto* raw = cairo_image_surface_create(fmt, w, h);
    if (!raw || cairo_surface_status(raw) != CAIRO_STATUS_SUCCESS) {
        if (raw) cairo_surface_destroy(raw);
        return {};
    }
    return CairoSurface(raw, &cairo_surface_destroy);
}

std::uint16_t read_u16(const std::uint8_t* p, bool le) {
    return le ? static_cast<std::uint16_t>(p[0] | (unsigned(p[1]) << 8))
              : static_cast<std::uint16_t>((unsigned(p[0]) << 8) | p[1]);
}

std::uint32_t read_u32(const std::uint8_t* p, bool le) {
    return le ? (std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
                 (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24))
              : ((std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
                 (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]));
}

std::uint8_t parse_exif_orientation(const std::uint8_t* data, std::size_t len) {
    if (len < 14 || std::memcmp(data, "Exif\0\0", 6) != 0) return 1;
    const std::uint8_t* tiff = data + 6;
    const std::size_t tlen = len - 6;
    bool le = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') le = true;
    else if (tiff[0] == 'M' && tiff[1] == 'M') le = false;
    else return 1;
    if (read_u16(tiff + 2, le) != 42) return 1;
    const std::uint32_t ifd0 = read_u32(tiff + 4, le);
    if (ifd0 + 2 > tlen) return 1;
    const std::uint16_t entries = read_u16(tiff + ifd0, le);
    std::size_t pos = ifd0 + 2;
    for (std::uint16_t i = 0; i < entries && pos + 12 <= tlen; ++i, pos += 12) {
        const std::uint16_t tag = read_u16(tiff + pos, le);
        if (tag == 0x0112) {
            const std::uint16_t type = read_u16(tiff + pos + 2, le);
            const std::uint32_t count = read_u32(tiff + pos + 4, le);
            if (type == 3 && count == 1) {
                const std::uint16_t val = read_u16(tiff + pos + 8, le);
                if (val >= 1 && val <= 8) return static_cast<std::uint8_t>(val);
            }
            return 1;
        }
    }
    return 1;
}

void compute_fit_size(int src_w, int src_h, int max_w, int max_h, int& dst_w, int& dst_h) {
    if (src_w <= 0 || src_h <= 0) { dst_w = dst_h = 0; return; }
    if (max_w <= 0 || max_h <= 0 || (src_w <= max_w && src_h <= max_h)) {
        dst_w = src_w;
        dst_h = src_h;
        return;
    }
    const double scale = std::min(static_cast<double>(max_w) / src_w, static_cast<double>(max_h) / src_h);
    dst_w = std::max(1, std::min(src_w, static_cast<int>(std::lround(src_w * scale))));
    dst_h = std::max(1, std::min(src_h, static_cast<int>(std::lround(src_h * scale))));
}

// Convert non-premultiplied RGBA (or BGRA) 4 bytes/pixel in-place to premultiplied output,
// optionally swapping R <-> B in the exact same SIMD register pass (zero extra pass in libpng!).
// Returns true if any pixel in this row had alpha < 255.
bool premultiply_rgba_scalar(std::uint8_t* row, int width, bool swap_rb) {
    bool transparent = false;
    for (int x = 0; x < width; ++x) {
        std::uint8_t* p = row + static_cast<std::size_t>(x) * 4;
        const unsigned c0 = p[0], c1 = p[1], c2 = p[2], a = p[3];
        if (a == 255) {
            if (swap_rb) { p[0] = static_cast<std::uint8_t>(c2); p[2] = static_cast<std::uint8_t>(c0); }
            continue;
        }
        transparent = true;
        if (a == 0) {
            p[0] = p[1] = p[2] = 0;
        } else {
            auto pm = [a](unsigned c) -> std::uint8_t {
                const unsigned t = c * a + 128u;
                return static_cast<std::uint8_t>((t + (t >> 8)) >> 8);
            };
            const std::uint8_t r0 = pm(c0), r1 = pm(c1), r2 = pm(c2);
            if (swap_rb) { p[0] = r2; p[1] = r1; p[2] = r0; }
            else { p[0] = r0; p[1] = r1; p[2] = r2; }
        }
    }
    return transparent;
}

#ifdef SLATE_IMG_X86
bool premultiply_rgba_sse2(std::uint8_t* row, int width, bool swap_rb) {
    bool transparent = false;
    int x = 0;
    const __m128i zero = _mm_setzero_si128();
    const __m128i v128 = _mm_set1_epi16(128);
    const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xff000000u));
    const __m128i a_lane_255 = _mm_set_epi16(255, 0, 0, 0, 255, 0, 0, 0);
    const __m128i rgb_only = _mm_set_epi16(0, -1, -1, -1, 0, -1, -1, -1);

    for (; x + 4 <= width; x += 4) {
        __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x * 4));
        const __m128i a_cmp = _mm_cmpeq_epi8(_mm_and_si128(px, alpha_mask), alpha_mask);
        if (_mm_movemask_epi8(a_cmp) == 0xffff) {
            if (swap_rb) {
                __m128i lo = _mm_unpacklo_epi8(px, zero);
                __m128i hi = _mm_unpackhi_epi8(px, zero);
                lo = _mm_shufflelo_epi16(_mm_shufflehi_epi16(lo, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));
                hi = _mm_shufflelo_epi16(_mm_shufflehi_epi16(hi, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x * 4), _mm_packus_epi16(lo, hi));
            }
            continue;
        }
        transparent = true;

        __m128i lo = _mm_unpacklo_epi8(px, zero);
        __m128i lo_a = _mm_shufflelo_epi16(lo, _MM_SHUFFLE(3, 3, 3, 3));
        lo_a = _mm_shufflehi_epi16(lo_a, _MM_SHUFFLE(3, 3, 3, 3));
        lo_a = _mm_or_si128(_mm_and_si128(lo_a, rgb_only), a_lane_255);
        __m128i lo_t = _mm_add_epi16(_mm_mullo_epi16(lo, lo_a), v128);
        lo = _mm_srli_epi16(_mm_add_epi16(lo_t, _mm_srli_epi16(lo_t, 8)), 8);
        if (swap_rb) lo = _mm_shufflelo_epi16(_mm_shufflehi_epi16(lo, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));

        __m128i hi = _mm_unpackhi_epi8(px, zero);
        __m128i hi_a = _mm_shufflelo_epi16(hi, _MM_SHUFFLE(3, 3, 3, 3));
        hi_a = _mm_shufflehi_epi16(hi_a, _MM_SHUFFLE(3, 3, 3, 3));
        hi_a = _mm_or_si128(_mm_and_si128(hi_a, rgb_only), a_lane_255);
        __m128i hi_t = _mm_add_epi16(_mm_mullo_epi16(hi, hi_a), v128);
        hi = _mm_srli_epi16(_mm_add_epi16(hi_t, _mm_srli_epi16(hi_t, 8)), 8);
        if (swap_rb) hi = _mm_shufflelo_epi16(_mm_shufflehi_epi16(hi, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));

        _mm_storeu_si128(reinterpret_cast<__m128i*>(row + x * 4), _mm_packus_epi16(lo, hi));
    }
    if (x < width) {
        if (premultiply_rgba_scalar(row + x * 4, width - x, swap_rb)) transparent = true;
    }
    return transparent;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
bool premultiply_rgba_avx2(std::uint8_t* row, int width, bool swap_rb) {
    bool transparent = false;
    int x = 0;
    const __m256i zero = _mm256_setzero_si256();
    const __m256i v128 = _mm256_set1_epi16(128);
    const __m256i alpha_mask = _mm256_set1_epi32(static_cast<int>(0xff000000u));
    const __m256i a_lane_255 = _mm256_set_epi16(255, 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0);
    const __m256i rgb_only = _mm256_set_epi16(0, -1, -1, -1, 0, -1, -1, -1, 0, -1, -1, -1, 0, -1, -1, -1);
    const __m256i rb_shuf = _mm256_setr_epi8(
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);

    for (; x + 8 <= width; x += 8) {
        __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x * 4));
        const __m256i a_cmp = _mm256_cmpeq_epi8(_mm256_and_si256(px, alpha_mask), alpha_mask);
        if (_mm256_movemask_epi8(a_cmp) == -1) {
            if (swap_rb) {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(row + x * 4), _mm256_shuffle_epi8(px, rb_shuf));
            }
            continue;
        }
        transparent = true;
        if (swap_rb) px = _mm256_shuffle_epi8(px, rb_shuf);

        __m256i lo = _mm256_unpacklo_epi8(px, zero);
        __m256i lo_a = _mm256_shufflelo_epi16(lo, _MM_SHUFFLE(3, 3, 3, 3));
        lo_a = _mm256_shufflehi_epi16(lo_a, _MM_SHUFFLE(3, 3, 3, 3));
        lo_a = _mm256_or_si256(_mm256_and_si256(lo_a, rgb_only), a_lane_255);
        __m256i lo_t = _mm256_add_epi16(_mm256_mullo_epi16(lo, lo_a), v128);
        lo = _mm256_srli_epi16(_mm256_add_epi16(lo_t, _mm256_srli_epi16(lo_t, 8)), 8);

        __m256i hi = _mm256_unpackhi_epi8(px, zero);
        __m256i hi_a = _mm256_shufflelo_epi16(hi, _MM_SHUFFLE(3, 3, 3, 3));
        hi_a = _mm256_shufflehi_epi16(hi_a, _MM_SHUFFLE(3, 3, 3, 3));
        hi_a = _mm256_or_si256(_mm256_and_si256(hi_a, rgb_only), a_lane_255);
        __m256i hi_t = _mm256_add_epi16(_mm256_mullo_epi16(hi, hi_a), v128);
        hi = _mm256_srli_epi16(_mm256_add_epi16(hi_t, _mm256_srli_epi16(hi_t, 8)), 8);

        _mm256_storeu_si256(reinterpret_cast<__m256i*>(row + x * 4), _mm256_packus_epi16(lo, hi));
    }
    if (x < width) {
        if (premultiply_rgba_sse2(row + x * 4, width - x, swap_rb)) transparent = true;
    }
    return transparent;
}
#endif
#endif

bool premultiply_rgba(std::uint8_t* row, int width, bool use_simd, bool swap_rb = false) {
    if (!use_simd) return premultiply_rgba_scalar(row, width, swap_rb);
#ifdef SLATE_IMG_X86
#if defined(__GNUC__) || defined(__clang__)
    static const bool have_avx2 = __builtin_cpu_supports("avx2");
    if (have_avx2) return premultiply_rgba_avx2(row, width, swap_rb);
#endif
    return premultiply_rgba_sse2(row, width, swap_rb);
#else
    return premultiply_rgba_scalar(row, width, swap_rb);
#endif
}

// Convert big-endian/non-BGRX RGB (3 bytes) to Cairo 32-bit native pixel row (portable fallback).
void pack_rgb24_to_cairo(const std::uint8_t* src_rgb, std::uint8_t* dst, int width) {
    auto* out = reinterpret_cast<std::uint32_t*>(dst);
    for (int x = 0; x < width; ++x) {
        const std::uint32_t r = src_rgb[x * 3 + 0];
        const std::uint32_t g = src_rgb[x * 3 + 1];
        const std::uint32_t b = src_rgb[x * 3 + 2];
        out[x] = 0xff000000u | (r << 16) | (g << 8) | b;
    }
}

void pack_rgba_to_cairo_be(const std::uint8_t* src_rgba, std::uint8_t* dst, int width, bool& transparent) {
    auto* out = reinterpret_cast<std::uint32_t*>(dst);
    for (int x = 0; x < width; ++x) {
        const unsigned r = src_rgba[x * 4 + 0];
        const unsigned g = src_rgba[x * 4 + 1];
        const unsigned b = src_rgba[x * 4 + 2];
        const unsigned a = src_rgba[x * 4 + 3];
        if (a == 255) {
            out[x] = 0xff000000u | (r << 16) | (g << 8) | b;
        } else {
            transparent = true;
            auto pm = [a](unsigned c) -> unsigned {
                const unsigned t = c * a + 128u;
                return (t + (t >> 8)) >> 8;
            };
            out[x] = (a << 24) | (pm(r) << 16) | (pm(g) << 8) | pm(b);
        }
    }
}

// Streaming O(dst_w) area-averaging box downsampler!
// Accepts premultiplied BGRA (or opaque BGRX) scanlines one at a time and writes
// anti-aliased output rows directly into a Cairo image surface with zero divisions per pixel.
class StreamingBoxScaler {
    int src_w_ = 0, src_h_ = 0, dst_w_ = 0, dst_h_ = 0;
    bool has_alpha_ = false;
    bool swap_rb_output_ = false;
    std::vector<int> sx_end_;        // size dst_w_: exclusive end source x for each dst x
    std::vector<std::uint32_t> acc_; // dst_w_ * 4
    int cur_dy_ = 0;
    int sy_end_ = 0;
    int sy_count_ = 0;

    void advance_dy() {
        const int sy0 = static_cast<int>((std::uint64_t(cur_dy_) * src_h_) / dst_h_);
        sy_end_ = std::max(sy0 + 1, static_cast<int>((std::uint64_t(cur_dy_ + 1) * src_h_) / dst_h_));
        sy_count_ = sy_end_ - sy0;
    }

    void emit_row(std::uint8_t* dst_base, int dst_stride) {
        std::uint32_t* acc = acc_.data();
        std::uint8_t* dst = dst_base + static_cast<std::size_t>(cur_dy_) * dst_stride;
        const int c0 = swap_rb_output_ ? 2 : 0;
        const int c2 = swap_rb_output_ ? 0 : 2;
        int prev_x = 0;
        std::uint32_t last_n = 0;
        std::uint64_t recip = 0;
        for (int dx = 0; dx < dst_w_; ++dx) {
            const int end = sx_end_[dx];
            const std::uint32_t n = static_cast<std::uint32_t>(end - prev_x) * static_cast<std::uint32_t>(sy_count_);
            prev_x = end;
            if (n != last_n) {
                last_n = n;
                recip = (1ULL << 32) / n;
            }
            std::uint8_t* o = dst + static_cast<std::size_t>(dx) * 4;
            const std::uint32_t* a = acc + static_cast<std::size_t>(dx) * 4;
            o[0] = static_cast<std::uint8_t>((std::uint64_t(a[c0]) * recip + (1ULL << 31)) >> 32);
            o[1] = static_cast<std::uint8_t>((std::uint64_t(a[1]) * recip + (1ULL << 31)) >> 32);
            o[2] = static_cast<std::uint8_t>((std::uint64_t(a[c2]) * recip + (1ULL << 31)) >> 32);
            o[3] = has_alpha_
                ? static_cast<std::uint8_t>((std::uint64_t(a[3]) * recip + (1ULL << 31)) >> 32)
                : 255;
        }
        std::memset(acc, 0, acc_.size() * sizeof(std::uint32_t));
        ++cur_dy_;
        if (cur_dy_ < dst_h_) advance_dy();
    }

public:
    void init(int src_w, int src_h, int dst_w, int dst_h, bool has_alpha, bool swap_rb_output = false) {
        src_w_ = src_w;
        src_h_ = src_h;
        dst_w_ = dst_w;
        dst_h_ = dst_h;
        has_alpha_ = has_alpha;
        swap_rb_output_ = swap_rb_output;
        sx_end_.resize(dst_w_);
        int prev = 0;
        for (int dx = 0; dx < dst_w_; ++dx) {
            int end = static_cast<int>((std::uint64_t(dx + 1) * src_w_) / dst_w_);
            if (end <= prev) end = std::min(src_w_, prev + 1);
            sx_end_[dx] = end;
            prev = end;
        }
        acc_.assign(static_cast<std::size_t>(dst_w_) * 4, 0);
        cur_dy_ = 0;
        if (dst_h_ > 0) advance_dy();
    }

    // Feed 3-byte RGB scanline (avoids libpng png_set_bgr + png_set_filler on opaque PNGs!).
    void push_row_rgb24(int sy, const std::uint8_t* src_row, std::uint8_t* dst_base, int dst_stride) {
        if (cur_dy_ >= dst_h_) return;
        std::uint32_t* acc = acc_.data();
        int sx = 0;
        for (int dx = 0; dx < dst_w_; ++dx) {
            const int end = sx_end_[dx];
            std::uint32_t r = 0, g = 0, b = 0;
            for (; sx < end; ++sx) {
                const std::uint8_t* p = src_row + static_cast<std::size_t>(sx) * 3;
                r += p[0]; g += p[1]; b += p[2];
            }
            acc[dx * 4 + 0] += r;
            acc[dx * 4 + 1] += g;
            acc[dx * 4 + 2] += b;
        }
        if (sy + 1 >= sy_end_) emit_row(dst_base, dst_stride);
    }

    // Feed 4-byte scanline (premultiplied BGRA/RGBA or opaque BGRX).
    void push_row(int sy, const std::uint8_t* src_row, std::uint8_t* dst_base, int dst_stride) {
        if (cur_dy_ >= dst_h_) return;

        // Horizontal sum into 32-bit accumulators (SSE2 4-pixel vectorized inner loop).
        std::uint32_t* acc = acc_.data();
        int sx = 0;
#ifdef SLATE_IMG_X86
        const __m128i zero = _mm_setzero_si128();
        for (int dx = 0; dx < dst_w_; ++dx) {
            const int end = sx_end_[dx];
            __m128i sum32 = zero;
            while (sx + 4 <= end) {
                const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row + static_cast<std::size_t>(sx) * 4));
                const __m128i lo16 = _mm_unpacklo_epi8(px, zero);
                const __m128i hi16 = _mm_unpackhi_epi8(px, zero);
                const __m128i sum16 = _mm_add_epi16(lo16, hi16);
                const __m128i p0 = _mm_unpacklo_epi16(sum16, zero);
                const __m128i p1 = _mm_unpackhi_epi16(sum16, zero);
                sum32 = _mm_add_epi32(sum32, _mm_add_epi32(p0, p1));
                sx += 4;
            }
            while (sx < end) {
                const __m128i px = _mm_cvtsi32_si128(*reinterpret_cast<const int*>(src_row + static_cast<std::size_t>(sx) * 4));
                const __m128i p16 = _mm_unpacklo_epi8(px, zero);
                sum32 = _mm_add_epi32(sum32, _mm_unpacklo_epi16(p16, zero));
                ++sx;
            }
            __m128i prev = _mm_loadu_si128(reinterpret_cast<const __m128i*>(acc + static_cast<std::size_t>(dx) * 4));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(acc + static_cast<std::size_t>(dx) * 4), _mm_add_epi32(prev, sum32));
        }
#else
        for (int dx = 0; dx < dst_w_; ++dx) {
            const int end = sx_end_[dx];
            std::uint32_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
            for (; sx < end; ++sx) {
                const std::uint8_t* p = src_row + static_cast<std::size_t>(sx) * 4;
                c0 += p[0]; c1 += p[1]; c2 += p[2]; c3 += p[3];
            }
            acc[dx * 4 + 0] += c0;
            acc[dx * 4 + 1] += c1;
            acc[dx * 4 + 2] += c2;
            acc[dx * 4 + 3] += c3;
        }
#endif
        if (sy + 1 >= sy_end_) emit_row(dst_base, dst_stride);
    }
};

// Apply EXIF orientation 2..8 to a bounded Cairo surface (cache-blocked 32x32 transpose for 90/270 deg).
CairoSurface apply_orientation(const CairoSurface& src, std::uint8_t orientation) {
    if (!src || orientation <= 1 || orientation > 8) return src;
    cairo_surface_flush(src.get());
    const int sw = cairo_image_surface_get_width(src.get());
    const int sh = cairo_image_surface_get_height(src.get());
    const int sstride = cairo_image_surface_get_stride(src.get()) / 4;
    const auto* sp = reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(src.get()));
    const cairo_format_t fmt = cairo_image_surface_get_format(src.get());

    const bool swap_xy = orientation >= 5;
    const int dw = swap_xy ? sh : sw;
    const int dh = swap_xy ? sw : sh;
    auto dst = make_surface(fmt, dw, dh);
    if (!dst) return src;
    const int dstride = cairo_image_surface_get_stride(dst.get()) / 4;
    auto* dp = reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(dst.get()));

    if (!swap_xy) {
        for (int y = 0; y < sh; ++y) {
            const std::uint32_t* srow = sp + static_cast<std::size_t>(y) * sstride;
            if (orientation == 2) {
                std::uint32_t* drow = dp + static_cast<std::size_t>(y) * dstride;
                for (int x = 0; x < sw; ++x) drow[sw - 1 - x] = srow[x];
            } else if (orientation == 3) {
                std::uint32_t* drow = dp + static_cast<std::size_t>(sh - 1 - y) * dstride;
                for (int x = 0; x < sw; ++x) drow[sw - 1 - x] = srow[x];
            } else { // orientation == 4
                std::uint32_t* drow = dp + static_cast<std::size_t>(sh - 1 - y) * dstride;
                std::memcpy(drow, srow, static_cast<std::size_t>(sw) * 4);
            }
        }
    } else {
        constexpr int tile = 32;
        for (int by = 0; by < sh; by += tile) {
            const int y_end = std::min(sh, by + tile);
            for (int bx = 0; bx < sw; bx += tile) {
                const int x_end = std::min(sw, bx + tile);
                for (int y = by; y < y_end; ++y) {
                    const std::uint32_t* srow = sp + static_cast<std::size_t>(y) * sstride;
                    for (int x = bx; x < x_end; ++x) {
                        int dx = 0, dy = 0;
                        switch (orientation) {
                        case 5: dx = y; dy = x; break;
                        case 6: dx = sh - 1 - y; dy = x; break;
                        case 7: dx = sh - 1 - y; dy = sw - 1 - x; break;
                        case 8: dx = y; dy = sw - 1 - x; break;
                        default: break;
                        }
                        dp[static_cast<std::size_t>(dy) * dstride + dx] = srow[x];
                    }
                }
            }
        }
    }
    cairo_surface_mark_dirty(dst.get());
    return dst;
}

// Map an oriented display rectangle [dx0, dx0+dw) x [dy0, dy0+dh) back into raw sensor coordinates.
void unorient_rect(int raw_w, int raw_h, std::uint8_t orientation,
                   int dx0, int dy0, int dw, int dh,
                   int& rx0, int& ry0, int& rw, int& rh) {
    const int dx1 = dx0 + dw;
    const int dy1 = dy0 + dh;
    int rx1 = 0, ry1 = 0;
    switch (orientation) {
    case 2: rx0 = raw_w - dx1; rx1 = raw_w - dx0; ry0 = dy0; ry1 = dy1; break;
    case 3: rx0 = raw_w - dx1; rx1 = raw_w - dx0; ry0 = raw_h - dy1; ry1 = raw_h - dy0; break;
    case 4: rx0 = dx0; rx1 = dx1; ry0 = raw_h - dy1; ry1 = raw_h - dy0; break;
    case 5: rx0 = dy0; rx1 = dy1; ry0 = dx0; ry1 = dx1; break;
    case 6: rx0 = dy0; rx1 = dy1; ry0 = raw_h - dx1; ry1 = raw_h - dx0; break;
    case 7: rx0 = raw_w - dy1; rx1 = raw_w - dy0; ry0 = raw_h - dx1; ry1 = raw_h - dx0; break;
    case 8: rx0 = raw_w - dy1; rx1 = raw_w - dy0; ry0 = dx0; ry1 = dx1; break;
    default: rx0 = dx0; rx1 = dx1; ry0 = dy0; ry1 = dy1; break;
    }
    rx0 = std::clamp(rx0, 0, raw_w);
    rx1 = std::clamp(rx1, rx0, raw_w);
    ry0 = std::clamp(ry0, 0, raw_h);
    ry1 = std::clamp(ry1, ry0, raw_h);
    rw = rx1 - rx0;
    rh = ry1 - ry0;
}

// --- Streaming libjpeg source manager reading from Document in 64 KiB chunks ---
struct DocJpegSource {
    jpeg_source_mgr pub{};
    const Document* doc = nullptr;
    Offset offset = 0;
    Offset file_size = 0;
    std::array<JOCTET, io_buffer_size> buffer{};
    std::array<JOCTET, 2> eoi{0xff, JPEG_EOI};

    static void init_source(j_decompress_ptr) {}

    static boolean fill_input_buffer(j_decompress_ptr cinfo) {
        auto* src = reinterpret_cast<DocJpegSource*>(cinfo->src);
        std::size_t n = 0;
        if (src->offset < src->file_size) {
            try {
                n = src->doc->read_into(src->offset, reinterpret_cast<char*>(src->buffer.data()), src->buffer.size());
            } catch (const std::exception&) {
                n = 0;
            }
            src->offset += n;
        }
        if (n == 0) {
            src->pub.next_input_byte = src->eoi.data();
            src->pub.bytes_in_buffer = 2;
            return TRUE;
        }
        src->pub.next_input_byte = src->buffer.data();
        src->pub.bytes_in_buffer = n;
        return TRUE;
    }

    static void skip_input_data(j_decompress_ptr cinfo, long num_bytes) {
        if (num_bytes <= 0) return;
        auto* src = reinterpret_cast<DocJpegSource*>(cinfo->src);
        const auto skip = static_cast<std::size_t>(num_bytes);
        if (skip <= src->pub.bytes_in_buffer) {
            src->pub.next_input_byte += skip;
            src->pub.bytes_in_buffer -= skip;
        } else {
            const auto rem = skip - src->pub.bytes_in_buffer;
            src->offset = std::min(src->file_size, src->offset + rem);
            src->pub.bytes_in_buffer = 0;
        }
    }

    static void term_source(j_decompress_ptr) {}

    void attach(j_decompress_ptr cinfo, const Document& d) {
        doc = &d;
        offset = 0;
        file_size = d.size();
        pub.init_source = &init_source;
        pub.fill_input_buffer = &fill_input_buffer;
        pub.skip_input_data = &skip_input_data;
        pub.resync_to_restart = &jpeg_resync_to_restart;
        pub.term_source = &term_source;
        pub.bytes_in_buffer = 0;
        pub.next_input_byte = nullptr;
        cinfo->src = &pub;
    }
};

struct JpegErr {
    jpeg_error_mgr pub{};
    jmp_buf env{};
    char message[JMSG_LENGTH_MAX]{};
};

void jpeg_error_exit_fn(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegErr*>(cinfo->err);
    (*cinfo->err->format_message)(cinfo, err->message);
    longjmp(err->env, 1);
}

void jpeg_output_noop(j_common_ptr) {}

// All C++ resources live in this outer RAII state so longjmp never skips any destructor.
struct JpegDecodeContext {
    jpeg_decompress_struct cinfo{};
    JpegErr jerr{};
    DocJpegSource src{};
    bool created = false;
    bool partial_or_aborted = false;
    CairoSurface surface;
    StreamingBoxScaler scaler;
    std::vector<std::uint8_t> strip;
    std::vector<JSAMPROW> row_ptrs;

    ~JpegDecodeContext() {
        if (created) jpeg_destroy_decompress(&cinfo);
    }
};

bool run_jpeg_decode(JpegDecodeContext& ctx,
                     const Document& doc,
                     int req_rx, int req_ry, int req_rw, int req_rh,
                     int target_w, int target_h,
                     const std::function<bool()>& cancelled,
                     const ImageDecodeOptions& options,
                     std::string& error) {
    ctx.cinfo.err = jpeg_std_error(&ctx.jerr.pub);
    ctx.jerr.pub.error_exit = &jpeg_error_exit_fn;
    ctx.jerr.pub.output_message = &jpeg_output_noop;

    if (setjmp(ctx.jerr.env)) {
        error = ctx.jerr.message[0] ? std::string("JPEG decode failed: ") + ctx.jerr.message
                                    : "JPEG decode failed.";
        return false;
    }

    jpeg_create_decompress(&ctx.cinfo);
    ctx.created = true;
    ctx.src.attach(&ctx.cinfo, doc);

    if (jpeg_read_header(&ctx.cinfo, TRUE) != JPEG_HEADER_OK) {
        error = "Invalid JPEG header.";
        return false;
    }

    const int raw_w = static_cast<int>(ctx.cinfo.image_width);
    const int raw_h = static_cast<int>(ctx.cinfo.image_height);
    if (raw_w <= 0 || raw_h <= 0 || raw_w > static_cast<int>(image_max_dimension) ||
        raw_h > static_cast<int>(image_max_dimension) ||
        static_cast<std::uint64_t>(raw_w) * raw_h > image_max_pixels) {
        error = "Image dimensions exceed safe decoding limits.";
        return false;
    }

    // Compute aspect-preserved fitted target dimensions BEFORE selecting libjpeg-turbo M/8 DCT scale!
    // Comparing against the raw bounding box over-decodes non-square images (e.g. 16:9 or 4:3).
    int fit_w = 0, fit_h = 0;
    compute_fit_size(req_rw, req_rh, target_w, target_h, fit_w, fit_h);

    int scale_num = 8;
    for (int m = 1; m <= 8; ++m) {
        const int sw = (req_rw * m + 7) / 8;
        const int sh = (req_rh * m + 7) / 8;
        // Accept 1/8 scale if within 4% of fit size (avoids decoding 4x as many blocks at 2/8).
        const bool close_min = (m == 1 && sw * 100 >= fit_w * 96 && sh * 100 >= fit_h * 96);
        if ((sw >= fit_w && sh >= fit_h) || close_min) {
            scale_num = m;
            break;
        }
    }
    ctx.cinfo.scale_num = static_cast<unsigned>(scale_num);
    ctx.cinfo.scale_denom = 8;
    ctx.cinfo.dct_method = (options.fast_jpeg_dct || scale_num < 8) ? JDCT_IFAST : JDCT_ISLOW;
    ctx.cinfo.do_fancy_upsampling = (options.fancy_upsampling && scale_num == 8) ? TRUE : FALSE;

    const bool is_cmyk = (ctx.cinfo.jpeg_color_space == JCS_CMYK || ctx.cinfo.jpeg_color_space == JCS_YCCK);
#ifdef JCS_EXT_BGRX
    const bool direct_bgrx = little_endian_host && !is_cmyk;
    ctx.cinfo.out_color_space = is_cmyk ? JCS_CMYK : (direct_bgrx ? JCS_EXT_BGRX : JCS_RGB);
#else
    const bool direct_bgrx = false;
    ctx.cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;
#endif

    jpeg_start_decompress(&ctx.cinfo);

    const int scaled_full_w = static_cast<int>(ctx.cinfo.output_width);
    const int scaled_full_h = static_cast<int>(ctx.cinfo.output_height);
    const bool is_crop = (req_rx > 0 || req_ry > 0 || req_rw < raw_w || req_rh < raw_h);

    int crop_x = 0, crop_y = 0, crop_w = scaled_full_w, crop_h = scaled_full_h;
    if (is_crop) {
        crop_x = std::clamp(static_cast<int>((std::int64_t(req_rx) * scaled_full_w) / raw_w), 0, scaled_full_w - 1);
        crop_y = std::clamp(static_cast<int>((std::int64_t(req_ry) * scaled_full_h) / raw_h), 0, scaled_full_h - 1);
        const int crop_x1 = std::clamp(static_cast<int>((std::int64_t(req_rx + req_rw) * scaled_full_w + raw_w - 1) / raw_w),
                                       crop_x + 1, scaled_full_w);
        const int crop_y1 = std::clamp(static_cast<int>((std::int64_t(req_ry + req_rh) * scaled_full_h + raw_h - 1) / raw_h),
                                       crop_y + 1, scaled_full_h);
        crop_w = crop_x1 - crop_x;
        crop_h = crop_y1 - crop_y;
    }

    // Use libjpeg-turbo partial-region decode when cropping!
    int decoded_x0 = 0;
    int decoded_w = scaled_full_w;
    if (is_crop) {
        JDIMENSION xoff = static_cast<JDIMENSION>(crop_x);
        JDIMENSION cw = static_cast<JDIMENSION>(crop_w);
        jpeg_crop_scanline(&ctx.cinfo, &xoff, &cw);
        decoded_x0 = static_cast<int>(xoff);
        decoded_w = static_cast<int>(cw);
    }

    int out_w = 0, out_h = 0;
    compute_fit_size(crop_w, crop_h, target_w, target_h, out_w, out_h);
    ctx.surface = make_surface(CAIRO_FORMAT_RGB24, out_w, out_h);
    if (!ctx.surface) {
        error = "Could not allocate image surface.";
        return false;
    }

    std::uint8_t* dst_base = cairo_image_surface_get_data(ctx.surface.get());
    const int dst_stride = cairo_image_surface_get_stride(ctx.surface.get());
    const int bpp = ctx.cinfo.output_components; // 4 for JCS_EXT_BGRX, 3 for JCS_RGB
    const bool direct_copy = direct_bgrx && !is_crop && out_w == scaled_full_w && out_h == scaled_full_h;
    const bool need_box = (out_w != crop_w || out_h != crop_h);

    if (is_crop && crop_y > 0) {
        if (cancelled && cancelled()) {
            ctx.partial_or_aborted = true;
            jpeg_abort_decompress(&ctx.cinfo);
            return false;
        }
        jpeg_skip_scanlines(&ctx.cinfo, static_cast<JDIMENSION>(crop_y));
    }

    const int batch = std::clamp(options.jpeg_scanline_batch, 1, 64);
    ctx.row_ptrs.resize(static_cast<std::size_t>(batch));

    if (direct_copy) {
        // ZERO-COPY FAST PATH: libjpeg-turbo AVX2 YCbCr->BGRX writes straight into Cairo RGB24!
        int y = 0;
        while (y < out_h) {
            if (cancelled && (y & 31) == 0 && cancelled()) {
                ctx.partial_or_aborted = true;
                jpeg_abort_decompress(&ctx.cinfo);
                return false;
            }
            const int take = std::min(batch, out_h - y);
            for (int i = 0; i < take; ++i) {
                ctx.row_ptrs[i] = dst_base + static_cast<std::size_t>(y + i) * dst_stride;
            }
            const JDIMENSION got = jpeg_read_scanlines(&ctx.cinfo, ctx.row_ptrs.data(), static_cast<JDIMENSION>(take));
            if (got == 0) break;
            y += static_cast<int>(got);
        }
    } else {
        const std::size_t row_bytes = static_cast<std::size_t>(decoded_w) * static_cast<std::size_t>(bpp);
        ctx.strip.resize(static_cast<std::size_t>(batch) * row_bytes);
        std::vector<std::uint8_t> conv_row;
        if (!direct_bgrx) conv_row.resize(static_cast<std::size_t>(crop_w) * 4);
        if (need_box) ctx.scaler.init(crop_w, crop_h, out_w, out_h, false);

        const int x_slice = crop_x - decoded_x0;
        int sy = 0;
        while (sy < crop_h) {
            if (cancelled && (sy & 31) == 0 && cancelled()) {
                ctx.partial_or_aborted = true;
                jpeg_abort_decompress(&ctx.cinfo);
                return false;
            }
            const int take = std::min(batch, crop_h - sy);
            for (int i = 0; i < take; ++i) {
                ctx.row_ptrs[i] = ctx.strip.data() + static_cast<std::size_t>(i) * row_bytes;
            }
            const JDIMENSION got = jpeg_read_scanlines(&ctx.cinfo, ctx.row_ptrs.data(), static_cast<JDIMENSION>(take));
            if (got == 0) break;
            for (JDIMENSION i = 0; i < got; ++i) {
                const std::uint8_t* raw_slice = ctx.row_ptrs[i] + static_cast<std::size_t>(x_slice) * bpp;
                const std::uint8_t* bgrx = raw_slice;
                if (!direct_bgrx) {
                    if (is_cmyk) {
                        auto* out_px = reinterpret_cast<std::uint32_t*>(conv_row.data());
                        for (int x = 0; x < crop_w; ++x) {
                            const unsigned c = raw_slice[x * 4 + 0];
                            const unsigned m = raw_slice[x * 4 + 1];
                            const unsigned yv = raw_slice[x * 4 + 2];
                            const unsigned k = raw_slice[x * 4 + 3];
                            const unsigned r = (c * k + 127u) / 255u;
                            const unsigned g = (m * k + 127u) / 255u;
                            const unsigned b = (yv * k + 127u) / 255u;
                            out_px[x] = 0xff000000u | (r << 16) | (g << 8) | b;
                        }
                    } else {
                        pack_rgb24_to_cairo(raw_slice, conv_row.data(), crop_w);
                    }
                    bgrx = conv_row.data();
                }
                if (need_box) {
                    ctx.scaler.push_row(sy, bgrx, dst_base, dst_stride);
                } else {
                    std::memcpy(dst_base + static_cast<std::size_t>(sy) * dst_stride,
                                bgrx, static_cast<std::size_t>(out_w) * 4);
                }
                ++sy;
            }
        }
    }

    if (is_crop || static_cast<int>(ctx.cinfo.output_scanline) < scaled_full_h) {
        jpeg_abort_decompress(&ctx.cinfo);
    } else {
        jpeg_finish_decompress(&ctx.cinfo);
    }
    cairo_surface_mark_dirty(ctx.surface.get());
    return true;
}

// --- Streaming libpng reader reading from Document in 64 KiB chunks ---
struct DocPngReader {
    const Document* doc = nullptr;
    Offset offset = 0;
    Offset file_size = 0;
    std::array<std::uint8_t, io_buffer_size> buffer{};
    std::size_t pos = 0;
    std::size_t end = 0;

    static void read_fn(png_structp png, png_bytep out, png_size_t length) {
        auto* r = static_cast<DocPngReader*>(png_get_io_ptr(png));
        std::size_t need = length;
        while (need > 0) {
            const std::size_t avail = r->end - r->pos;
            if (avail > 0) {
                const std::size_t take = std::min(need, avail);
                std::memcpy(out, r->buffer.data() + r->pos, take);
                r->pos += take;
                out += take;
                need -= take;
                continue;
            }
            if (r->offset >= r->file_size) {
                png_error(png, "Unexpected end of PNG file");
            }
            if (need >= r->buffer.size()) {
                std::size_t got = 0;
                try {
                    got = r->doc->read_into(r->offset, reinterpret_cast<char*>(out), need);
                } catch (const std::exception&) {
                    png_error(png, "Failed reading PNG file");
                }
                if (got == 0) png_error(png, "Unexpected end of PNG file");
                r->offset += got;
                out += got;
                need -= got;
            } else {
                std::size_t got = 0;
                try {
                    got = r->doc->read_into(r->offset, reinterpret_cast<char*>(r->buffer.data()), r->buffer.size());
                } catch (const std::exception&) {
                    png_error(png, "Failed reading PNG file");
                }
                if (got == 0) png_error(png, "Unexpected end of PNG file");
                r->offset += got;
                r->pos = 0;
                r->end = got;
            }
        }
    }
};

struct PngDecodeContext {
    png_structp png = nullptr;
    png_infop info = nullptr;
    DocPngReader reader{};
    char err_msg[256]{};
    CairoSurface surface;
    StreamingBoxScaler scaler;
    std::vector<std::uint8_t> row_buf;
    std::vector<std::uint8_t> full_buf;
    std::vector<png_bytep> full_ptrs;
    bool actual_alpha = false;

    ~PngDecodeContext() {
        if (png) png_destroy_read_struct(&png, info ? &info : nullptr, nullptr);
    }
};

void png_error_fn(png_structp png, png_const_charp msg) {
    auto* ctx = static_cast<PngDecodeContext*>(png_get_error_ptr(png));
    if (ctx && msg) std::snprintf(ctx->err_msg, sizeof(ctx->err_msg), "%s", msg);
    png_longjmp(png, 1);
}

void png_warn_noop(png_structp, png_const_charp) {}

bool run_png_decode(PngDecodeContext& ctx,
                    const Document& doc,
                    int crop_x, int crop_y, int crop_w, int crop_h,
                    int target_w, int target_h,
                    const std::function<bool()>& cancelled,
                    const ImageDecodeOptions& options,
                    std::string& error) {
    ctx.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &ctx, &png_error_fn, &png_warn_noop);
    if (!ctx.png) {
        error = "Could not initialize PNG decoder.";
        return false;
    }
    ctx.info = png_create_info_struct(ctx.png);
    if (!ctx.info) {
        error = "Could not initialize PNG info structure.";
        return false;
    }

    if (setjmp(png_jmpbuf(ctx.png))) {
        error = ctx.err_msg[0] ? std::string("PNG decode failed: ") + ctx.err_msg
                               : "PNG decode failed.";
        return false;
    }

    ctx.reader.doc = &doc;
    ctx.reader.offset = 0;
    ctx.reader.file_size = doc.size();
    ctx.reader.pos = ctx.reader.end = 0;
    png_set_read_fn(ctx.png, &ctx.reader, &DocPngReader::read_fn);
    // Guard against libpng user-limit defaults blocking legitimate large 256 MP images within our cap.
    png_set_user_limits(ctx.png, image_max_dimension, image_max_dimension);

    png_read_info(ctx.png, ctx.info);

    const png_uint_32 raw_w = png_get_image_width(ctx.png, ctx.info);
    const png_uint_32 raw_h = png_get_image_height(ctx.png, ctx.info);
    if (raw_w == 0 || raw_h == 0 || raw_w > image_max_dimension || raw_h > image_max_dimension ||
        std::uint64_t(raw_w) * raw_h > image_max_pixels) {
        error = "Image dimensions exceed safe decoding limits.";
        return false;
    }

    const int bit_depth = png_get_bit_depth(ctx.png, ctx.info);
    const int color_type = png_get_color_type(ctx.png, ctx.info);
    const int interlace = png_get_interlace_type(ctx.png, ctx.info);

    if (bit_depth == 16) png_set_strip_16(ctx.png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(ctx.png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(ctx.png);
    const bool has_trns = png_get_valid(ctx.png, ctx.info, PNG_INFO_tRNS) != 0;
    if (has_trns) png_set_tRNS_to_alpha(ctx.png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(ctx.png);

    const bool alpha_channel = (color_type & PNG_COLOR_MASK_ALPHA) != 0 || has_trns;
    const bool is_crop = (crop_x > 0 || crop_y > 0 || crop_w < static_cast<int>(raw_w) || crop_h < static_cast<int>(raw_h));
    int out_w = 0, out_h = 0;
    compute_fit_size(crop_w, crop_h, target_w, target_h, out_w, out_h);
    const bool direct_1to1 = !is_crop && out_w == static_cast<int>(raw_w) && out_h == static_cast<int>(raw_h);
    const bool need_box = (out_w != crop_w || out_h != crop_h);
    const int passes = (interlace != PNG_INTERLACE_NONE) ? png_set_interlace_handling(ctx.png) : 1;

    // Avoid libpng's scalar png_set_bgr / png_set_filler passes whenever we can fuse RB-swap
    // into our AVX2 premultiply loop or defer it to the tiny downsampled output row!
    const bool raw_rgb24_downscale = (passes == 1 && !alpha_channel && need_box && little_endian_host);
    const bool fused_rgba_premul = (alpha_channel && little_endian_host);
    if (!raw_rgb24_downscale && !fused_rgba_premul) {
        if (little_endian_host) {
            png_set_bgr(ctx.png);
            if (!alpha_channel) png_set_filler(ctx.png, 0xff, PNG_FILLER_AFTER);
        } else if (!alpha_channel) {
            png_set_filler(ctx.png, 0xff, PNG_FILLER_BEFORE);
        }
    }
    png_read_update_info(ctx.png, ctx.info);

    const cairo_format_t fmt = alpha_channel ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
    ctx.surface = make_surface(fmt, out_w, out_h);
    if (!ctx.surface) {
        error = "Could not allocate image surface.";
        return false;
    }

    std::uint8_t* dst_base = cairo_image_surface_get_data(ctx.surface.get());
    const int dst_stride = cairo_image_surface_get_stride(ctx.surface.get());
    bool any_transparent = false;

    if (passes == 1) {
        // Non-interlaced PNG: pure streaming 1 scanline at a time -> O(raw_w) temp RAM!
        if (direct_1to1 && little_endian_host) {
            // ZERO-COPY FAST PATH directly into Cairo surface rows!
            for (int y = 0; y < out_h; ++y) {
                if (cancelled && (y & 31) == 0 && cancelled()) return false;
                std::uint8_t* row = dst_base + static_cast<std::size_t>(y) * dst_stride;
                png_read_row(ctx.png, row, nullptr);
                if (alpha_channel && premultiply_rgba(row, out_w, options.simd_enabled, /*swap_rb=*/true)) {
                    any_transparent = true;
                }
            }
        } else {
            const std::size_t src_bpp = raw_rgb24_downscale ? 3 : 4;
            ctx.row_buf.resize(static_cast<std::size_t>(raw_w) * src_bpp);
            std::vector<std::uint8_t> be_conv;
            if (!little_endian_host) be_conv.resize(static_cast<std::size_t>(crop_w) * 4);
            if (need_box) {
                // Swap R <-> B once on the tiny emitted output row instead of all raw input pixels!
                ctx.scaler.init(crop_w, crop_h, out_w, out_h, alpha_channel,
                                /*swap_rb_output=*/(raw_rgb24_downscale || fused_rgba_premul));
            }

            const int y_end = crop_y + crop_h;
            for (int y = 0; y < y_end; ++y) {
                if (cancelled && (y & 31) == 0 && cancelled()) return false;
                if (y < crop_y) {
                    png_read_row(ctx.png, nullptr, nullptr);
                    continue;
                }
                png_read_row(ctx.png, ctx.row_buf.data(), nullptr);
                std::uint8_t* slice = ctx.row_buf.data() + static_cast<std::size_t>(crop_x) * src_bpp;
                if (raw_rgb24_downscale) {
                    ctx.scaler.push_row_rgb24(y - crop_y, slice, dst_base, dst_stride);
                    continue;
                }
                const std::uint8_t* ready = slice;
                if (little_endian_host) {
                    if (alpha_channel && premultiply_rgba(slice, crop_w, options.simd_enabled, /*swap_rb=*/!need_box))
                        any_transparent = true;
                } else {
                    if (alpha_channel) {
                        pack_rgba_to_cairo_be(slice, be_conv.data(), crop_w, any_transparent);
                        ready = be_conv.data();
                    }
                }
                if (need_box) {
                    ctx.scaler.push_row(y - crop_y, ready, dst_base, dst_stride);
                } else {
                    std::memcpy(dst_base + static_cast<std::size_t>(y - crop_y) * dst_stride,
                                ready, static_cast<std::size_t>(out_w) * 4);
                }
            }
        }
    } else {
        // Interlaced (Adam7) PNG.
        if (direct_1to1 && little_endian_host) {
            ctx.full_ptrs.resize(raw_h);
            for (png_uint_32 y = 0; y < raw_h; ++y)
                ctx.full_ptrs[y] = dst_base + static_cast<std::size_t>(y) * dst_stride;
            for (int pass = 0; pass < passes; ++pass) {
                for (png_uint_32 y = 0; y < raw_h; ++y) {
                    if (cancelled && (y & 31) == 0 && cancelled()) return false;
                    png_read_row(ctx.png, ctx.full_ptrs[y], nullptr);
                }
            }
            if (alpha_channel) {
                for (int y = 0; y < out_h; ++y) {
                    if (premultiply_rgba(dst_base + static_cast<std::size_t>(y) * dst_stride, out_w, options.simd_enabled, true))
                        any_transparent = true;
                }
            }
        } else if (std::uint64_t(raw_w) * raw_h <= 8ULL * 1024 * 1024) {
            const std::size_t row_bytes = static_cast<std::size_t>(raw_w) * 4;
            ctx.full_buf.resize(static_cast<std::size_t>(raw_h) * row_bytes);
            ctx.full_ptrs.resize(raw_h);
            for (png_uint_32 y = 0; y < raw_h; ++y)
                ctx.full_ptrs[y] = ctx.full_buf.data() + static_cast<std::size_t>(y) * row_bytes;
            for (int pass = 0; pass < passes; ++pass) {
                for (png_uint_32 y = 0; y < raw_h; ++y) {
                    if (cancelled && (y & 31) == 0 && cancelled()) return false;
                    png_read_row(ctx.png, ctx.full_ptrs[y], nullptr);
                }
            }
            if (need_box) ctx.scaler.init(crop_w, crop_h, out_w, out_h, alpha_channel, /*swap_rb_output=*/fused_rgba_premul);
            for (int sy = 0; sy < crop_h; ++sy) {
                std::uint8_t* slice = ctx.full_ptrs[crop_y + sy] + static_cast<std::size_t>(crop_x) * 4;
                if (alpha_channel && little_endian_host && premultiply_rgba(slice, crop_w, options.simd_enabled, /*swap_rb=*/!need_box))
                    any_transparent = true;
                if (need_box) ctx.scaler.push_row(sy, slice, dst_base, dst_stride);
                else std::memcpy(dst_base + static_cast<std::size_t>(sy) * dst_stride, slice, static_cast<std::size_t>(out_w) * 4);
            }
            std::vector<std::uint8_t>().swap(ctx.full_buf);
        } else {
            static constexpr int x_start[7] = {0, 4, 0, 2, 0, 1, 0};
            static constexpr int x_step[7]  = {8, 8, 4, 4, 2, 2, 1};
            static constexpr int y_start[7] = {0, 0, 4, 0, 2, 0, 1};
            static constexpr int y_step[7]  = {8, 8, 8, 4, 4, 2, 2};
            ctx.row_buf.resize(static_cast<std::size_t>(raw_w) * 4);
            for (int pass = 0; pass < passes; ++pass) {
                for (int y = y_start[pass]; y < static_cast<int>(raw_h); y += y_step[pass]) {
                    if (cancelled && (y & 31) == 0 && cancelled()) return false;
                    png_read_row(ctx.png, ctx.row_buf.data(), nullptr);
                    if (y < crop_y || y >= crop_y + crop_h) continue;
                    const int dy = std::clamp(static_cast<int>((std::uint64_t(y - crop_y) * out_h) / crop_h), 0, out_h - 1);
                    std::uint8_t* drow = dst_base + static_cast<std::size_t>(dy) * dst_stride;
                    for (int x = x_start[pass]; x < static_cast<int>(raw_w); x += x_step[pass]) {
                        if (x < crop_x || x >= crop_x + crop_w) continue;
                        const int dx = std::clamp(static_cast<int>((std::uint64_t(x - crop_x) * out_w) / crop_w), 0, out_w - 1);
                        std::uint8_t px[4];
                        std::memcpy(px, ctx.row_buf.data() + static_cast<std::size_t>(x) * 4, 4);
                        if (alpha_channel && little_endian_host && premultiply_rgba_scalar(px, 1, true))
                            any_transparent = true;
                        std::memcpy(drow + static_cast<std::size_t>(dx) * 4, px, 4);
                    }
                }
            }
        }
    }

    ctx.actual_alpha = alpha_channel && any_transparent;
    cairo_surface_mark_dirty(ctx.surface.get());
    return true;
}

} // namespace

bool probe_image(const Document& doc, ImageInfo& out, std::string& error) {
    out = {};
    error.clear();
    const Offset file_size = doc.size();
    if (file_size < 4) {
        error = "File is too small to be a valid JPEG or PNG image.";
        return false;
    }

    std::vector<std::uint8_t> head(static_cast<std::size_t>(std::min<Offset>(file_size, 64 * 1024)));
    try {
        const std::size_t got = doc.read_into(0, reinterpret_cast<char*>(head.data()), head.size());
        head.resize(got);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }

    // PNG signature check
    if (head.size() >= 33 && std::memcmp(head.data(), "\x89PNG\r\n\x1a\n", 8) == 0 &&
        std::memcmp(head.data() + 12, "IHDR", 4) == 0) {
        out.format = ImageFormat::Png;
        out.raw_width = read_u32(head.data() + 16, false);
        out.raw_height = read_u32(head.data() + 20, false);
        out.width = out.raw_width;
        out.height = out.raw_height;
        out.bit_depth = head[24];
        const std::uint8_t color_type = head[25];
        out.progressive = head[28] != 0;
        switch (color_type) {
        case 0: out.color_space = "Grayscale"; out.has_alpha = false; break;
        case 2: out.color_space = "RGB"; out.has_alpha = false; break;
        case 3: out.color_space = "Indexed"; out.has_alpha = false; break;
        case 4: out.color_space = "Grayscale + Alpha"; out.has_alpha = true; break;
        case 6: out.color_space = "RGBA"; out.has_alpha = true; break;
        default: out.color_space = "PNG"; break;
        }
        // Check for tRNS chunk before IDAT in the initial header buffer.
        if (!out.has_alpha) {
            std::size_t pos = 8;
            while (pos + 12 <= head.size()) {
                const std::uint32_t clen = read_u32(head.data() + pos, false);
                if (std::memcmp(head.data() + pos + 4, "tRNS", 4) == 0) {
                    out.has_alpha = true;
                    break;
                }
                if (std::memcmp(head.data() + pos + 4, "IDAT", 4) == 0 ||
                    std::memcmp(head.data() + pos + 4, "IEND", 4) == 0) {
                    break;
                }
                if (clen > head.size() - pos - 12) break;
                pos += 12 + clen;
            }
        }
        if (out.width == 0 || out.height == 0 || out.width > image_max_dimension ||
            out.height > image_max_dimension || std::uint64_t(out.width) * out.height > image_max_pixels) {
            error = "Image dimensions exceed safe preview limits.";
            return false;
        }
        return true;
    }

    // JPEG signature check (SOI 0xFF 0xD8)
    if (head.size() >= 4 && head[0] == 0xff && head[1] == 0xd8) {
        out.format = ImageFormat::Jpeg;
        out.orientation = 1;
        out.has_alpha = false;
        out.bit_depth = 8;

        Offset pos = 2;
        bool found_sof = false;
        bool found_exif = false;
        std::array<std::uint8_t, 16> seg{};

        auto read_bytes = [&](Offset off, std::uint8_t* dst, std::size_t count) -> bool {
            if (off + count > file_size) return false;
            if (off + count <= head.size()) {
                std::memcpy(dst, head.data() + off, count);
                return true;
            }
            try {
                return doc.read_into(off, reinterpret_cast<char*>(dst), count) == count;
            } catch (const std::exception&) {
                return false;
            }
        };

        while (pos + 2 <= file_size) {
            std::uint8_t b = 0;
            if (!read_bytes(pos, &b, 1)) break;
            if (b != 0xff) { ++pos; continue; }
            while (pos < file_size && b == 0xff) {
                ++pos;
                if (!read_bytes(pos, &b, 1)) break;
            }
            if (pos >= file_size) break;
            const std::uint8_t marker = b;
            ++pos;

            if (marker == 0x00 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) continue;
            if (marker == 0xd9 || marker == 0xda) break; // EOI or SOS

            if (!read_bytes(pos, seg.data(), 2)) break;
            const std::uint16_t len = read_u16(seg.data(), false);
            if (len < 2 || pos + len > file_size) break;

            if (marker == 0xe1 && !found_exif && len >= 16) {
                const std::size_t exif_len = std::min<std::size_t>(len - 2, 65536);
                std::vector<std::uint8_t> exif(exif_len);
                if (read_bytes(pos + 2, exif.data(), exif_len)) {
                    out.orientation = parse_exif_orientation(exif.data(), exif_len);
                    found_exif = true;
                }
            } else if ((marker >= 0xc0 && marker <= 0xc3) || (marker >= 0xc5 && marker <= 0xc7) ||
                       (marker >= 0xc9 && marker <= 0xcb) || (marker >= 0xcd && marker <= 0xcf)) {
                if (len >= 8 && read_bytes(pos + 2, seg.data(), 6)) {
                    out.bit_depth = seg[0];
                    out.raw_height = read_u16(seg.data() + 1, false);
                    out.raw_width = read_u16(seg.data() + 3, false);
                    const std::uint8_t comps = seg[5];
                    out.progressive = (marker == 0xc2 || marker == 0xc6 || marker == 0xca || marker == 0xce);
                    out.color_space = comps == 1 ? "Grayscale" : (comps == 4 ? "CMYK" : "RGB");
                    found_sof = true;
                    if (found_exif) break;
                }
            }
            pos += len;
            if (found_sof && found_exif) break;
        }

        if (!found_sof || out.raw_width == 0 || out.raw_height == 0) {
            error = "Could not read JPEG image dimensions.";
            return false;
        }
        if (out.raw_width > image_max_dimension || out.raw_height > image_max_dimension ||
            std::uint64_t(out.raw_width) * out.raw_height > image_max_pixels) {
            error = "Image dimensions exceed safe preview limits.";
            return false;
        }
        if (out.orientation >= 5) {
            out.width = out.raw_height;
            out.height = out.raw_width;
        } else {
            out.width = out.raw_width;
            out.height = out.raw_height;
        }
        return true;
    }

    error = "Unsupported or corrupted image file (expected JPEG or PNG).";
    return false;
}

bool decode_image_overview(const Document& doc,
                           const ImageInfo& info,
                           int max_width,
                           int max_height,
                           const std::function<bool()>& cancelled,
                           DecodedImage& out,
                           std::string& error,
                           const ImageDecodeOptions& options) {
    return decode_image_region(doc, info, 0, 0, static_cast<int>(info.width), static_cast<int>(info.height),
                               max_width, max_height, cancelled, out, error, options);
}

bool decode_image_region(const Document& doc,
                         const ImageInfo& info,
                         int src_x,
                         int src_y,
                         int src_w,
                         int src_h,
                         int max_width,
                         int max_height,
                         const std::function<bool()>& cancelled,
                         DecodedImage& out,
                         std::string& error,
                         const ImageDecodeOptions& options) {
    out = {};
    error.clear();
    if (info.width == 0 || info.height == 0) {
        error = "Invalid image dimensions.";
        return false;
    }
    src_x = std::clamp(src_x, 0, static_cast<int>(info.width) - 1);
    src_y = std::clamp(src_y, 0, static_cast<int>(info.height) - 1);
    src_w = std::clamp(src_w, 1, static_cast<int>(info.width) - src_x);
    src_h = std::clamp(src_h, 1, static_cast<int>(info.height) - src_y);

    if (info.format == ImageFormat::Jpeg) {
        int rx = 0, ry = 0, rw = 0, rh = 0;
        unorient_rect(static_cast<int>(info.raw_width), static_cast<int>(info.raw_height), info.orientation,
                      src_x, src_y, src_w, src_h, rx, ry, rw, rh);
        const bool swap_xy = info.orientation >= 5;
        const int raw_target_w = swap_xy ? max_height : max_width;
        const int raw_target_h = swap_xy ? max_width : max_height;

        JpegDecodeContext ctx;
        if (!run_jpeg_decode(ctx, doc, rx, ry, rw, rh, raw_target_w, raw_target_h, cancelled, options, error))
            return false;
        auto oriented = apply_orientation(ctx.surface, info.orientation);
        out.surface = std::move(oriented);
        out.width = cairo_image_surface_get_width(out.surface.get());
        out.height = cairo_image_surface_get_height(out.surface.get());
        out.src_x = src_x;
        out.src_y = src_y;
        out.src_w = src_w;
        out.src_h = src_h;
        out.has_alpha = false;
        out.full_resolution = (out.width >= src_w && out.height >= src_h);
        return true;
    }

    if (info.format == ImageFormat::Png) {
        PngDecodeContext ctx;
        if (!run_png_decode(ctx, doc, src_x, src_y, src_w, src_h, max_width, max_height, cancelled, options, error))
            return false;
        out.surface = std::move(ctx.surface);
        out.width = cairo_image_surface_get_width(out.surface.get());
        out.height = cairo_image_surface_get_height(out.surface.get());
        out.src_x = src_x;
        out.src_y = src_y;
        out.src_w = src_w;
        out.src_h = src_h;
        out.has_alpha = ctx.actual_alpha;
        out.full_resolution = (out.width >= src_w && out.height >= src_h);
        return true;
    }

    error = "Unsupported image format.";
    return false;
}

} // namespace slate
