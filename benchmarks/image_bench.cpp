#include "document.hpp"
#include "image_decoder.hpp"
#include "image_preview.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <jpeglib.h>
#include <png.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

double us_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

struct MemStats { double rss_mib = 0, hwm_mib = 0; };
MemStats read_mem() {
    MemStats m;
    std::ifstream in("/proc/self/status");
    for (std::string line; std::getline(in, line);) {
        long kib = 0;
        if (std::sscanf(line.c_str(), "VmRSS: %ld kB", &kib) == 1) m.rss_mib = kib / 1024.0;
        if (std::sscanf(line.c_str(), "VmHWM: %ld kB", &kib) == 1) m.hwm_mib = kib / 1024.0;
    }
    return m;
}

// Generate rich photo-like texture (smooth gradients + fine noise + edges) so JPEG/PNG sizes are realistic.
void fill_photo_row(std::uint8_t* dst, int w, int y, int h, int bpp) {
    std::uint32_t seed = static_cast<std::uint32_t>(y * 2654435761u + 17u);
    const int gy = (y * 255) / std::max(1, h - 1);
    for (int x = 0; x < w; ++x) {
        seed = seed * 1664525u + 1013904223u;
        const int noise = static_cast<int>((seed >> 26) & 31) - 16;
        const int gx = (x * 255) / std::max(1, w - 1);
        const int grid = ((x & 63) == 0 || (y & 63) == 0) ? 40 : 0;
        dst[x * bpp + 0] = static_cast<std::uint8_t>(std::clamp(gx + noise + grid, 0, 255));
        dst[x * bpp + 1] = static_cast<std::uint8_t>(std::clamp(gy - noise / 2 + grid, 0, 255));
        dst[x * bpp + 2] = static_cast<std::uint8_t>(std::clamp(((gx ^ gy) & 255) + noise / 2, 0, 255));
        if (bpp == 4) {
            dst[x * bpp + 3] = ((x + y) % 5 == 0) ? static_cast<std::uint8_t>(180 + (seed >> 26)) : 255;
        }
    }
}

void gen_jpeg(const fs::path& path, int w, int h, bool progressive) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("fopen jpeg");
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
    jpeg_set_quality(&cinfo, 90, TRUE);
    if (progressive) jpeg_simple_progression(&cinfo);
    jpeg_start_compress(&cinfo, TRUE);
    std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        fill_photo_row(row.data(), w, y, h, 3);
        JSAMPROW p = row.data();
        jpeg_write_scanlines(&cinfo, &p, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(f);
}

void gen_png(const fs::path& path, int w, int h, bool alpha) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("fopen png");
    auto* png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    auto* info = png_create_info_struct(png);
    png_init_io(png, f);
    // Use fast compression level 1 during fixture generation (standard PNG bitstream, valid deflate).
    png_set_compression_level(png, 1);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 alpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    const int bpp = alpha ? 4 : 3;
    std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * bpp);
    for (int y = 0; y < h; ++y) {
        fill_photo_row(row.data(), w, y, h, bpp);
        png_write_row(png, row.data());
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(f);
}

struct IsolatedResult {
    double decode_ms = 0;
    double peak_mib = 0;
    double delta_hwm_mib = 0;
    double live_rss_mib = 0;
    int out_w = 0, out_h = 0;
};

// Fork a clean child so VmHWM reflects ONLY this single workload!
template <class Fn>
IsolatedResult run_isolated(Fn&& fn) {
    int pipefd[2];
    if (::pipe(pipefd) != 0) throw std::runtime_error("pipe failed");
    const pid_t pid = ::fork();
    if (pid < 0) throw std::runtime_error("fork failed");
    if (pid == 0) {
        ::close(pipefd[0]);
        const auto before = read_mem();
        IsolatedResult r{};
        fn(r);
        const auto after = read_mem();
        r.peak_mib = after.hwm_mib;
        r.delta_hwm_mib = std::max(0.0, after.hwm_mib - before.hwm_mib);
        r.live_rss_mib = after.rss_mib;
        if (::write(pipefd[1], &r, sizeof(r)) != sizeof(r)) _exit(2);
        ::close(pipefd[1]);
        _exit(0);
    }
    ::close(pipefd[1]);
    IsolatedResult r{};
    if (::read(pipefd[0], &r, sizeof(r)) != sizeof(r)) throw std::runtime_error("read pipe failed");
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return r;
}

