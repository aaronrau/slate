#include "csv_model.hpp"
#include "csv_preview.hpp"
#include "document.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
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

fs::path stream_dense_csv(const std::string& name, std::size_t target_bytes) {
    auto p = fs::temp_directory_path() / ("slate-csv-bench-" + name);
    std::ofstream out(p, std::ios::binary);
    std::string chunk = "id,timestamp,service,region,host,status,latency_ms,bytes_in,bytes_out,cpu_pct,mem_mb,note\n";
    chunk.reserve(65536);
    std::size_t written = 0;
    int row = 0;
    while (written < target_bytes) {
        char buf[160];
        const int n = std::snprintf(buf, sizeof(buf),
            "%d,2026-12-10T22:%02d:%02dZ,storage-api,us-west-2,node-%04d,OK,%.2f,%d,%d,%.1f,%d,steady_state\n",
            row, (row / 60) % 60, row % 60, row % 1000, (row % 500) * 0.13,
            1024 + (row % 9000), 2048 + (row % 16000), (row % 990) * 0.1, 256 + (row % 4096));
        chunk.append(buf, static_cast<std::size_t>(n));
        if (chunk.size() >= 60000) {
            out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            written += chunk.size();
            chunk.clear();
        }
        ++row;
    }
    if (!chunk.empty()) out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    return p;
}

fs::path stream_quoted_csv(const std::string& name, std::size_t target_bytes) {
    auto p = fs::temp_directory_path() / ("slate-csv-bench-" + name);
    std::ofstream out(p, std::ios::binary);
    std::string chunk = "id,customer,address,description,amount,tags\n";
    chunk.reserve(65536);
    std::size_t written = 0;
    int row = 0;
    while (written < target_bytes) {
        char buf[256];
        const int n = std::snprintf(buf, sizeof(buf),
            "%d,\"Acme, Inc. (%d)\",\"123 Main St, Suite \"\"%d\"\"\",\"Order item\nline two\",$%.2f,\"alpha,beta,gamma\"\n",
            row, row, row % 100, 19.95 + (row % 1000) * 0.25);
        chunk.append(buf, static_cast<std::size_t>(n));
        if (chunk.size() >= 60000) {
            out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            written += chunk.size();
            chunk.clear();
        }
        ++row;
    }
    if (!chunk.empty()) out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    return p;
}

fs::path stream_wide_csv(const std::string& name, std::size_t target_bytes, int cols) {
    auto p = fs::temp_directory_path() / ("slate-csv-bench-" + name);
    std::ofstream out(p, std::ios::binary);
    std::string chunk;
    chunk.reserve(65536);
    for (int c = 0; c < cols; ++c) {
        if (c) chunk.push_back(',');
        chunk += "col_" + std::to_string(c);
    }
    chunk.push_back('\n');
    std::size_t written = 0;
    int row = 0;
    while (written < target_bytes) {
        for (int c = 0; c < cols; ++c) {
            if (c) chunk.push_back(',');
            if (c % 3 == 0) chunk += std::to_string(row * 10 + c);
            else if (c % 3 == 1) chunk += "val_" + std::to_string((row + c) % 999);
            else chunk += "123.45";
        }
        chunk.push_back('\n');
        if (chunk.size() >= 60000) {
            out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            written += chunk.size();
            chunk.clear();
        }
        ++row;
    }
    if (!chunk.empty()) out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    return p;
}

void bench_indexing(const char* label, const fs::path& path) {
    slate::Document doc;
    doc.open(path);
    const double mib = doc.size() / (1024.0 * 1024.0);

    auto run_mode = [&](bool simd) {
        std::vector<double> times;
        std::uint64_t rows = 0;
        std::size_t cps = 0;
        for (int r = 0; r < 5; ++r) {
            auto idx = slate::csv_probe(doc);
            idx.complete = false;
            const auto t0 = Clock::now();
            slate::csv_build_index(doc, idx, {}, slate::csv_default_index_limit * 2, simd);
            times.push_back(ms_since(t0));
            rows = idx.indexed_rows;
            cps = idx.checkpoints.size();
        }
        std::sort(times.begin(), times.end());
        return std::tuple{times[times.size() / 2], rows, cps};
    };

    const auto [scalar_ms, s_rows, s_cps] = run_mode(false);
    const auto [simd_ms, v_rows, v_cps] = run_mode(true);
    if (s_rows != v_rows) throw std::runtime_error("SIMD/Scalar row mismatch!");

    std::printf("%-12s %6.1f MiB (%8llu rows, %5zu cps)  scalar: %6.2f ms (%6.2f GB/s)  SIMD: %6.2f ms (%6.2f GB/s)  speedup: %.2fx\n",
                label, mib, static_cast<unsigned long long>(v_rows), v_cps,
                scalar_ms, (mib / 1024.0) / (scalar_ms / 1000.0),
                simd_ms, (mib / 1024.0) / (simd_ms / 1000.0),
                scalar_ms / simd_ms);
}

