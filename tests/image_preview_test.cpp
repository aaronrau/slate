#include "image_decoder.hpp"
#include "image_preview.hpp"
#include "theme.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <jpeglib.h>
#include <png.h>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace slate;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

void write_jpeg(const fs::path& path, int w, int h, bool progressive, std::uint8_t exif_orientation = 1) {
    FILE* f = std::fopen(path.c_str(), "wb");
    check(f != nullptr, "open jpeg for write");
    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, f);
    cinfo.image_width = static_cast<JDIMENSION>(w);
    cinfo.image_height = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    if (progressive) jpeg_simple_progression(&cinfo);
    jpeg_start_compress(&cinfo, TRUE);

    if (exif_orientation >= 1 && exif_orientation <= 8 && exif_orientation != 1) {
        // Minimal valid little-endian EXIF APP1 payload with tag 0x0112 = orientation.
        std::uint8_t exif[] = {
            'E','x','i','f',0,0,
            'I','I', 42,0, 8,0,0,0,
            1,0,
            0x12,0x01, 3,0, 1,0,0,0, exif_orientation,0,0,0,
            0,0,0,0
        };
        jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exif, sizeof(exif));
    }

    std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            // Distinct quadrant colors so orientation & crop tests are unambiguous:
            // top-left: red, top-right: green, bottom-left: blue, bottom-right: yellow
            const bool right = x >= w / 2;
            const bool bottom = y >= h / 2;
            row[x * 3 + 0] = (!right && !bottom) || (right && bottom) ? 230 : 20;
            row[x * 3 + 1] = (right && !bottom) || (right && bottom) ? 230 : 20;
            row[x * 3 + 2] = (!right && bottom) ? 230 : 20;
        }
        JSAMPROW ptr = row.data();
        jpeg_write_scanlines(&cinfo, &ptr, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(f);
}

void write_png(const fs::path& path, int w, int h, bool with_alpha, bool interlaced) {
    FILE* f = std::fopen(path.c_str(), "wb");
    check(f != nullptr, "open png for write");
    auto* png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    auto* info = png_create_info_struct(png);
    check(png && info, "png write structs");
    png_init_io(png, f);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 with_alpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB,
                 interlaced ? PNG_INTERLACE_ADAM7 : PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    const int bpp = with_alpha ? 4 : 3;
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w) * h * bpp);
    std::vector<png_bytep> rows(static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y) {
        rows[y] = img.data() + static_cast<std::size_t>(y) * w * bpp;
        for (int x = 0; x < w; ++x) {
            auto* p = rows[y] + x * bpp;
            p[0] = static_cast<std::uint8_t>((x * 255) / std::max(1, w - 1));
            p[1] = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
            p[2] = 128;
            if (with_alpha) p[3] = (x < w / 2) ? 128 : 255;
        }
    }
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(f);
}

std::uint32_t pixel_at(const CairoSurface& s, int x, int y) {
    cairo_surface_flush(s.get());
    const auto* row = cairo_image_surface_get_data(s.get()) + cairo_image_surface_get_stride(s.get()) * y;
    return reinterpret_cast<const std::uint32_t*>(row)[x];
}

GtkWidget* named(GtkWidget* root, const char* name) {
    if (g_strcmp0(gtk_widget_get_name(root), name) == 0) return root;
    if (!GTK_IS_CONTAINER(root)) return nullptr;
    auto* children = gtk_container_get_children(GTK_CONTAINER(root));
    GtkWidget* found = nullptr;
    for (auto* it = children; it && !found; it = it->next) found = named(GTK_WIDGET(it->data), name);
    g_list_free(children);
    return found;
}