void compare_workload(const char* name, const fs::path& path, int target_w, int target_h) {
    const auto file_kb = fs::file_size(path) / 1024.0;

    // 1. Baseline: gdk_pixbuf_new_from_file_at_scale + gdk_cairo_surface_create_from_pixbuf (typical GTK app)
    auto pixbuf_res = run_isolated([&](IsolatedResult& r) {
        const auto t0 = Clock::now();
        auto* pix = gdk_pixbuf_new_from_file_at_scale(path.c_str(), target_w, target_h, TRUE, nullptr);
        if (!pix) return;
        const int w = gdk_pixbuf_get_width(pix);
        const int h = gdk_pixbuf_get_height(pix);
        auto* surf = cairo_image_surface_create(gdk_pixbuf_get_has_alpha(pix) ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24, w, h);
        auto* cr = cairo_create(surf);
        gdk_cairo_set_source_pixbuf(cr, pix, 0, 0);
        cairo_paint(cr);
        cairo_destroy(cr);
        r.decode_ms = ms_since(t0);
        r.out_w = w;
        r.out_h = h;
        g_object_unref(pix);
        cairo_surface_destroy(surf);
    });

    // 2. Our direct streaming decoder -> Cairo surface
    auto slate_res = run_isolated([&](IsolatedResult& r) {
        slate::Document doc;
        doc.open(path);
        slate::ImageInfo info;
        slate::DecodedImage dec;
        std::string err;
        const auto t0 = Clock::now();
        if (slate::probe_image(doc, info, err)) {
            slate::decode_image_overview(doc, info, target_w, target_h, {}, dec, err);
        }
        r.decode_ms = ms_since(t0);
        r.out_w = dec.width;
        r.out_h = dec.height;
    });

    std::printf("%-14s (%7.1f KiB) -> %4dx%-4d  | gdk-pixbuf: %7.2f ms, +%5.1f MiB HWM | Slate: %6.2f ms, +%5.1f MiB HWM | %.2fx faster, %.1fx less peak\n",
                name, file_kb, slate_res.out_w, slate_res.out_h,
                pixbuf_res.decode_ms, pixbuf_res.delta_hwm_mib,
                slate_res.decode_ms, slate_res.delta_hwm_mib,
                pixbuf_res.decode_ms / std::max(0.01, slate_res.decode_ms),
                pixbuf_res.delta_hwm_mib / std::max(0.1, slate_res.delta_hwm_mib));
}

void bench_region_crop(const char* name, const fs::path& path, int cx, int cy, int cw, int ch) {
    auto res = run_isolated([&](IsolatedResult& r) {
        slate::Document doc;
        doc.open(path);
        slate::ImageInfo info;
        slate::DecodedImage dec;
        std::string err;
        const auto t0 = Clock::now();
        if (slate::probe_image(doc, info, err)) {
            slate::decode_image_region(doc, info, cx, cy, cw, ch, cw, ch, {}, dec, err);
        }
        r.decode_ms = ms_since(t0);
        r.out_w = dec.width;
        r.out_h = dec.height;
    });
    std::printf("  100%% viewport crop %-12s (%dx%d @ %d,%d): %6.2f ms, +%5.1f MiB HWM\n",
                name, res.out_w, res.out_h, cx, cy, res.decode_ms, res.delta_hwm_mib);
}

