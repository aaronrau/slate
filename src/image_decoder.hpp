#pragma once

#include "document.hpp"

#include <cairo.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace slate {

constexpr std::uint32_t image_max_dimension = 32768;
constexpr std::uint64_t image_max_pixels = 268435456ULL; // 256 MP source limit

enum class ImageFormat { Unknown, Jpeg, Png };

struct ImageInfo {
    ImageFormat format = ImageFormat::Unknown;
    std::uint32_t width = 0;      // display width (after EXIF orientation)
    std::uint32_t height = 0;     // display height (after EXIF orientation)
    std::uint32_t raw_width = 0;  // stored pixel width
    std::uint32_t raw_height = 0; // stored pixel height
    std::uint8_t orientation = 1; // EXIF 1..8
    std::uint8_t bit_depth = 8;
    bool has_alpha = false;
    bool progressive = false;
    std::string color_space;
};

using CairoSurface = std::shared_ptr<cairo_surface_t>;

struct DecodedImage {
    CairoSurface surface;
    int width = 0;
    int height = 0;
    // Source rectangle (in oriented display-image coordinates) covered by `surface`.
    int src_x = 0;
    int src_y = 0;
    int src_w = 0;
    int src_h = 0;
    bool has_alpha = false;
    bool full_resolution = false;
};

struct ImageDecodeOptions {
    bool simd_enabled = true;
    bool fast_jpeg_dct = false;        // JDCT_IFAST vs JDCT_ISLOW
    bool fancy_upsampling = true;      // JPEG fancy chroma upsampling
    int jpeg_scanline_batch = 16;      // Scanlines read per jpeg_read_scanlines call
};

// Fast header-only probe (< 0.05 ms, reads <= 64 KiB in normal files).
// Validates JPEG/PNG magic, dimensions, EXIF orientation, alpha presence, and bomb limits.
bool probe_image(const Document& doc, ImageInfo& out, std::string& error);

// Decode a full-image overview bounded to fit within (max_width x max_height) while preserving
// aspect ratio (never upscales beyond native resolution). Uses libjpeg-turbo DCT scaling and
// streaming row-by-row area-averaging box downsampling to keep peak memory O(target_pixels).
bool decode_image_overview(const Document& doc,
                           const ImageInfo& info,
                           int max_width,
                           int max_height,
                           const std::function<bool()>& cancelled,
                           DecodedImage& out,
                           std::string& error,
                           const ImageDecodeOptions& options = {});

// Decode a zoomed-in viewport crop [src_x, src_y, src_w, src_h] (in oriented image coordinates)
// into a surface bounded by (max_width x max_height).
// Uses libjpeg-turbo jpeg_skip_scanlines + jpeg_crop_scanline for JPEGs and streaming row skip
// for PNGs so even 100 MP images decode zoomed tiles in milliseconds with < 12 MiB RAM.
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
                         const ImageDecodeOptions& options = {});

} // namespace slate