void bench_parse_window(const char* label, const fs::path& path) {
    slate::Document doc;
    doc.open(path);
    auto idx = slate::csv_probe(doc);
    slate::csv_build_index(doc, idx);
    slate::CsvRowBuffer buf;
    const auto mid_off = slate::csv_offset_for_row(doc, idx, idx.indexed_rows / 2);

    std::vector<double> samples;
    for (int i = 0; i < 400; ++i) {
        const auto off = slate::csv_offset_for_row(doc, idx, idx.indexed_rows / 2 + i);
        const auto t0 = Clock::now();
        slate::csv_read_rows(doc, off, 30, idx.indexed_rows / 2 + i, buf);
        if (i >= 40) samples.push_back(us_since(t0));
    }
    std::sort(samples.begin(), samples.end());
    (void)mid_off;
    std::printf("  csv_read_rows(30 rows) %-12s  median: %6.1f us  p95: %6.1f us  cells/win: %zu\n",
                label, samples[samples.size() / 2], samples[samples.size() * 95 / 100], buf.cells.size());
}

void bench_gui_scroll(const fs::path& dense_path, const fs::path& wide_path) {
    slate::Document dense_doc, wide_doc;
    dense_doc.open(dense_path);
    wide_doc.open(wide_path);

    auto* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 1120, 720);
    slate::CsvPreview preview;
    gtk_container_add(GTK_CONTAINER(window), preview.widget());
    gtk_widget_show_all(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }

    auto* canvas = gtk_grid_get_child_at(GTK_GRID(preview.widget()), 0, 0);
    const int cw = std::max(1, gtk_widget_get_allocated_width(canvas));
    const int ch = std::max(1, gtk_widget_get_allocated_height(canvas));
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
    auto* cr = cairo_create(surf);

    auto wait_ready = [&] {
        while (!g_object_get_data(G_OBJECT(preview.widget()), "csv-ready")) {
            g_main_context_iteration(nullptr, FALSE);
            g_usleep(500);
        }
    };

    const auto mem_base = read_mem();
    const auto open_t0 = Clock::now();
    preview.show(dense_doc.snapshot());
    // First paint happens immediately after csv_probe!
    gboolean handled = FALSE;
    g_signal_emit_by_name(canvas, "draw", cr, &handled);
    const double first_paint_ms = ms_since(open_t0);
    wait_ready();
    const double ready_ms = ms_since(open_t0);
    const auto mem_loaded = read_mem();
    std::printf("\nGUI dense 16 MiB open -> first paint: %.2f ms  index ready: %.2f ms  RSS: %.1f MiB (base %.1f, peak %.1f)\n",
                first_paint_ms, ready_ms, mem_loaded.rss_mib, mem_base.rss_mib, mem_loaded.hwm_mib);

    for (bool fast : {false, true}) {
        preview.set_ascii_fast_path(fast);
        std::vector<double> frame_us;
        for (int step = 0; step < 500; ++step) {
            const auto t0 = Clock::now();
            preview.scroll_to_row(1000 + step);
            g_signal_emit_by_name(canvas, "draw", cr, &handled);
            if (step >= 50) frame_us.push_back(us_since(t0));
        }
        std::sort(frame_us.begin(), frame_us.end());
        std::printf("  1-row vertical scroll (%-14s)  median: %6.1f us  p95: %6.1f us\n",
                    fast ? "ASCII batched" : "Pango fallback",
                    frame_us[frame_us.size() / 2], frame_us[frame_us.size() * 95 / 100]);
    }

    // Wide 200-column horizontal scroll benchmark
    preview.show(wide_doc.snapshot());
    wait_ready();
    preview.set_ascii_fast_path(true);
    {
        std::vector<double> hframe_us;
        for (int step = 0; step < 400; ++step) {
            const auto t0 = Clock::now();
            preview.scroll_horizontal(step * 35.0);
            g_signal_emit_by_name(canvas, "draw", cr, &handled);
            if (step >= 40) hframe_us.push_back(us_since(t0));
        }
        std::sort(hframe_us.begin(), hframe_us.end());
        std::printf("  200-col horizontal scroll (ASCII batch)  median: %6.1f us  p95: %6.1f us\n",
                    hframe_us[hframe_us.size() / 2], hframe_us[hframe_us.size() * 95 / 100]);
    }

    // 5 GiB sparse CSV jump-to-EOF + scroll benchmark
    char sparse_tmpl[] = "/tmp/slate-csv-bench-5g-XXXXXX";
    const int fd = ::mkstemp(sparse_tmpl);
    if (fd >= 0) {
        const std::uint64_t len = (std::uint64_t{5} << 30) + 128 * 1024;
        if (::ftruncate(fd, static_cast<off_t>(len)) == 0) {
            const std::string hdr = "id,service,region,latency,bytes,status\n";
            if (::pwrite(fd, hdr.data(), hdr.size(), 0) < 0) throw std::runtime_error("pwrite hdr");
            std::string tail;
            for (int r = 0; r < 1000; ++r) {
                char line[48];
                const int n = std::snprintf(line, sizeof(line), "%04d,storage,us-east,1.42,8192,OK\n", r);
                tail.append(line, static_cast<std::size_t>(n));
            }
            const std::uint64_t tail_off = (std::uint64_t{5} << 30);
            if (::pwrite(fd, tail.data(), tail.size(), static_cast<off_t>(tail_off)) < 0)
                throw std::runtime_error("pwrite tail");
            ::close(fd);
            slate::Document huge;
            huge.open(sparse_tmpl);
            const auto t0 = Clock::now();
            preview.show(huge.snapshot(), tail_off);
            g_signal_emit_by_name(canvas, "draw", cr, &handled);
            const double huge_open_ms = ms_since(t0);
            std::vector<double> g5_us;
            for (int step = 0; step < 300; ++step) {
                const auto st = Clock::now();
                preview.scroll_to_offset(tail_off + static_cast<std::uint64_t>(step) * 34);
                g_signal_emit_by_name(canvas, "draw", cr, &handled);
                if (step >= 30) g5_us.push_back(us_since(st));
            }
            std::sort(g5_us.begin(), g5_us.end());
            const auto m5 = read_mem();
            std::printf("  5 GiB sparse CSV jump-to-EOF: %.2f ms  scroll median: %5.1f us  p95: %5.1f us  RSS: %.1f MiB (peak %.1f)\n",
                        huge_open_ms, g5_us[g5_us.size() / 2], g5_us[g5_us.size() * 95 / 100], m5.rss_mib, m5.hwm_mib);
        } else {
            ::close(fd);
        }
        std::error_code ec;
        fs::remove(sparse_tmpl, ec);
    }

    preview.clear();
    const auto mem_cleared = read_mem();
    std::printf("  Post-clear RSS: %.1f MiB (peak %.1f MiB)\n", mem_cleared.rss_mib, mem_cleared.hwm_mib);

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    gtk_widget_destroy(window);
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto dense = stream_dense_csv("dense16.csv", 16 * 1024 * 1024);
        const auto quoted = stream_quoted_csv("quoted16.csv", 16 * 1024 * 1024);
        const auto wide = stream_wide_csv("wide16.csv", 16 * 1024 * 1024, 200);
        const auto huge = stream_dense_csv("dense128.csv", 128 * 1024 * 1024);
        struct Clean {
            std::vector<fs::path> paths;
            ~Clean() { std::error_code ec; for (const auto& p : paths) fs::remove(p, ec); }
        } clean{{dense, quoted, wide, huge}};

        std::puts("=== CSV Indexer Throughput (median of 5 warm runs) ===");
        bench_indexing("dense_16m", dense);
        bench_indexing("quoted_16m", quoted);
        bench_indexing("wide_16m", wide);
        bench_indexing("dense_128m", huge);

        std::puts("\n=== CSV Viewport Row Window Parse (30 rows) ===");
        bench_parse_window("dense_16m", dense);
        bench_parse_window("quoted_16m", quoted);
        bench_parse_window("wide_200col", wide);

#ifdef __linux__
        g_setenv("GDK_GL", "disable", FALSE);
#endif
        if (gtk_init_check(&argc, &argv)) {
            bench_gui_scroll(dense, wide);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Benchmark error: %s\n", e.what());
        return 1;
    }
}