void wait_ready(ImagePreview& preview) {
    const auto deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (!g_object_get_data(G_OBJECT(preview.widget()), "image-ready")) {
        check(g_get_monotonic_time() < deadline, "image preview timed out");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
}

void test_decoder(const fs::path& dir) {
    // 1. Baseline & Progressive JPEG + DCT scaling + streaming downscale + partial crop
    const auto jpg = dir / "quads.jpg";
    write_jpeg(jpg, 1600, 1200, false, 1);
    Document d;
    d.open(jpg);
    ImageInfo info;
    std::string err;
    check(probe_image(d, info, err), "probe baseline JPEG");
    check(info.format == ImageFormat::Jpeg && info.width == 1600 && info.height == 1200 && !info.progressive,
          "baseline JPEG dimensions");

    DecodedImage ov;
    check(decode_image_overview(d, info, 400, 300, {}, ov, err), "decode overview JPEG");
    check(ov.width == 400 && ov.height == 300 && !ov.full_resolution, "overview scaled to 400x300");
    // Top-left quadrant should be red (R > 180, G < 60, B < 60)
    const auto tl = pixel_at(ov.surface, 50, 50);
    check(((tl >> 16) & 255) > 180 && ((tl >> 8) & 255) < 60 && (tl & 255) < 60, "JPEG top-left is red");
    // Bottom-left quadrant should be blue
    const auto bl = pixel_at(ov.surface, 50, 250);
    check(((bl >> 16) & 255) < 60 && (bl & 255) > 180, "JPEG bottom-left is blue");

    // Partial region crop in bottom-right quadrant (yellow: R > 180, G > 180, B < 60)
    DecodedImage crop;
    check(decode_image_region(d, info, 900, 700, 400, 300, 400, 300, {}, crop, err), "JPEG partial crop");
    check(crop.width == 400 && crop.height == 300 && crop.full_resolution, "crop at 1:1 native");
    const auto br = pixel_at(crop.surface, 200, 150);
    check(((br >> 16) & 255) > 180 && ((br >> 8) & 255) > 180 && (br & 255) < 60, "JPEG crop bottom-right is yellow");

    // 2. EXIF orientation 6 (90 deg CW: raw 320x200 -> display 200x320; raw top-left red moves to top-right!)
    const auto rot = dir / "exif6.jpg";
    write_jpeg(rot, 320, 200, true, 6);
    Document drot;
    drot.open(rot);
    check(probe_image(drot, info, err), "probe EXIF-6 progressive JPEG");
    check(info.progressive && info.orientation == 6 && info.width == 200 && info.height == 320,
          "EXIF-6 swaps width/height");
    check(decode_image_overview(drot, info, 400, 400, {}, ov, err), "decode EXIF-6 JPEG");
    check(ov.width == 200 && ov.height == 320, "oriented surface is 200x320");
    const auto rot_tr = pixel_at(ov.surface, 150, 40); // raw top-left (red) rotated 90 CW -> top-right!
    check(((rot_tr >> 16) & 255) > 180 && ((rot_tr >> 8) & 255) < 60, "EXIF-6 rotation placed red at top-right");

    // 3. PNG RGBA + SIMD vs Scalar premultiplied alpha exact match + streaming downscale + ROI crop
    const auto png_a = dir / "alpha.png";
    write_png(png_a, 800, 600, true, false);
    Document dp;
    dp.open(png_a);
    check(probe_image(dp, info, err), "probe RGBA PNG");
    check(info.format == ImageFormat::Png && info.width == 800 && info.height == 600 && info.has_alpha, "PNG metadata");

    DecodedImage simd_img, scalar_img;
    ImageDecodeOptions opt_simd{true}, opt_scalar{false};
    check(decode_image_overview(dp, info, 800, 600, {}, simd_img, err, opt_simd), "PNG 1:1 SIMD");
    check(decode_image_overview(dp, info, 800, 600, {}, scalar_img, err, opt_scalar), "PNG 1:1 scalar");
    check(simd_img.has_alpha && scalar_img.has_alpha, "alpha detected");
    const auto stride = cairo_image_surface_get_stride(simd_img.surface.get());
    check(std::memcmp(cairo_image_surface_get_data(simd_img.surface.get()),
                      cairo_image_surface_get_data(scalar_img.surface.get()),
                      static_cast<std::size_t>(stride) * 600) == 0,
          "SIMD and scalar premultiplied alpha outputs are bit-for-bit identical");

    // Streaming PNG downscale & ROI crop
    DecodedImage png_small, png_roi;
    check(decode_image_overview(dp, info, 200, 150, {}, png_small, err), "PNG streaming box downscale");
    check(png_small.width == 200 && png_small.height == 150 && png_small.has_alpha, "PNG downscaled size");
    check(decode_image_region(dp, info, 500, 300, 200, 200, 200, 200, {}, png_roi, err), "PNG ROI crop");
    check(png_roi.width == 200 && png_roi.height == 200 && !png_roi.has_alpha,
          "right-half PNG ROI is fully opaque (has_alpha == false)");

    // 4. Interlaced Adam7 PNG
    const auto png_i = dir / "interlaced.png";
    write_png(png_i, 320, 240, false, true);
    Document di;
    di.open(png_i);
    check(probe_image(di, info, err) && info.progressive, "probe interlaced PNG");
    check(decode_image_overview(di, info, 160, 120, {}, ov, err) && ov.width == 160 && ov.height == 120,
          "interlaced PNG downscale");

    // 5. Corrupt & truncated files fail cleanly without crashing!
    const auto bad = dir / "corrupt.jpg";
    std::ofstream(bad, std::ios::binary) << "\xff\xd8\xff\xe0\x00\x10JFIF_CORRUPTED";
    Document dbad;
    dbad.open(bad);
    check(!probe_image(dbad, info, err) && !err.empty(), "corrupt JPEG rejected cleanly");
}

void test_gui(const fs::path& dir) {
    auto* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 800, 600);
    ImagePreview preview;
    gtk_container_add(GTK_CONTAINER(window), preview.widget());
    gtk_widget_show_all(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }

    auto* canvas = named(preview.widget(), "image-canvas");
    check(canvas && GTK_IS_DRAWING_AREA(canvas), "image canvas widget");

    // Small PNG opens at 100% (not stretched)
    const auto small_png = dir / "small.png";
    write_png(small_png, 120, 80, true, false);
    Document dsmall;
    dsmall.open(small_png);
    preview.show(dsmall.snapshot());
    wait_ready(preview);
    check(std::abs(preview.zoom_level() - 1.0) < 0.01, "small image opens at 100%");
    check(preview.status_summary().find("120 × 80") != std::string::npos, "status shows dimensions");

    // Large JPEG opens fitted (< 100%), zoom in/out/actual/fit work!
    Document dlarge;
    dlarge.open(dir / "quads.jpg");
    preview.show(dlarge.snapshot());
    wait_ready(preview);
    check(preview.zoom_level() < 0.9, "large JPEG opens fitted to window");
    const double fitted = preview.zoom_level();
    preview.zoom_actual();
    check(std::abs(preview.zoom_level() - 1.0) < 0.01, "actual size sets 100%");
    preview.zoom_in();
    check(preview.zoom_level() > 1.2, "zoom in increases scale");
    preview.zoom_fit();
    check(std::abs(preview.zoom_level() - fitted) < 0.02, "fit restores fit zoom");

    // Paint check + theme palette switch
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 800, 560);
    auto* cr = cairo_create(surf);
    gtk_widget_draw(canvas, cr);
    preview.set_palette(slate::default_palette(false));
    gtk_widget_draw(canvas, cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);

    // Corrupt file shows error cleanly without crash
    Document dbad;
    dbad.open(dir / "corrupt.jpg");
    preview.show(dbad.snapshot());
    wait_ready(preview);
    check(preview.status_summary().empty(), "corrupt image clears status summary");

    preview.clear();
    gtk_widget_destroy(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }
}

} // namespace

int main(int argc, char** argv) {
    char tmp[] = "/tmp/slate-img-test-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    const fs::path dir(tmp);
    struct Clean { fs::path p; ~Clean() { std::error_code ec; fs::remove_all(p, ec); } } clean{dir};

    try {
        test_decoder(dir);
        if (gtk_init_check(&argc, &argv)) {
            test_gui(dir);
        }
        std::cout << "image_preview_test passed\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
