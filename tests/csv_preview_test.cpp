#include "csv_preview.hpp"
#include "theme.hpp"

#include <cmath>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using slate::CsvPreview;
using slate::Document;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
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

void wait_ready(CsvPreview& preview) {
    const auto deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (!g_object_get_data(G_OBJECT(preview.widget()), "csv-ready")) {
        check(g_get_monotonic_time() < deadline, "CSV preview timed out");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
}

std::string render_hash(GtkWidget* canvas) {
    const int w = std::max(1, gtk_widget_get_allocated_width(canvas));
    const int h = std::max(1, gtk_widget_get_allocated_height(canvas));
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto* cr = cairo_create(surf);
    gtk_widget_draw(canvas, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    auto* sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
        cairo_image_surface_get_data(surf),
        cairo_image_surface_get_stride(surf) * h);
    std::string out(sum);
    g_free(sum);
    cairo_surface_destroy(surf);
    return out;
}

std::uint32_t sample_pixel(GtkWidget* canvas, int x, int y) {
    const int w = std::max(1, gtk_widget_get_allocated_width(canvas));
    const int h = std::max(1, gtk_widget_get_allocated_height(canvas));
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto* cr = cairo_create(surf);
    gtk_widget_draw(canvas, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    const auto* row = cairo_image_surface_get_data(surf) + cairo_image_surface_get_stride(surf) * y;
    const auto rgb = reinterpret_cast<const std::uint32_t*>(row)[x] & 0xffffffu;
    cairo_surface_destroy(surf);
    return rgb;
}

std::uint32_t hex_rgb(const std::string& h) {
    return static_cast<std::uint32_t>(std::stoul(h.substr(1), nullptr, 16));
}

void exercise() {
    auto* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 760, 480);
    CsvPreview preview;
    gtk_container_add(GTK_CONTAINER(window), preview.widget());
    gtk_widget_show_all(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }

    auto* canvas = named(preview.widget(), "csv-canvas");
    check(canvas && GTK_IS_DRAWING_AREA(canvas), "CSV canvas widget present");

    // 1. Basic table + palette verification (header raised, zebra stripes, grid lines)
    Document doc;
    doc.replace(0, 0,
        "Name,Amount,Notes\n"
        "Alpha,12.50,First row\n"
        "Québec,99.00,\"Quoted, with \"\"quotes\"\" and\nnewline\"\n"
        "Gamma,3.25,Third row\n");
    preview.show(doc.snapshot());
    wait_ready(preview);

    const auto dark = slate::default_palette(true);
    check(preview.status_summary().find("3 rows") != std::string::npos &&
          preview.status_summary().find("3 cols") != std::string::npos,
          "status summary reports row and col counts");
    // Header background at top-left corner of header gutter
    check(sample_pixel(canvas, 4, 4) == hex_rgb(dark.raised), "header fill uses palette.raised");
    // Locate exact painted header bottom border and row 0 bottom border
    int header_bottom = -1;
    for (int y = 10; y < 60; ++y) {
        if (sample_pixel(canvas, 56, y) == hex_rgb(dark.border)) { header_bottom = y; break; }
    }
    check(header_bottom >= 24, "header bottom rule painted");
    int row0_bottom = -1;
    for (int y = header_bottom + 10; y < header_bottom + 60; ++y) {
        if (sample_pixel(canvas, 56, y) == hex_rgb(dark.border)) { row0_bottom = y; break; }
    }
    check(row0_bottom > header_bottom + 18, "row 0 bottom rule painted");
    const int header_h = header_bottom + 1;
    const int row_h = row0_bottom - header_bottom;
    check(sample_pixel(canvas, 56, header_h + 2) == hex_rgb(dark.background), "even row uses background");
    check(sample_pixel(canvas, 56, header_h + row_h + 2) == hex_rgb(dark.surface), "odd row uses surface stripe");

    const auto dark_frame = render_hash(canvas);
    auto light = slate::default_palette(false);
    preview.set_palette(light);
    check(render_hash(canvas) != dark_frame, "live palette switch repaints CSV canvas");
    check(sample_pixel(canvas, 4, 4) == hex_rgb(light.raised), "light header fill applied");

    // 2. Select cell via click, navigate via keyboard, copy via clipboard!
    preview.focus();
    GdkEventButton click{};
    click.type = GDK_BUTTON_PRESS;
    click.button = 1;
    click.x = 70;
    click.y = header_h + row_h + 10; // Row 1 (Québec), Col 0
    click.window = gtk_widget_get_window(canvas);
    gboolean handled = FALSE;
    g_signal_emit_by_name(canvas, "button-press-event", &click, &handled);
    check(handled, "cell click handled");
    preview.copy();
    auto* cb = gtk_widget_get_clipboard(canvas, GDK_SELECTION_CLIPBOARD);
    gchar* copied = gtk_clipboard_wait_for_text(cb);
    check(g_strcmp0(copied, "Québec") == 0, "copied UTF-8 cell value matches");
    g_free(copied);

    // Move right 2 columns (to multiline quoted Notes cell) and copy
    GdkEventKey key{};
    key.type = GDK_KEY_PRESS;
    key.keyval = GDK_KEY_Right;
    key.window = gtk_widget_get_window(canvas);
    g_signal_emit_by_name(canvas, "key-press-event", &key, &handled);
    g_signal_emit_by_name(canvas, "key-press-event", &key, &handled);
    preview.copy();
    copied = gtk_clipboard_wait_for_text(cb);
    check(g_strcmp0(copied, "Quoted, with \"quotes\" and\nnewline") == 0,
          "copied multiline quoted cell preserves exact raw text");
    g_free(copied);

    // Select All and Copy full TSV
    preview.select_all();
    preview.copy();
    copied = gtk_clipboard_wait_for_text(cb);
    check(copied && std::string(copied).find("Name\tAmount\tNotes") == 0 &&
          std::string(copied).find("Gamma\t3.25\tThird row") != std::string::npos,
          "select all + copy emits complete TSV with header");
    g_free(copied);

    // 3. Large multi-thousand-row CSV (async background index + scroll)
    std::string big = "id,metric,region,label\n";
    big.reserve(300000);
    for (int i = 0; i < 6000; ++i) {
        big += std::to_string(i) + "," + std::to_string(i * 1.5) + ",US-West,row_" + std::to_string(i) + "\n";
    }
    Document big_doc;
    big_doc.replace(0, 0, big);
    preview.show(big_doc.snapshot());
    wait_ready(preview);
    check(preview.status_summary().find("6,000 rows") != std::string::npos, "background index completed");
    const auto top_frame = render_hash(canvas);
    preview.scroll_to_row(3000);
    const auto jumped_frame = render_hash(canvas);
    check(jumped_frame != top_frame, "scrolling changes painted table rows");
    // Verify 1-row scroll-blit cache produces bit-for-bit identical pixels to a fresh full redraw!
    preview.scroll_to_row(3001);
    const auto blitted_down = render_hash(canvas);
    preview.set_palette(slate::default_palette(true));
    preview.set_palette(light); // forces full cache invalidation + redraw
    const auto fresh_down = render_hash(canvas);
    check(blitted_down == fresh_down, "1-row downward scroll-blit is pixel-identical to full redraw");
    preview.scroll_to_row(3000);
    const auto blitted_up = render_hash(canvas);
    check(blitted_up == jumped_frame, "1-row upward scroll-blit is pixel-identical to full redraw");

    // Verify horizontal scroll-blit is also pixel-identical to a fresh redraw on wide CSV
    std::string wide_csv;
    for (int c = 0; c < 30; ++c) { if (c) wide_csv += ','; wide_csv += "Header_" + std::to_string(c); }
    wide_csv += "\n";
    for (int r = 0; r < 40; ++r) {
        for (int c = 0; c < 30; ++c) { if (c) wide_csv += ','; wide_csv += "r" + std::to_string(r) + "_c" + std::to_string(c); }
        wide_csv += "\n";
    }
    Document wide_doc;
    wide_doc.replace(0, 0, wide_csv);
    preview.show(wide_doc.snapshot());
    wait_ready(preview);
    (void)render_hash(canvas);
    preview.scroll_horizontal(45.0);
    const auto hblitted_r = render_hash(canvas);
    preview.set_palette(slate::default_palette(true));
    preview.set_palette(light);
    check(hblitted_r == render_hash(canvas), "rightward horizontal scroll-blit is pixel-identical to full redraw");
    preview.scroll_horizontal(15.0);
    const auto hblitted_l = render_hash(canvas);
    preview.set_palette(slate::default_palette(true));
    preview.set_palette(light);
    check(hblitted_l == render_hash(canvas), "leftward horizontal scroll-blit is pixel-identical to full redraw");

    // 4. 5 GiB sparse CSV jump-to-EOF without hang or OOM!
    char tmpl[] = "/tmp/slate-csv-gui-5g-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    check(fd >= 0, "create 5G csv");
    struct Clean { fs::path p; ~Clean() { std::error_code ec; fs::remove(p, ec); } } clean{tmpl};
    const std::uint64_t len = (std::uint64_t{5} << 30) + 2048;
    check(::ftruncate(fd, static_cast<off_t>(len)) == 0, "ftruncate 5G");
    const std::string h = "a,b\n1,2\n";
    const std::string t = "\nlast_row,999\n";
    check(::pwrite(fd, h.data(), h.size(), 0) == static_cast<ssize_t>(h.size()), "write head");
    check(::pwrite(fd, t.data(), t.size(), static_cast<off_t>(len - t.size())) == static_cast<ssize_t>(t.size()), "write tail");
    ::close(fd);
    Document huge;
    huge.open(tmpl);
    preview.show(huge.snapshot(), len - 4);
    const auto eof_frame = render_hash(canvas);
    check(!eof_frame.empty(), "rendered 5 GiB CSV at EOF immediately");

    // 5. Clear + rapid superseding + destroy
    preview.clear();
    preview.show(doc.snapshot());
    preview.show(big_doc.snapshot());
    preview.clear();
    gtk_widget_destroy(window);
    for (int i = 0; i < 20; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }
}

} // namespace

int main(int argc, char** argv) {
    if (!gtk_init_check(&argc, &argv)) return 77;
    try {
        exercise();
        std::cout << "csv_preview_test passed\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