void bench_gui_pan_zoom(const fs::path& huge_jpg, const fs::path& huge_png) {
    auto* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 1120, 720);
    slate::ImagePreview preview;
    gtk_container_add(GTK_CONTAINER(window), preview.widget());
    gtk_widget_show_all(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }

    auto wait_ready = [&] {
        while (!g_object_get_data(G_OBJECT(preview.widget()), "image-ready")) {
            g_main_context_iteration(nullptr, FALSE);
            g_usleep(500);
        }
    };

    auto find_canvas = [](GtkWidget* root) -> GtkWidget* {
        auto* list = gtk_container_get_children(GTK_CONTAINER(root));
        GtkWidget* found = nullptr;
        for (auto* it = list; it; it = it->next) {
            if (GTK_IS_DRAWING_AREA(it->data)) { found = GTK_WIDGET(it->data); break; }
        }
        g_list_free(list);
        return found;
    };
    auto* canvas = find_canvas(preview.widget());
    const int cw = std::max(1, gtk_widget_get_allocated_width(canvas));
    const int ch = std::max(1, gtk_widget_get_allocated_height(canvas));
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
    auto* cr = cairo_create(surf);
    gboolean handled = FALSE;

    const auto m_base = read_mem();
    for (const auto& [label, path] : std::vector<std::pair<const char*, fs::path>>{{"huge_75MP_jpg", huge_jpg}, {"huge_48MP_png", huge_png}}) {
        slate::Document doc;
        doc.open(path);
        const auto t0 = Clock::now();
        preview.show(doc.snapshot());
        wait_ready();
        g_signal_emit_by_name(canvas, "draw", cr, &handled);
        const double open_paint_ms = ms_since(t0);
        const auto m_loaded = read_mem();

        // Measure 200 draw frames during pan (pre-tile) and after zoomed 100% tile settles
        preview.zoom_actual();
        std::vector<double> frames_overview, frames_tile;
        for (int i = 0; i < 150; ++i) {
            const auto ft0 = Clock::now();
            g_signal_emit_by_name(canvas, "draw", cr, &handled);
            if (i >= 20) frames_overview.push_back(us_since(ft0));
        }
        // Let background 100% viewport tile finish decoding and measure 1:1 native blit speed
        const auto wait_end = Clock::now() + std::chrono::milliseconds(600);
        while (Clock::now() < wait_end) {
            g_main_context_iteration(nullptr, FALSE);
            g_usleep(1000);
        }
        for (int i = 0; i < 150; ++i) {
            const auto ft0 = Clock::now();
            g_signal_emit_by_name(canvas, "draw", cr, &handled);
            if (i >= 20) frames_tile.push_back(us_since(ft0));
        }
        std::sort(frames_overview.begin(), frames_overview.end());
        std::sort(frames_tile.begin(), frames_tile.end());
        const auto m_tiled = read_mem();
        preview.clear();
        const auto m_after = read_mem();
        std::printf("  GUI %-14s open: %6.2f ms | draw(ov/tile): %5.1f / %5.1f us | RSS base/ov/tile/cleared: %.1f / %.1f / %.1f / %.1f MiB\n",
                    label, open_paint_ms,
                    frames_overview[frames_overview.size() / 2],
                    frames_tile[frames_tile.size() / 2],
                    m_base.rss_mib, m_loaded.rss_mib, m_tiled.rss_mib, m_after.rss_mib);
    }

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    gtk_widget_destroy(window);
}

} // namespace

int main(int argc, char** argv) {
    char tmp[] = "/tmp/slate-img-bench-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    const fs::path dir(tmp);
    struct Clean { fs::path p; ~Clean() { std::error_code ec; fs::remove_all(p, ec); } } clean{dir};

    try {
        std::puts("Generating synthetic benchmark fixtures...");
        const auto hd_jpg = dir / "hd.jpg";
        const auto hd_png = dir / "hd_alpha.png";
        const auto uhd_jpg = dir / "uhd_12mp.jpg";
        const auto prog_jpg = dir / "uhd_12mp_prog.jpg";
        const auto huge_jpg = dir / "huge_75mp.jpg";
        const auto huge_png = dir / "huge_48mp_alpha.png";
        const auto huge_rgb_png = dir / "huge_48mp_rgb.png";
        gen_jpeg(hd_jpg, 1920, 1080, false);
        gen_png(hd_png, 1920, 1080, true);
        gen_jpeg(uhd_jpg, 4096, 3072, false);
        gen_jpeg(prog_jpg, 4096, 3072, true);
        gen_jpeg(huge_jpg, 10000, 7500, false);
        gen_png(huge_png, 8000, 6000, true);
        gen_png(huge_rgb_png, 8000, 6000, false);

        std::puts("\n=== Isolated Overview Decode (target 1440x960, fresh child VmHWM per workload) ===");
        compare_workload("hd_1080p_jpg", hd_jpg, 1440, 960);
        compare_workload("hd_1080p_png", hd_png, 1440, 960);
        compare_workload("uhd_12MP_jpg", uhd_jpg, 1440, 960);
        compare_workload("prog_12MP_jpg", prog_jpg, 1440, 960);
        compare_workload("huge_75MP_jpg", huge_jpg, 1440, 960);
        compare_workload("huge_48MP_rgba", huge_png, 1440, 960);
        compare_workload("huge_48MP_rgb", huge_rgb_png, 1440, 960);

        std::puts("\n=== Zoomed 100% Partial-Region Tile Decode (1280x800 crop at center) ===");
        bench_region_crop("huge_75MP_jpg", huge_jpg, 4360, 3350, 1280, 800);
        bench_region_crop("huge_48MP_png", huge_png, 3360, 2600, 1280, 800);

#ifdef __linux__
        g_setenv("GDK_GL", "disable", FALSE);
#endif
        if (gtk_init_check(&argc, &argv)) {
            std::puts("\n=== Interactive GTK Viewport & RSS Release ===");
            bench_gui_pan_zoom(huge_jpg, huge_png);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Benchmark error: %s\n", e.what());
        return 1;
    }
}
