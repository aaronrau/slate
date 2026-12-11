#include "csv_preview.hpp"
#include "csv_model.hpp"
#include "theme.hpp"

#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace slate {
namespace {

using Offset = std::uint64_t;

constexpr int cell_pad_x = 10;
constexpr int min_col_width = 56;
constexpr int max_auto_col_width = 360;
constexpr int max_manual_col_width = 1600;
constexpr int resize_hit_radius = 5;

struct Rgba {
    double r = 0, g = 0, b = 0;
};

Rgba parse_hex(const std::string& hex) {
    if (hex.size() < 7 || hex[0] != '#') return {};
    const auto v = static_cast<unsigned>(g_ascii_strtoull(hex.c_str() + 1, nullptr, 16));
    return {((v >> 16) & 255) / 255., ((v >> 8) & 255) / 255., (v & 255) / 255.};
}

struct TableColors {
    Rgba background, surface, raised, text, muted, border, accent, selection, selection_text;
    explicit TableColors(const Palette& p)
        : background(parse_hex(p.background)),
          surface(parse_hex(p.surface)),
          raised(parse_hex(p.raised)),
          text(parse_hex(p.text)),
          muted(parse_hex(p.muted)),
          border(parse_hex(p.border)),
          accent(parse_hex(p.accent)),
          selection(parse_hex(p.selection)),
          selection_text(parse_hex(p.selection_text)) {}
};

inline void set_rgb(cairo_t* cr, const Rgba& c) {
    cairo_set_source_rgb(cr, c.r, c.g, c.b);
}

std::string format_count(Offset value) {
    std::string raw = std::to_string(value);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    const std::size_t n = raw.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0 && (n - i) % 3 == 0) out.push_back(',');
        out.push_back(raw[i]);
    }
    return out;
}

std::string hex_offset(Offset pos) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pos));
    return buf;
}

// Pre-resolved ASCII glyph & advance table extracted once from Pango's resolved font.
// Lets Cairo draw 95%+ of CSV cells in one batched cairo_show_glyphs() call without
// invoking HarfBuzz/Pango itemization per cell, while falling back to Pango for non-ASCII.
struct AsciiFont {
    cairo_scaled_font_t* scaled = nullptr;
    cairo_font_face_t* face = nullptr;
    cairo_matrix_t matrix{};
    cairo_font_options_t* options = nullptr;
    std::array<unsigned long, 95> glyph{};
    std::array<double, 95> advance{};
    unsigned long ellipsis_glyph = 0;
    double ellipsis_advance = 0;
    int height = 16;
    int baseline = 13;
    bool ready = false;

    AsciiFont() = default;
    AsciiFont(const AsciiFont&) = delete;
    AsciiFont& operator=(const AsciiFont&) = delete;
    ~AsciiFont() { reset(); }

    void reset() {
        if (scaled) { cairo_scaled_font_destroy(scaled); scaled = nullptr; }
        if (face) { cairo_font_face_destroy(face); face = nullptr; }
        if (options) { cairo_font_options_destroy(options); options = nullptr; }
        ready = false;
    }

    void build(PangoContext* ctx, const PangoFontDescription* desc) {
        reset();
        auto* layout = pango_layout_new(ctx);
        pango_layout_set_font_description(layout, desc);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
        pango_layout_set_auto_dir(layout, FALSE);
        pango_layout_set_text(layout, "0Ag", 3);
        int w = 0;
        pango_layout_get_pixel_size(layout, &w, &height);
        baseline = PANGO_PIXELS(pango_layout_get_baseline(layout));

        PangoFont* common_font = nullptr;
        bool ok = true;
        auto probe_char = [&](const char* utf8, int len, unsigned long& out_glyph, double& out_adv) -> bool {
            pango_layout_set_text(layout, utf8, len);
            auto* line = pango_layout_get_line_readonly(layout, 0);
            if (!line || !line->runs || line->runs->next) return false;
            auto* run = static_cast<PangoGlyphItem*>(line->runs->data);
            if (!run || !run->item || !run->item->analysis.font || !run->glyphs || run->glyphs->num_glyphs != 1)
                return false;
            PangoFont* font = run->item->analysis.font;
            if (!PANGO_IS_CAIRO_FONT(font)) return false;
            const PangoGlyphInfo& gi = run->glyphs->glyphs[0];
            if (gi.glyph & PANGO_GLYPH_UNKNOWN_FLAG) return false;
            auto* sf = pango_cairo_font_get_scaled_font(PANGO_CAIRO_FONT(font));
            if (!sf) return false;
            if (!common_font) {
                common_font = font;
                scaled = cairo_scaled_font_reference(sf);
                face = cairo_font_face_reference(cairo_scaled_font_get_font_face(sf));
                cairo_scaled_font_get_font_matrix(sf, &matrix);
                options = cairo_font_options_create();
                cairo_scaled_font_get_font_options(sf, options);
            } else if (cairo_scaled_font_get_font_face(sf) != face) {
                return false;
            }
            out_glyph = gi.glyph;
            out_adv = static_cast<double>(gi.geometry.width) / PANGO_SCALE;
            return true;
        };

        for (int c = 0x20; c < 0x7f; ++c) {
            char ch = static_cast<char>(c);
            if (!probe_char(&ch, 1, glyph[c - 0x20], advance[c - 0x20])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            static constexpr char ell[] = "\xe2\x80\xa6";
            if (!probe_char(ell, 3, ellipsis_glyph, ellipsis_advance)) {
                ellipsis_glyph = 0;
                ellipsis_advance = 3.0 * advance['.' - 0x20];
            }
        }
        g_object_unref(layout);
        if (!ok) reset();
        else ready = true;
    }

    void apply(cairo_t* cr, int scale_factor) const {
        if (scale_factor == 1 && scaled) {
            cairo_set_scaled_font(cr, scaled);
        } else {
            cairo_set_font_face(cr, face);
            cairo_set_font_matrix(cr, &matrix);
            if (options) cairo_set_font_options(cr, options);
        }
    }

    double measure_ascii(std::string_view s) const {
        double w = 0;
        for (char ch : s) {
            const int idx = static_cast<unsigned char>(ch) - 0x20;
            if (idx >= 0 && idx < 95) w += advance[idx];
        }
        return w;
    }

    // Append positioned glyphs for an ASCII string inside [left_x, left_x + max_w],
    // truncating with ellipsis if needed and aligning left or right.
    void append_ascii(std::string_view s, double left_x, double max_w, double base_y,
                      bool right_align, std::vector<cairo_glyph_t>& out) const {
        if (s.empty() || max_w <= 2.0) return;

        // First compute total width and prefix count that fits.
        double total_w = 0;
        bool clipped = false;
        for (char ch : s) {
            total_w += advance[static_cast<unsigned char>(ch) - 0x20];
            if (total_w > max_w) {
                clipped = true;
                break;
            }
        }

        double x = left_x;
        if (!clipped) {
            if (right_align) x = left_x + max_w - total_w;
            for (char ch : s) {
                const int idx = static_cast<unsigned char>(ch) - 0x20;
                if (ch != ' ') out.push_back({glyph[idx], x, base_y});
                x += advance[idx];
            }
            return;
        }

        const double budget = max_w - ellipsis_advance;
        if (budget <= 0) {
            if (ellipsis_glyph) out.push_back({ellipsis_glyph, left_x, base_y});
            return;
        }
        double used = 0;
        std::size_t fit = 0;
        for (; fit < s.size(); ++fit) {
            const double a = advance[static_cast<unsigned char>(s[fit]) - 0x20];
            if (used + a > budget) break;
            used += a;
        }
        if (right_align) x = left_x + std::max(0.0, max_w - (used + ellipsis_advance));
        for (std::size_t i = 0; i < fit; ++i) {
            const char ch = s[i];
            const int idx = static_cast<unsigned char>(ch) - 0x20;
            if (ch != ' ') out.push_back({glyph[idx], x, base_y});
            x += advance[idx];
        }
        if (ellipsis_glyph) {
            out.push_back({ellipsis_glyph, x, base_y});
        } else {
            const int dot = '.' - 0x20;
            for (int k = 0; k < 3; ++k) {
                out.push_back({glyph[dot], x, base_y});
                x += advance[dot];
            }
        }
    }
};

struct IndexJob {
    Document snapshot;
    CsvIndex initial;
    std::uint64_t revision;
    std::function<void(std::uint64_t, CsvIndex)> notify;
};

class IndexWorker : public std::enable_shared_from_this<IndexWorker> {
    std::mutex mutex_;
    std::optional<IndexJob> next_;
    std::atomic<std::uint64_t> generation_{0};
    bool running_ = false;

    void process() {
        for (;;) {
            std::optional<IndexJob> job;
            std::uint64_t gen = 0;
            {
                std::lock_guard lock(mutex_);
                if (!next_) { running_ = false; return; }
                job.swap(next_);
                gen = generation_.load();
            }
            auto cancelled = [&] { return generation_.load() != gen; };
            CsvIndex result = std::move(job->initial);
            bool ok = false;
            try {
                ok = csv_build_index(job->snapshot, result, cancelled);
            } catch (const std::exception&) {
                ok = false;
            }
            if (!ok || cancelled()) continue;

            struct Delivery {
                std::function<void(std::uint64_t, CsvIndex)> fn;
                std::uint64_t rev;
                CsvIndex index;
            };
            auto* payload = new Delivery{std::move(job->notify), job->revision, std::move(result)};
            g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
                auto* d = static_cast<Delivery*>(data);
                d->fn(d->rev, std::move(d->index));
                return G_SOURCE_REMOVE;
            }, payload, +[](gpointer data) {
                delete static_cast<Delivery*>(data);
            });
        }
    }

public:
    void cancel() {
        std::lock_guard lock(mutex_);
        ++generation_;
        next_.reset();
    }

    void submit(IndexJob job) {
        std::lock_guard lock(mutex_);
        ++generation_;
        next_ = std::move(job);
        if (!running_) {
            running_ = true;
            std::thread t([self = shared_from_this()] { self->process(); });
            t.detach();
        }
    }
};

} // namespace

struct CsvPreview::Impl {
    CsvPreview& owner;
    GtkWidget* root = gtk_grid_new();
    GtkWidget* area = gtk_drawing_area_new();
    GtkAdjustment* vertical = gtk_adjustment_new(0, 0, 1, 1, 1, 1);
    GtkAdjustment* horizontal = gtk_adjustment_new(0, 0, 1, 1, 1, 1);
    GtkWidget* vbar = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL, vertical);
    GtkWidget* hbar = gtk_scrollbar_new(GTK_ORIENTATION_HORIZONTAL, horizontal);
    GtkWidget* context_menu = nullptr;

    PangoFontDescription* cell_font_desc = pango_font_description_from_string("Sans 10.5");
    PangoFontDescription* header_font_desc = pango_font_description_from_string("Sans Bold 10.5");
    PangoFontDescription* gutter_font_desc = pango_font_description_from_string("Monospace 10");
    PangoLayout* scratch_layout = nullptr;
    AsciiFont cell_ascii;
    AsciiFont header_ascii;
    AsciiFont gutter_ascii;
    bool use_ascii_fast_path = true;

    Palette palette = default_palette(true);
    TableColors colors{palette};

    std::optional<Document> doc;
    CsvIndex index;
    std::vector<int> col_widths;
    std::vector<int> col_x; // size = col_widths.size() + 1 (prefix sums)
    std::vector<bool> col_user_resized;
    CsvRowBuffer visible;
    std::string error_message;

    // Viewport state
    int width = 1, height = 1;
    int row_height = 26, header_height = 28, gutter_width = 56;
    int mono_char_w = 8;
    Offset top_offset = 0;
    Offset top_row = 0;
    bool needs_rows = true;
    bool setting_scroll = false;
    bool destroyed = false;
    double wheel_y = 0;

    // Selection state (inclusive rectangular range in data coordinates)
    bool has_selection = false;
    Offset anchor_row = csv_unknown_row;
    Offset active_row = csv_unknown_row;
    Offset anchor_offset = 0;
    Offset active_offset = 0;
    std::uint32_t anchor_col = 0;
    std::uint32_t active_col = 0;
    bool selecting = false;
    bool header_selected = false;

    // Column resize drag state
    int resizing_col = -1;
    double resize_start_x = 0;
    int resize_start_width = 0;

    // Reusable per-frame drawing scratch buffers (zero steady-state allocs)
    std::vector<cairo_glyph_t> body_glyphs;
    std::vector<cairo_glyph_t> sel_glyphs;
    std::vector<cairo_glyph_t> header_glyphs;
    std::vector<cairo_glyph_t> gutter_glyphs;
    std::vector<cairo_glyph_t> gutter_active_glyphs;
    std::string display_scratch;

    std::shared_ptr<IndexWorker> worker = std::make_shared<IndexWorker>();
    std::shared_ptr<Impl*> receiver = std::make_shared<Impl*>(this);
    std::uint64_t revision = 0;
    Offset pending_source_offset = 0;

    explicit Impl(CsvPreview& owner) : owner(owner) {
        g_object_ref_sink(root);
        g_object_ref_sink(area);
        g_object_ref_sink(vbar);
        g_object_ref_sink(hbar);
        g_object_ref(vertical);
        g_object_ref(horizontal);

        gtk_widget_set_name(root, "csv-preview");
        gtk_widget_set_name(area, "csv-canvas");
        gtk_widget_set_hexpand(area, TRUE);
        gtk_widget_set_vexpand(area, TRUE);
        gtk_widget_set_can_focus(area, TRUE);
        gtk_widget_set_has_tooltip(area, TRUE);
        atk_object_set_name(gtk_widget_get_accessible(area), "CSV table");
        gtk_widget_set_no_show_all(vbar, TRUE);
        gtk_widget_set_no_show_all(hbar, TRUE);

        gtk_grid_attach(GTK_GRID(root), area, 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(root), vbar, 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(root), hbar, 0, 1, 1, 1);

        gtk_widget_add_events(area,
            GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
            GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK | GDK_FOCUS_CHANGE_MASK | GDK_KEY_PRESS_MASK);
        gtk_widget_show(area);

        body_glyphs.reserve(4096);
        sel_glyphs.reserve(256);
        header_glyphs.reserve(512);
        gutter_glyphs.reserve(256);
        gutter_active_glyphs.reserve(32);

        connect();
        measure_fonts();
    }

    ~Impl() {
        worker->cancel();
        *receiver = nullptr;
        if (context_menu) {
            gtk_widget_destroy(context_menu);
            g_object_unref(context_menu);
        }
        for (auto* obj : {G_OBJECT(root), G_OBJECT(area), G_OBJECT(vertical), G_OBJECT(horizontal)})
            g_signal_handlers_disconnect_by_data(obj, this);
        if (scratch_layout) g_object_unref(scratch_layout);
        pango_font_description_free(cell_font_desc);
        pango_font_description_free(header_font_desc);
        pango_font_description_free(gutter_font_desc);
        if (!destroyed) gtk_widget_destroy(root);
        for (auto* obj : {G_OBJECT(root), G_OBJECT(area), G_OBJECT(vbar), G_OBJECT(hbar),
                          G_OBJECT(vertical), G_OBJECT(horizontal)})
            g_object_unref(obj);
    }

    void connect() {
        g_signal_connect(root, "destroy", G_CALLBACK(+[](GtkWidget*, Impl* self) {
            self->destroyed = true;
            *self->receiver = nullptr;
            self->worker->cancel();
        }), this);
        g_signal_connect(area, "draw", G_CALLBACK(+[](GtkWidget*, cairo_t* cr, Impl* self) -> gboolean {
            self->draw(cr);
            return TRUE;
        }), this);
        g_signal_connect(area, "size-allocate", G_CALLBACK(+[](GtkWidget*, GtkAllocation* a, Impl* self) {
            if (self->width == a->width && self->height == a->height) return;
            self->width = std::max(1, a->width);
            self->height = std::max(1, a->height);
            self->needs_rows = true;
            self->sync_scrollbars();
        }), this);
        g_signal_connect(area, "realize", G_CALLBACK(+[](GtkWidget*, Impl* self) {
            self->measure_fonts();
        }), this);
        g_signal_connect(area, "screen-changed", G_CALLBACK(+[](GtkWidget*, GdkScreen*, Impl* self) {
            self->measure_fonts();
        }), this);
        g_signal_connect(area, "focus-in-event", G_CALLBACK(+[](GtkWidget* w, GdkEventFocus*, Impl*) -> gboolean {
            gtk_widget_queue_draw(w);
            return FALSE;
        }), this);
        g_signal_connect(area, "focus-out-event", G_CALLBACK(+[](GtkWidget* w, GdkEventFocus*, Impl* self) -> gboolean {
            self->selecting = false;
            self->resizing_col = -1;
            gtk_widget_queue_draw(w);
            return FALSE;
        }), this);
        g_signal_connect(area, "button-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventButton* e, Impl* self) -> gboolean {
            return self->on_press(e);
        }), this);
        g_signal_connect(area, "button-release-event", G_CALLBACK(+[](GtkWidget*, GdkEventButton* e, Impl* self) -> gboolean {
            return self->on_release(e);
        }), this);
        g_signal_connect(area, "motion-notify-event", G_CALLBACK(+[](GtkWidget*, GdkEventMotion* e, Impl* self) -> gboolean {
            return self->on_motion(e->x, e->y);
        }), this);
        g_signal_connect(area, "scroll-event", G_CALLBACK(+[](GtkWidget*, GdkEventScroll* e, Impl* self) -> gboolean {
            return self->on_scroll(e);
        }), this);
        g_signal_connect(area, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* e, Impl* self) -> gboolean {
            return self->on_key(e);
        }), this);
        g_signal_connect(area, "query-tooltip", G_CALLBACK(+[](GtkWidget*, gint x, gint y, gboolean keyboard_mode,
                                                               GtkTooltip* tooltip, Impl* self) -> gboolean {
            if (keyboard_mode) return FALSE;
            return self->on_tooltip(x, y, tooltip);
        }), this);
        g_signal_connect(vertical, "value-changed", G_CALLBACK(+[](GtkAdjustment* a, Impl* self) {
            if (self->setting_scroll || !self->doc) return;
            self->on_vscroll(gtk_adjustment_get_value(a));
        }), this);
        g_signal_connect(horizontal, "value-changed", G_CALLBACK(+[](GtkAdjustment*, Impl* self) {
            if (!self->setting_scroll) gtk_widget_queue_draw(self->area);
        }), this);
    }

    void measure_fonts() {
        auto* ctx = gtk_widget_get_pango_context(area);
        if (!ctx) return;
        if (scratch_layout) g_object_unref(scratch_layout);
        scratch_layout = pango_layout_new(ctx);
        pango_layout_set_single_paragraph_mode(scratch_layout, TRUE);
        pango_layout_set_auto_dir(scratch_layout, FALSE);
        pango_layout_set_ellipsize(scratch_layout, PANGO_ELLIPSIZE_END);

        cell_ascii.build(ctx, cell_font_desc);
        header_ascii.build(ctx, header_font_desc);
        gutter_ascii.build(ctx, gutter_font_desc);

        row_height = std::max(24, cell_ascii.height + 8);
        header_height = std::max(28, header_ascii.height + 10);
        mono_char_w = gutter_ascii.ready ? std::max(6, int(std::ceil(gutter_ascii.advance['0' - 0x20]))) : 8;
        needs_rows = true;
    }

    int page_rows() const {
        return std::max(1, (height - header_height) / row_height);
    }

    double scroll_x() const {
        return gtk_adjustment_get_value(horizontal);
    }

    int total_table_width() const {
        return col_x.empty() ? 0 : col_x.back();
    }

    void rebuild_col_x() {
        col_x.resize(col_widths.size() + 1);
        col_x[0] = 0;
        for (std::size_t i = 0; i < col_widths.size(); ++i) {
            col_x[i + 1] = col_x[i] + col_widths[i];
        }
    }

    int measure_text_width(std::string_view text, bool bold) {
        if (text.empty()) return 0;
        const auto& af = bold ? header_ascii : cell_ascii;
        bool all_ascii = true;
        for (char c : text) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u >= 0x7f) { all_ascii = false; break; }
        }
        if (all_ascii && af.ready) {
            return static_cast<int>(std::ceil(af.measure_ascii(text)));
        }
        if (!scratch_layout) return static_cast<int>(text.size() * 8);
        pango_layout_set_font_description(scratch_layout, bold ? header_font_desc : cell_font_desc);
        pango_layout_set_width(scratch_layout, -1);
        std::string_view show = text;
        if (csv_format_display_cell(text, all_ascii ? CsvCellNone : CsvCellNonAscii, display_scratch))
            show = display_scratch;
        pango_layout_set_text(scratch_layout, show.data(), static_cast<int>(show.size()));
        int w = 0;
        pango_layout_get_pixel_size(scratch_layout, &w, nullptr);
        return w;
    }

    void compute_initial_column_widths(const std::vector<std::string>& sample_widest) {
        const std::size_t ncols = index.columns.size();
        col_widths.assign(ncols, min_col_width);
        col_user_resized.assign(ncols, false);
        for (std::size_t c = 0; c < ncols; ++c) {
            int w = measure_text_width(index.columns[c].name, true);
            if (c < sample_widest.size() && !sample_widest[c].empty()) {
                w = std::max(w, measure_text_width(sample_widest[c], false));
            }
            col_widths[c] = std::clamp(w + 2 * cell_pad_x + 4, min_col_width, max_auto_col_width);
        }
        rebuild_col_x();
    }

    void ensure_columns(std::uint32_t count) {
        if (count <= col_widths.size()) return;
        const std::size_t old_n = col_widths.size();
        col_widths.resize(count, 120);
        col_user_resized.resize(count, false);
        if (index.columns.size() < count) {
            index.columns.resize(count);
            for (std::size_t c = old_n; c < count; ++c) {
                index.columns[c].name = "Column " + std::to_string(c + 1);
            }
        }
        rebuild_col_x();
    }

    void update_gutter_width() {
        std::size_t digits = 4;
        if (top_row != csv_unknown_row) {
            const Offset max_shown = std::max<Offset>(index.indexed_rows, top_row + visible.rows.size() + 1);
            digits = std::max<std::size_t>(3, std::to_string(max_shown).size());
        } else {
            const Offset sample = visible.rows.empty() ? top_offset : visible.rows.back().byte_start;
            digits = std::max<std::size_t>(6, hex_offset(sample).size());
        }
        gutter_width = std::max(52, static_cast<int>(digits) * mono_char_w + 20);
    }

    void sync_rows() {
        if (!needs_rows || !doc || !index.has_header) return;
        needs_rows = false;
        if (index.file_size <= index.data_offset) {
            visible.rows.clear();
            visible.cells.clear();
            update_gutter_width();
            sync_scrollbars();
            return;
        }
        const int want = page_rows() + 2;
        try {
            csv_read_rows(*doc, top_offset, static_cast<std::size_t>(want), top_row, visible);
        } catch (const std::exception& e) {
            error_message = e.what();
            visible.rows.clear();
        }
        std::uint32_t max_c = static_cast<std::uint32_t>(col_widths.size());
        for (const auto& r : visible.rows) max_c = std::max(max_c, r.cell_count);
        if (max_c > col_widths.size()) ensure_columns(max_c);
        update_gutter_width();
        sync_scrollbars();
    }

    // Cached scrollbar state to avoid redundant GObject configure churn per scroll step.
    double v_last_upper = -1, v_last_page = -1, v_last_lower = -1;
    double h_last_upper = -1, h_last_page = -1;
    bool v_last_vis = false, h_last_vis = false;

    void sync_scrollbars() {
        setting_scroll = true;
        const int vp_w = std::max(1, width - gutter_width);
        const int total_w = total_table_width();
        const double h_upper = std::max<double>(vp_w, total_w);
        const bool h_vis = total_w > vp_w;
        if (h_upper != h_last_upper || vp_w != h_last_page) {
            gtk_adjustment_configure(horizontal,
                std::clamp(scroll_x(), 0., std::max<double>(0, total_w - vp_w)),
                0, h_upper, 48, vp_w * 0.9, vp_w);
            h_last_upper = h_upper;
            h_last_page = vp_w;
        }
        if (h_vis != h_last_vis) {
            gtk_widget_set_visible(hbar, h_vis);
            h_last_vis = h_vis;
        }

        double v_val = 0, v_low = 0, v_up = 1, v_step = 1, v_pinc = 1, v_psize = 1;
        bool v_vis = false;
        if (!doc || !index.has_header || index.file_size <= index.data_offset) {
            // empty defaults
        } else if (index.complete) {
            const double rows_total = static_cast<double>(std::max<Offset>(1, index.indexed_rows));
            const double page = static_cast<double>(page_rows());
            v_val = top_row == csv_unknown_row ? 0.0 : static_cast<double>(top_row);
            v_low = 0;
            v_up = std::max(rows_total, page);
            v_step = 1.0;
            v_pinc = std::max(1.0, page - 1.0);
            v_psize = page;
            v_vis = index.indexed_rows > static_cast<Offset>(page_rows());
        } else {
            v_low = static_cast<double>(index.data_offset);
            v_up = static_cast<double>(std::max<Offset>(index.data_offset + 1, index.file_size));
            Offset span = 1;
            if (!visible.rows.empty()) {
                span = std::max<Offset>(1, visible.rows.back().byte_next - top_offset);
            }
            v_val = std::clamp(static_cast<double>(top_offset), v_low, v_up);
            v_step = std::max(1.0, static_cast<double>(span) / std::max<std::size_t>(1, visible.rows.size()));
            v_pinc = static_cast<double>(span);
            v_psize = static_cast<double>(span);
            v_vis = index.file_size > index.data_offset + span || top_offset > index.data_offset;
        }
        if (v_low != v_last_lower || v_up != v_last_upper || v_psize != v_last_page) {
            gtk_adjustment_configure(vertical, v_val, v_low, v_up, v_step, v_pinc, v_psize);
            v_last_lower = v_low;
            v_last_upper = v_up;
            v_last_page = v_psize;
        } else if (gtk_adjustment_get_value(vertical) != v_val) {
            gtk_adjustment_set_value(vertical, v_val);
        }
        if (v_vis != v_last_vis) {
            gtk_widget_set_visible(vbar, v_vis);
            v_last_vis = v_vis;
        }
        setting_scroll = false;
    }

    void notify_status() {
        if (owner.on_status_change) owner.on_status_change();
    }

    void jump_to_row(Offset target_row) {
        if (!doc || !index.has_header) return;
        if (index.indexed_rows == 0) {
            top_offset = index.data_offset;
            top_row = 0;
        } else {
            const Offset max_top = index.complete && index.indexed_rows > static_cast<Offset>(page_rows())
                ? index.indexed_rows - static_cast<Offset>(page_rows())
                : (index.complete ? 0 : index.indexed_rows - 1);
            target_row = std::min(target_row, max_top);
            // Fast path: if target_row is already inside our visible buffer, zero I/O!
            if (!visible.rows.empty() && top_row != csv_unknown_row &&
                target_row >= top_row && target_row < top_row + visible.rows.size()) {
                top_offset = visible.rows[static_cast<std::size_t>(target_row - top_row)].byte_start;
                top_row = target_row;
            } else {
                top_offset = csv_offset_for_row(*doc, index, target_row);
                top_row = target_row;
            }
        }
        needs_rows = true;
        gtk_widget_queue_draw(area);
        notify_status();
    }

    void jump_to_offset(Offset byte_offset) {
        if (!doc || !index.has_header) return;
        const auto loc = csv_locate_offset(*doc, index, byte_offset);
        top_offset = loc.row_offset;
        top_row = loc.data_row;
        needs_rows = true;
        gtk_widget_queue_draw(area);
        notify_status();
    }

    void step_vertical(std::int64_t delta) {
        if (!doc || !index.has_header || delta == 0) return;
        sync_rows();
        if (index.complete) {
            if (index.indexed_rows <= static_cast<Offset>(page_rows())) return;
            const Offset max_top = index.indexed_rows - static_cast<Offset>(page_rows());
            Offset next = top_row == csv_unknown_row ? 0 : top_row;
            if (delta < 0) next = (static_cast<Offset>(-delta) >= next) ? 0 : next - static_cast<Offset>(-delta);
            else next = std::min(max_top, next + static_cast<Offset>(delta));
            if (next == top_row) return;
            jump_to_row(next);
            return;
        }
        // Fast path for small forward step within already-parsed rows!
        if (delta > 0 && static_cast<std::size_t>(delta) < visible.rows.size()) {
            const auto& r = visible.rows[static_cast<std::size_t>(delta)];
            if (r.byte_start < index.file_size) {
                top_offset = r.byte_start;
                top_row = r.row_number;
                needs_rows = true;
                gtk_widget_queue_draw(area);
                notify_status();
                return;
            }
        }
        const auto loc = csv_step_rows(*doc, index, top_offset, top_row, delta);
        if (loc.row_offset == top_offset) return;
        top_offset = loc.row_offset;
        top_row = loc.data_row;
        needs_rows = true;
        gtk_widget_queue_draw(area);
        notify_status();
    }

    void on_vscroll(double value) {
        if (!doc || !index.has_header) return;
        if (index.complete) {
            const auto target = static_cast<Offset>(std::max<long long>(0, std::llround(value)));
            if (target != top_row) jump_to_row(target);
        } else {
            const auto target_off = static_cast<Offset>(std::clamp(value,
                static_cast<double>(index.data_offset),
                static_cast<double>(index.file_size > 0 ? index.file_size - 1 : 0)));
            jump_to_offset(target_off);
        }
    }

    // Column index at viewport X (in canvas coordinates), or -1.
    int col_at_x(double x) const {
        if (x < gutter_width || col_widths.empty()) return -1;
        const double content_x = x - gutter_width + scroll_x();
        if (content_x < 0 || content_x >= total_table_width()) return -1;
        auto it = std::upper_bound(col_x.begin() + 1, col_x.end(), static_cast<int>(content_x));
        if (it == col_x.end()) return static_cast<int>(col_widths.size()) - 1;
        return static_cast<int>(it - col_x.begin()) - 1;
    }

    // Column whose right divider is within `resize_hit_radius` of canvas X in the header.
    int divider_at_x(double x) const {
        if (x < gutter_width || col_widths.empty()) return -1;
        const double content_x = x - gutter_width + scroll_x();
        auto it = std::lower_bound(col_x.begin() + 1, col_x.end(), static_cast<int>(content_x) - resize_hit_radius);
        if (it != col_x.end() && std::abs(*it - content_x) <= resize_hit_radius) {
            return static_cast<int>(it - col_x.begin()) - 1;
        }
        return -1;
    }

    void autofit_column(std::size_t col) {
        if (col >= col_widths.size()) return;
        sync_rows();
        int widest = measure_text_width(index.columns[col].name, true);
        for (const auto& r : visible.rows) {
            if (col < r.cell_count) {
                widest = std::max(widest, measure_text_width(visible.cell_text(r, static_cast<std::uint32_t>(col)), false));
            }
        }
        col_widths[col] = std::clamp(widest + 2 * cell_pad_x + 4, min_col_width, max_manual_col_width);
        col_user_resized[col] = true;
        rebuild_col_x();
        sync_scrollbars();
        gtk_widget_queue_draw(area);
    }

    void set_cursor_name(const char* name) {
        auto* window = gtk_widget_get_window(area);
        if (!window) return;
        auto* cursor = name ? gdk_cursor_new_from_name(gtk_widget_get_display(area), name) : nullptr;
        gdk_window_set_cursor(window, cursor);
        if (cursor) g_object_unref(cursor);
    }

    void ensure_cell_visible(Offset row_num, Offset row_off, std::uint32_t col) {
        // Horizontal reveal
        if (col < col_widths.size()) {
            const double left = scroll_x();
            const double vp_w = std::max(1, width - gutter_width);
            const double cx0 = col_x[col];
            const double cx1 = col_x[col + 1];
            if (cx0 < left) gtk_adjustment_set_value(horizontal, cx0);
            else if (cx1 > left + vp_w) gtk_adjustment_set_value(horizontal, std::max(0.0, cx1 - vp_w));
        }
        // Vertical reveal
        sync_rows();
        const int pr = page_rows();
        if (row_num != csv_unknown_row && top_row != csv_unknown_row) {
            if (row_num < top_row) jump_to_row(row_num);
            else if (row_num >= top_row + static_cast<Offset>(pr)) {
                jump_to_row(row_num - static_cast<Offset>(pr) + 1);
            }
        } else if (row_off < top_offset || (!visible.rows.empty() && row_off >= visible.rows.back().byte_next)) {
            jump_to_offset(row_off);
        }
    }

    void show_context_menu(GdkEventButton* event) {
        if (!context_menu) {
            context_menu = gtk_menu_new();
            g_object_ref_sink(context_menu);
            gtk_menu_attach_to_widget(GTK_MENU(context_menu), area, nullptr);
            auto add = [&](const char* title, GCallback cb) {
                auto* item = gtk_menu_item_new_with_label(title);
                g_signal_connect(item, "activate", cb, this);
                gtk_menu_shell_append(GTK_MENU_SHELL(context_menu), item);
            };
            add("Copy", G_CALLBACK(+[](GtkWidget*, Impl* self) {
                try { self->copy_selection(); } catch (const std::exception&) {}
            }));
            add("Copy Row", G_CALLBACK(+[](GtkWidget*, Impl* self) {
                if (self->has_selection && !self->col_widths.empty()) {
                    self->anchor_col = 0;
                    self->active_col = static_cast<std::uint32_t>(self->col_widths.size() - 1);
                    self->anchor_row = self->active_row;
                    self->anchor_offset = self->active_offset;
                    gtk_widget_queue_draw(self->area);
                    try { self->copy_selection(); } catch (const std::exception&) {}
                }
            }));
            gtk_menu_shell_append(GTK_MENU_SHELL(context_menu), gtk_separator_menu_item_new());
            add("Select All", G_CALLBACK(+[](GtkWidget*, Impl* self) {
                self->select_all();
            }));
            gtk_widget_show_all(context_menu);
        }
        gtk_menu_popup_at_pointer(GTK_MENU(context_menu), reinterpret_cast<GdkEvent*>(event));
    }

    gboolean on_press(GdkEventButton* e) {
        gtk_widget_grab_focus(area);
        if (!doc || !index.has_header) return FALSE;
        sync_rows();
        const bool context = gdk_event_triggers_context_menu(reinterpret_cast<GdkEvent*>(e));
        if (context) {
            // If right-clicking outside current selection, select clicked cell first.
            if (e->y >= header_height && e->x >= gutter_width) {
                const int idx = static_cast<int>((e->y - header_height) / row_height);
                const int col = col_at_x(e->x);
                if (idx >= 0 && idx < static_cast<int>(visible.rows.size()) && col >= 0) {
                    const auto& row = visible.rows[static_cast<std::size_t>(idx)];
                    const bool inside = has_selection &&
                        is_cell_selected(row.row_number, row.byte_start, static_cast<std::uint32_t>(col));
                    if (!inside) {
                        has_selection = true;
                        header_selected = false;
                        anchor_row = active_row = row.row_number;
                        anchor_offset = active_offset = row.byte_start;
                        anchor_col = active_col = static_cast<std::uint32_t>(col);
                        gtk_widget_queue_draw(area);
                        notify_status();
                    }
                }
            }
            show_context_menu(e);
            return TRUE;
        }
        if (e->button != 1) return FALSE;

        // Header interactions: column resize or select column.
        if (e->y < header_height) {
            const int div = divider_at_x(e->x);
            if (div >= 0) {
                if (e->type == GDK_2BUTTON_PRESS) {
                    autofit_column(static_cast<std::size_t>(div));
                } else {
                    resizing_col = div;
                    resize_start_x = e->x;
                    resize_start_width = col_widths[static_cast<std::size_t>(div)];
                }
                return TRUE;
            }
            if (e->x < gutter_width) {
                select_all();
                return TRUE;
            }
            const int col = col_at_x(e->x);
            if (col >= 0 && !visible.rows.empty()) {
                has_selection = true;
                header_selected = true;
                anchor_col = active_col = static_cast<std::uint32_t>(col);
                if (index.complete && index.indexed_rows > 0) {
                    anchor_row = 0;
                    active_row = index.indexed_rows - 1;
                    anchor_offset = index.data_offset;
                    active_offset = visible.rows.back().byte_start;
                } else {
                    anchor_row = visible.rows.front().row_number;
                    active_row = visible.rows.back().row_number;
                    anchor_offset = visible.rows.front().byte_start;
                    active_offset = visible.rows.back().byte_start;
                }
                gtk_widget_queue_draw(area);
                notify_status();
            }
            return TRUE;
        }

        // Data area click (gutter selects full row; cell selects cell / extends with Shift).
        const int idx = static_cast<int>((e->y - header_height) / row_height);
        if (idx < 0 || idx >= static_cast<int>(visible.rows.size())) return TRUE;
        const auto& row = visible.rows[static_cast<std::size_t>(idx)];
        const bool shift = (e->state & GDK_SHIFT_MASK) != 0;

        if (e->x < gutter_width) {
            if (!col_widths.empty()) {
                has_selection = true;
                header_selected = false;
                if (!shift || anchor_row == csv_unknown_row) {
                    anchor_row = row.row_number;
                    anchor_offset = row.byte_start;
                }
                active_row = row.row_number;
                active_offset = row.byte_start;
                anchor_col = 0;
                active_col = static_cast<std::uint32_t>(col_widths.size() - 1);
                gtk_widget_queue_draw(area);
                notify_status();
            }
            return TRUE;
        }

        const int col = col_at_x(e->x);
        if (col < 0) return TRUE;
        has_selection = true;
        header_selected = false;
        if (!shift || !has_selection || (anchor_row == csv_unknown_row && row.row_number == csv_unknown_row)) {
            anchor_row = row.row_number;
            anchor_offset = row.byte_start;
            anchor_col = static_cast<std::uint32_t>(col);
        }
        active_row = row.row_number;
        active_offset = row.byte_start;
        active_col = static_cast<std::uint32_t>(col);
        selecting = true;
        gtk_widget_queue_draw(area);
        notify_status();
        return TRUE;
    }

    gboolean on_release(GdkEventButton* e) {
        if (e->button != 1) return FALSE;
        selecting = false;
        resizing_col = -1;
        return TRUE;
    }

    gboolean on_motion(double x, double y) {
        if (resizing_col >= 0) {
            const int delta = static_cast<int>(std::lround(x - resize_start_x));
            col_widths[static_cast<std::size_t>(resizing_col)] =
                std::clamp(resize_start_width + delta, min_col_width, max_manual_col_width);
            col_user_resized[static_cast<std::size_t>(resizing_col)] = true;
            rebuild_col_x();
            sync_scrollbars();
            gtk_widget_queue_draw(area);
            return TRUE;
        }
        if (selecting && !visible.rows.empty()) {
            const int idx = std::clamp(static_cast<int>((y - header_height) / row_height),
                                       0, static_cast<int>(visible.rows.size()) - 1);
            const int col = col_at_x(std::clamp(x, static_cast<double>(gutter_width), static_cast<double>(width - 1)));
            if (col >= 0) {
                const auto& row = visible.rows[static_cast<std::size_t>(idx)];
                if (active_offset != row.byte_start || active_col != static_cast<std::uint32_t>(col)) {
                    active_row = row.row_number;
                    active_offset = row.byte_start;
                    active_col = static_cast<std::uint32_t>(col);
                    gtk_widget_queue_draw(area);
                    notify_status();
                }
            }
            return TRUE;
        }
        if (y < header_height && divider_at_x(x) >= 0) set_cursor_name("col-resize");
        else set_cursor_name(nullptr);
        return FALSE;
    }

    gboolean on_scroll(GdkEventScroll* e) {
        double dx = 0, dy = 0;
        if (e->direction == GDK_SCROLL_SMOOTH) {
            gdk_event_get_scroll_deltas(reinterpret_cast<GdkEvent*>(e), &dx, &dy);
        } else if (e->direction == GDK_SCROLL_UP) dy = -1;
        else if (e->direction == GDK_SCROLL_DOWN) dy = 1;
        else if (e->direction == GDK_SCROLL_LEFT) dx = -1;
        else if (e->direction == GDK_SCROLL_RIGHT) dx = 1;

        if (e->state & GDK_SHIFT_MASK) { dx += dy; dy = 0; }
        if (dx != 0) {
            gtk_adjustment_set_value(horizontal, scroll_x() + dx * 48.0);
        }
        if (dy != 0) {
            wheel_y += dy * 3.0;
            const int steps = std::clamp(static_cast<int>(wheel_y), -page_rows() * 3, page_rows() * 3);
            if (steps != 0) {
                wheel_y -= static_cast<int>(wheel_y);
                step_vertical(steps);
            }
        }
        return TRUE;
    }

    gboolean on_key(GdkEventKey* e) {
        if (!doc || !index.has_header) return FALSE;
        const auto primary = gtk_widget_get_modifier_mask(area, GDK_MODIFIER_INTENT_PRIMARY_ACCELERATOR);
        const bool ctrl = (e->state & primary) == primary;
        const bool shift = (e->state & GDK_SHIFT_MASK) != 0;

        if (ctrl) {
            switch (gdk_keyval_to_lower(e->keyval)) {
            case GDK_KEY_c:
                try { copy_selection(); } catch (const std::exception&) {}
                return TRUE;
            case GDK_KEY_a:
                select_all();
                return TRUE;
            case GDK_KEY_Home:
                jump_to_row(0);
                gtk_adjustment_set_value(horizontal, 0);
                if (!col_widths.empty()) {
                    has_selection = true;
                    header_selected = false;
                    active_row = 0;
                    active_offset = index.data_offset;
                    active_col = 0;
                    if (!shift) { anchor_row = active_row; anchor_offset = active_offset; anchor_col = active_col; }
                    notify_status();
                }
                return TRUE;
            case GDK_KEY_End:
                if (index.complete && index.indexed_rows > 0) {
                    const Offset last = index.indexed_rows - 1;
                    jump_to_row(last > static_cast<Offset>(page_rows()) ? last - page_rows() + 1 : 0);
                    has_selection = true;
                    header_selected = false;
                    active_row = last;
                    active_offset = csv_offset_for_row(*doc, index, last);
                    active_col = col_widths.empty() ? 0 : static_cast<std::uint32_t>(col_widths.size() - 1);
                    if (!shift) { anchor_row = active_row; anchor_offset = active_offset; anchor_col = active_col; }
                    ensure_cell_visible(active_row, active_offset, active_col);
                    notify_status();
                } else if (index.file_size > index.data_offset) {
                    const auto end_loc = csv_locate_offset(*doc, index, index.file_size - 1);
                    const auto page_top = csv_step_rows(*doc, index, end_loc.row_offset, end_loc.data_row, 1 - page_rows());
                    top_offset = page_top.row_offset;
                    top_row = page_top.data_row;
                    needs_rows = true;
                    gtk_widget_queue_draw(area);
                    notify_status();
                }
                return TRUE;
            default:
                return FALSE;
            }
        }

        sync_rows();
        const int ncols = static_cast<int>(col_widths.size());
        auto move_cell = [&](std::int64_t drow, int dcol) {
            if (visible.rows.empty() || ncols == 0) return;
            if (!has_selection) {
                has_selection = true;
                header_selected = false;
                active_row = anchor_row = visible.rows.front().row_number;
                active_offset = anchor_offset = visible.rows.front().byte_start;
                active_col = anchor_col = 0;
            }
            if (dcol != 0) {
                const int nc = std::clamp(static_cast<int>(active_col) + dcol, 0, ncols - 1);
                active_col = static_cast<std::uint32_t>(nc);
            }
            if (drow != 0) {
                const auto loc = csv_step_rows(*doc, index, active_offset, active_row, drow);
                active_offset = loc.row_offset;
                active_row = loc.data_row;
            }
            if (!shift) {
                anchor_row = active_row;
                anchor_offset = active_offset;
                anchor_col = active_col;
            }
            header_selected = false;
            ensure_cell_visible(active_row, active_offset, active_col);
            gtk_widget_queue_draw(area);
            notify_status();
        };

        switch (e->keyval) {
        case GDK_KEY_Up: case GDK_KEY_KP_Up: move_cell(-1, 0); return TRUE;
        case GDK_KEY_Down: case GDK_KEY_KP_Down: move_cell(1, 0); return TRUE;
        case GDK_KEY_Left: case GDK_KEY_KP_Left: move_cell(0, -1); return TRUE;
        case GDK_KEY_Right: case GDK_KEY_KP_Right: move_cell(0, 1); return TRUE;
        case GDK_KEY_Tab: case GDK_KEY_KP_Tab: move_cell(0, 1); return TRUE;
        case GDK_KEY_ISO_Left_Tab: move_cell(0, -1); return TRUE;
        case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up: move_cell(-page_rows(), 0); return TRUE;
        case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: move_cell(page_rows(), 0); return TRUE;
        case GDK_KEY_Home: case GDK_KEY_KP_Home:
            if (has_selection) move_cell(0, -static_cast<int>(active_col));
            else gtk_adjustment_set_value(horizontal, 0);
            return TRUE;
        case GDK_KEY_End: case GDK_KEY_KP_End:
            if (has_selection && ncols > 0) move_cell(0, (ncols - 1) - static_cast<int>(active_col));
            return TRUE;
        default:
            return FALSE;
        }
    }

    gboolean on_tooltip(int x, int y, GtkTooltip* tooltip) {
        if (!doc || !index.has_header || x < gutter_width) return FALSE;
        sync_rows();
        const int col = col_at_x(x);
        if (col < 0 || static_cast<std::size_t>(col) >= col_widths.size()) return FALSE;
        const int avail = col_widths[static_cast<std::size_t>(col)] - 2 * cell_pad_x;

        std::string_view raw;
        bool bold = false;
        if (y < header_height) {
            raw = index.columns[static_cast<std::size_t>(col)].name;
            bold = true;
        } else {
            const int idx = (y - header_height) / row_height;
            if (idx < 0 || idx >= static_cast<int>(visible.rows.size())) return FALSE;
            raw = visible.cell_text(visible.rows[static_cast<std::size_t>(idx)], static_cast<std::uint32_t>(col));
        }
        if (raw.empty()) return FALSE;
        const bool multiline = raw.find('\n') != std::string_view::npos || raw.find('\r') != std::string_view::npos;
        if (!multiline && measure_text_width(raw, bold) <= avail) return FALSE;

        std::string tip;
        const std::size_t limit = std::min<std::size_t>(raw.size(), 1024);
        gchar* valid = g_utf8_make_valid(raw.data(), static_cast<gssize>(limit));
        tip.assign(valid);
        g_free(valid);
        if (raw.size() > limit) tip += "…";
        gtk_tooltip_set_text(tooltip, tip.c_str());
        return TRUE;
    }

    bool is_cell_selected(Offset row_num, Offset row_off, std::uint32_t col) const {
        if (!has_selection) return false;
        const auto c0 = std::min(anchor_col, active_col);
        const auto c1 = std::max(anchor_col, active_col);
        if (col < c0 || col > c1) return false;
        if (anchor_row != csv_unknown_row && active_row != csv_unknown_row && row_num != csv_unknown_row) {
            const auto r0 = std::min(anchor_row, active_row);
            const auto r1 = std::max(anchor_row, active_row);
            return row_num >= r0 && row_num <= r1;
        }
        const auto o0 = std::min(anchor_offset, active_offset);
        const auto o1 = std::max(anchor_offset, active_offset);
        return row_off >= o0 && row_off <= o1;
    }

    void draw_pango_cell(cairo_t* cr, std::string_view text, std::uint8_t flags,
                         double x, double w, double y, int cell_h, bool bold, bool right_align) {
        if (text.empty() || w <= 2 || !scratch_layout) return;
        std::string_view show = text;
        if (csv_format_display_cell(text, flags, display_scratch)) show = display_scratch;
        pango_layout_set_font_description(scratch_layout, bold ? header_font_desc : cell_font_desc);
        pango_layout_set_width(scratch_layout, static_cast<int>(w * PANGO_SCALE));
        pango_layout_set_alignment(scratch_layout, right_align ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_LEFT);
        pango_layout_set_text(scratch_layout, show.data(), static_cast<int>(show.size()));
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(scratch_layout, &tw, &th);
        const double top_y = y + std::max(0.0, (cell_h - th) * 0.5);
        cairo_save(cr);
        cairo_rectangle(cr, x, y, w, cell_h);
        cairo_clip(cr);
        cairo_move_to(cr, x, top_y);
        pango_cairo_show_layout(cr, scratch_layout);
        cairo_restore(cr);
    }

    void draw_body_band(cairo_t* cr, int scale_factor, int body_h, double sx,
                        int first_col, int last_col, std::size_t row_begin, std::size_t row_end,
                        bool draw_gutter = true) {
        const std::size_t nrows = visible.rows.size();
        const int table_right = std::min(width, gutter_width + total_table_width() - static_cast<int>(sx));
        const int y_start = static_cast<int>(row_begin) * row_height;
        const int y_stop = (row_end >= nrows) ? body_h : std::min(body_h, static_cast<int>(row_end) * row_height);
        if (y_stop <= y_start) return;

        cairo_save(cr);
        cairo_rectangle(cr, 0, y_start, width, y_stop - y_start);
        cairo_clip(cr);

        // Background for band
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        set_rgb(cr, colors.background);
        cairo_rectangle(cr, gutter_width, y_start, std::max(0, width - gutter_width), y_stop - y_start);
        cairo_fill(cr);

        const std::size_t clamped_end = std::min(row_end, nrows);
        const int rows_bottom = std::min(y_stop, static_cast<int>(clamped_end) * row_height);

        // 1. Zebra stripes
        if (table_right > gutter_width && row_begin < clamped_end) {
            set_rgb(cr, colors.surface);
            for (std::size_t i = row_begin; i < clamped_end; ++i) {
                const auto& r = visible.rows[i];
                const bool stripe = (r.row_number != csv_unknown_row) ? ((r.row_number & 1ULL) == 1ULL) : ((i & 1u) == 1u);
                if (!stripe) continue;
                const int y = static_cast<int>(i) * row_height;
                if (y >= y_stop) break;
                cairo_rectangle(cr, gutter_width, y, table_right - gutter_width, row_height);
            }
            cairo_fill(cr);
        }

        // 2. Selection fill
        if (has_selection && first_col < last_col && row_begin < clamped_end) {
            set_rgb(cr, colors.selection);
            for (std::size_t i = row_begin; i < clamped_end; ++i) {
                const int y = static_cast<int>(i) * row_height;
                if (y >= y_stop) break;
                const auto& r = visible.rows[i];
                for (int c = first_col; c < last_col; ++c) {
                    if (!is_cell_selected(r.row_number, r.byte_start, static_cast<std::uint32_t>(c))) continue;
                    const double cx = gutter_width + col_x[c] - sx;
                    const double cw = col_widths[c];
                    const double rx0 = std::max<double>(gutter_width, cx);
                    const double rx1 = std::min<double>(width, cx + cw);
                    if (rx1 > rx0) cairo_rectangle(cr, rx0, y, rx1 - rx0, row_height);
                }
            }
            cairo_fill(cr);
        }

        // 3. Body grid lines
        if (table_right > gutter_width && row_begin < clamped_end) {
            set_rgb(cr, colors.border);
            for (std::size_t i = row_begin; i < clamped_end; ++i) {
                const int y = static_cast<int>(i + 1) * row_height - 1;
                if (y >= y_stop) break;
                cairo_rectangle(cr, gutter_width, y, table_right - gutter_width, 1);
            }
            for (int c = first_col; c < last_col; ++c) {
                const double x = gutter_width + col_x[c + 1] - sx - 1;
                if (x >= gutter_width && x < width && rows_bottom > y_start) {
                    cairo_rectangle(cr, x, y_start, 1, rows_bottom - y_start);
                }
            }
            cairo_fill(cr);
        }

        // 4. Data cell text
        const bool fast_cell = use_ascii_fast_path && cell_ascii.ready;
        const double cell_base_off = std::floor((row_height - cell_ascii.height) * 0.5) + cell_ascii.baseline;
        body_glyphs.clear();
        sel_glyphs.clear();

        if (first_col < last_col && row_begin < clamped_end) {
            cairo_save(cr);
            cairo_rectangle(cr, gutter_width, y_start, std::max(0, width - gutter_width), y_stop - y_start);
            cairo_clip(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

            for (std::size_t i = row_begin; i < clamped_end; ++i) {
                const int y = static_cast<int>(i) * row_height;
                if (y >= y_stop) break;
                const auto& r = visible.rows[i];
                const double base_y = y + cell_base_off;
                for (int c = first_col; c < last_col; ++c) {
                    if (static_cast<std::uint32_t>(c) >= r.cell_count) continue;
                    const auto& cell = visible.cells[r.cell_begin + static_cast<std::uint32_t>(c)];
                    if (cell.length == 0) continue;
                    const std::string_view txt = visible.text(cell);
                    const double cx = gutter_width + col_x[c] - sx + cell_pad_x;
                    const double cw = col_widths[c] - 2 * cell_pad_x;
                    if (cw <= 2) continue;
                    const bool right = index.columns[static_cast<std::size_t>(c)].numeric;
                    const bool sel = has_selection && is_cell_selected(r.row_number, r.byte_start, static_cast<std::uint32_t>(c));

                    if (fast_cell && (cell.flags & CsvCellNonAscii) == 0 && txt.size() <= 512) {
                        cell_ascii.append_ascii(txt, cx, cw, base_y, right, sel ? sel_glyphs : body_glyphs);
                    } else {
                        set_rgb(cr, sel ? colors.selection_text : colors.text);
                        draw_pango_cell(cr, txt, cell.flags, cx, cw, y, row_height, false, right);
                    }
                }
            }

            if (!body_glyphs.empty()) {
                cell_ascii.apply(cr, scale_factor);
                set_rgb(cr, colors.text);
                cairo_show_glyphs(cr, body_glyphs.data(), static_cast<int>(body_glyphs.size()));
            }
            if (!sel_glyphs.empty()) {
                cell_ascii.apply(cr, scale_factor);
                set_rgb(cr, colors.selection_text);
                cairo_show_glyphs(cr, sel_glyphs.data(), static_cast<int>(sel_glyphs.size()));
            }

            if (has_selection && static_cast<int>(active_col) >= first_col && static_cast<int>(active_col) < last_col) {
                for (std::size_t i = row_begin; i < clamped_end; ++i) {
                    const auto& r = visible.rows[i];
                    if (r.byte_start != active_offset) continue;
                    const int y = static_cast<int>(i) * row_height;
                    const double cx = gutter_width + col_x[active_col] - sx;
                    const double cw = col_widths[active_col];
                    set_rgb(cr, colors.accent);
                    cairo_rectangle(cr, cx, y, cw, 2);
                    cairo_rectangle(cr, cx, y + row_height - 2, cw, 2);
                    cairo_rectangle(cr, cx, y, 2, row_height);
                    cairo_rectangle(cr, cx + cw - 2, y, 2, row_height);
                    cairo_fill(cr);
                    break;
                }
            }
            cairo_restore(cr);
        }

        // 5. Sticky row-number gutter for band
        if (!draw_gutter) {
            cairo_restore(cr);
            return;
        }
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        set_rgb(cr, colors.surface);
        cairo_rectangle(cr, 0, y_start, gutter_width, y_stop - y_start);
        cairo_fill(cr);
        set_rgb(cr, colors.border);
        cairo_rectangle(cr, gutter_width - 1, y_start, 1, y_stop - y_start);
        for (std::size_t i = row_begin; i < clamped_end; ++i) {
            const int y = static_cast<int>(i + 1) * row_height - 1;
            if (y >= y_stop) break;
            cairo_rectangle(cr, 0, y, gutter_width, 1);
        }
        cairo_fill(cr);

        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        gutter_glyphs.clear();
        gutter_active_glyphs.clear();
        const bool fast_gutter = use_ascii_fast_path && gutter_ascii.ready;
        const double gutter_base_off = std::floor((row_height - gutter_ascii.height) * 0.5) + gutter_ascii.baseline;
        char num_buf[32];
        for (std::size_t i = row_begin; i < clamped_end; ++i) {
            const int y = static_cast<int>(i) * row_height;
            if (y >= y_stop) break;
            const auto& r = visible.rows[i];
            int nlen = 0;
            if (r.row_number != csv_unknown_row) {
                nlen = std::snprintf(num_buf, sizeof(num_buf), "%llu",
                                     static_cast<unsigned long long>(r.row_number + 1));
            } else {
                nlen = std::snprintf(num_buf, sizeof(num_buf), "0x%llx",
                                     static_cast<unsigned long long>(r.byte_start));
            }
            const bool active_r = has_selection && r.byte_start == active_offset;
            const std::string_view label(num_buf, static_cast<std::size_t>(std::max(0, nlen)));
            if (fast_gutter) {
                gutter_ascii.append_ascii(label, 6, gutter_width - 14, y + gutter_base_off, true,
                                          active_r ? gutter_active_glyphs : gutter_glyphs);
            } else if (scratch_layout) {
                set_rgb(cr, active_r ? colors.text : colors.muted);
                pango_layout_set_font_description(scratch_layout, gutter_font_desc);
                pango_layout_set_width(scratch_layout, std::max(1, gutter_width - 14) * PANGO_SCALE);
                pango_layout_set_alignment(scratch_layout, PANGO_ALIGN_RIGHT);
                pango_layout_set_text(scratch_layout, label.data(), static_cast<int>(label.size()));
                int tw = 0, th = 0;
                pango_layout_get_pixel_size(scratch_layout, &tw, &th);
                cairo_move_to(cr, 6, y + (row_height - th) * 0.5);
                pango_cairo_show_layout(cr, scratch_layout);
            }
        }
        if (!gutter_glyphs.empty()) {
            gutter_ascii.apply(cr, scale_factor);
            set_rgb(cr, colors.muted);
            cairo_show_glyphs(cr, gutter_glyphs.data(), static_cast<int>(gutter_glyphs.size()));
        }
        if (!gutter_active_glyphs.empty()) {
            gutter_ascii.apply(cr, scale_factor);
            set_rgb(cr, colors.text);
            cairo_show_glyphs(cr, gutter_active_glyphs.data(), static_cast<int>(gutter_active_glyphs.size()));
        }

        cairo_restore(cr);
    }

    void draw_header_band(cairo_t* cr, int scale_factor, double sx, int first_col, int last_col) {
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        set_rgb(cr, colors.raised);
        cairo_rectangle(cr, 0, 0, width, header_height);
        cairo_fill(cr);
        set_rgb(cr, colors.border);
        cairo_rectangle(cr, 0, header_height - 1, width, 1);
        cairo_rectangle(cr, gutter_width - 1, 0, 1, header_height);
        for (int c = first_col; c < last_col; ++c) {
            const double x = gutter_width + col_x[c + 1] - sx - 1;
            if (x >= gutter_width && x < width) {
                cairo_rectangle(cr, x, 0, 1, header_height);
            }
        }
        cairo_fill(cr);

        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        const bool fast_gutter = use_ascii_fast_path && gutter_ascii.ready;
        const bool fast_header = use_ascii_fast_path && header_ascii.ready;
        const double header_base_off = std::floor((header_height - header_ascii.height) * 0.5) + header_ascii.baseline;
        if (fast_gutter) {
            gutter_glyphs.clear();
            gutter_ascii.append_ascii("#", 6, gutter_width - 14,
                                      std::floor((header_height - gutter_ascii.height) * 0.5) + gutter_ascii.baseline,
                                      true, gutter_glyphs);
            gutter_ascii.apply(cr, scale_factor);
            set_rgb(cr, colors.muted);
            cairo_show_glyphs(cr, gutter_glyphs.data(), static_cast<int>(gutter_glyphs.size()));
        }

        header_glyphs.clear();
        cairo_save(cr);
        cairo_rectangle(cr, gutter_width, 0, std::max(0, width - gutter_width), header_height);
        cairo_clip(cr);
        for (int c = first_col; c < last_col; ++c) {
            const std::string_view title = index.columns[static_cast<std::size_t>(c)].name;
            if (title.empty()) continue;
            const double cx = gutter_width + col_x[c] - sx + cell_pad_x;
            const double cw = col_widths[c] - 2 * cell_pad_x;
            if (cw <= 2) continue;
            const bool right = index.columns[static_cast<std::size_t>(c)].numeric;
            bool pure_ascii = title.size() <= 512;
            if (pure_ascii) {
                for (char ch : title) {
                    const unsigned char u = static_cast<unsigned char>(ch);
                    if (u < 0x20 || u >= 0x7f) { pure_ascii = false; break; }
                }
            }
            if (fast_header && pure_ascii) {
                header_ascii.append_ascii(title, cx, cw, header_base_off, right, header_glyphs);
            } else {
                set_rgb(cr, colors.text);
                draw_pango_cell(cr, title, pure_ascii ? CsvCellNone : CsvCellNonAscii,
                                cx, cw, 0, header_height, true, right);
            }
        }
        if (!header_glyphs.empty()) {
            header_ascii.apply(cr, scale_factor);
            set_rgb(cr, colors.text);
            cairo_show_glyphs(cr, header_glyphs.data(), static_cast<int>(header_glyphs.size()));
        }
        cairo_restore(cr);
    }

    void draw(cairo_t* cr) {
        const int scale_factor = std::max(1, gtk_widget_get_scale_factor(area));
        if (!error_message.empty() || !doc || !index.has_header) {
            set_rgb(cr, colors.background);
            cairo_paint(cr);
            const char* msg = !error_message.empty() ? error_message.c_str()
                                                     : "Empty CSV file";
            if (scratch_layout) {
                pango_layout_set_font_description(scratch_layout, cell_font_desc);
                pango_layout_set_width(scratch_layout, std::max(100, width - 48) * PANGO_SCALE);
                pango_layout_set_alignment(scratch_layout, PANGO_ALIGN_CENTER);
                pango_layout_set_text(scratch_layout, msg, -1);
                int tw = 0, th = 0;
                pango_layout_get_pixel_size(scratch_layout, &tw, &th);
                set_rgb(cr, colors.muted);
                cairo_move_to(cr, (width - std::max(100, width - 48)) * 0.5, (height - th) * 0.5);
                pango_cairo_show_layout(cr, scratch_layout);
            }
            return;
        }

        sync_rows();

        // Respect GTK's dirty clip rectangle to skip off-damage rows and columns cleanly.
        double clip_x1 = 0, clip_y1 = 0, clip_x2 = width, clip_y2 = height;
        cairo_clip_extents(cr, &clip_x1, &clip_y1, &clip_x2, &clip_y2);

        const double sx = scroll_x();
        const int ncols = static_cast<int>(col_widths.size());
        int first_col = 0, last_col = ncols;
        if (ncols > 0) {
            const int vis_left = static_cast<int>(sx) + std::max(0, static_cast<int>(std::floor(clip_x1)) - gutter_width);
            const int vis_right = static_cast<int>(sx) + std::max(1, static_cast<int>(std::ceil(clip_x2)) - gutter_width);
            auto it_begin = std::upper_bound(col_x.begin() + 1, col_x.end(), vis_left);
            first_col = std::clamp(static_cast<int>(it_begin - col_x.begin()) - 1, 0, ncols);
            auto it_end = std::lower_bound(col_x.begin() + first_col, col_x.end(), vis_right);
            last_col = std::clamp(static_cast<int>(it_end - col_x.begin()), first_col, ncols);
        }

        const int body_h = std::max(0, height - header_height);
        if (clip_y2 > header_height && body_h > 0) {
            const std::size_t r_begin = clip_y1 <= header_height
                ? 0
                : static_cast<std::size_t>(std::max(0, static_cast<int>(clip_y1 - header_height) / row_height));
            const std::size_t r_end = std::min(visible.rows.size(),
                static_cast<std::size_t>(std::max(0, static_cast<int>(std::ceil(clip_y2 - header_height)) + row_height - 1) / row_height));
            cairo_save(cr);
            cairo_translate(cr, 0, header_height);
            draw_body_band(cr, scale_factor, body_h, sx, first_col, last_col,
                           r_begin, r_end >= visible.rows.size() ? visible.rows.size() : r_end,
                           clip_x1 < gutter_width);
            cairo_restore(cr);
        }

        if (clip_y1 < header_height) {
            draw_header_band(cr, scale_factor, sx, first_col, last_col);
        }
    }

    void copy_selection() const {
        if (!doc || !index.has_header || !has_selection) return;
        const auto c0 = std::min(anchor_col, active_col);
        const auto c1 = std::max(anchor_col, active_col);
        Offset start_off = 0;
        Offset row_count = 1;
        if (anchor_row != csv_unknown_row && active_row != csv_unknown_row) {
            const Offset r0 = std::min(anchor_row, active_row);
            const Offset r1 = std::max(anchor_row, active_row);
            start_off = csv_offset_for_row(*doc, index, r0);
            row_count = (r1 - r0) + 1;
        } else {
            start_off = std::min(anchor_offset, active_offset);
            const Offset end_off = std::max(anchor_offset, active_offset);
            if (end_off == start_off) {
                row_count = 1;
            } else {
                // Count rows in visible buffer between start_off and end_off.
                row_count = 0;
                for (const auto& r : visible.rows) {
                    if (r.byte_start >= start_off && r.byte_start <= end_off) ++row_count;
                }
                row_count = std::max<Offset>(1, row_count);
            }
        }
        const std::string tsv = csv_extract_tsv(*doc, index, start_off, row_count, c0, c1, header_selected);
        auto* clipboard = gtk_widget_get_clipboard(area, GDK_SELECTION_CLIPBOARD);
        gtk_clipboard_set_text(clipboard, tsv.data(), static_cast<int>(tsv.size()));
    }

    void select_all() {
        if (!doc || !index.has_header || col_widths.empty()) return;
        sync_rows();
        if (visible.rows.empty()) return;
        has_selection = true;
        header_selected = true;
        anchor_col = 0;
        active_col = static_cast<std::uint32_t>(col_widths.size() - 1);
        if (index.complete && index.indexed_rows > 0) {
            anchor_row = 0;
            active_row = index.indexed_rows - 1;
            anchor_offset = index.data_offset;
            active_offset = csv_offset_for_row(*doc, index, active_row);
        } else {
            anchor_row = visible.rows.front().row_number;
            active_row = visible.rows.back().row_number;
            anchor_offset = visible.rows.front().byte_start;
            active_offset = visible.rows.back().byte_start;
        }
        gtk_widget_queue_draw(area);
        notify_status();
    }

    void show(Document snapshot, Offset source_offset) {
        worker->cancel();
        ++revision;
        g_object_set_data(G_OBJECT(root), "csv-ready", nullptr);
        error_message.clear();
        visible.clear();
        has_selection = false;
        header_selected = false;
        selecting = false;
        resizing_col = -1;
        pending_source_offset = source_offset;

        doc.emplace(std::move(snapshot));
        std::vector<std::string> sample_widest;
        try {
            index = csv_probe(*doc, &sample_widest);
        } catch (const std::exception& e) {
            error_message = e.what();
            index = {};
            col_widths.clear();
            col_x.clear();
            g_object_set_data(G_OBJECT(root), "csv-ready", GINT_TO_POINTER(1));
            gtk_widget_queue_draw(area);
            notify_status();
            return;
        }

        compute_initial_column_widths(sample_widest);
        gtk_adjustment_set_value(horizontal, 0);

        // Immediately jump to source_offset (exact if already indexed, else O(1) locate).
        const auto loc = csv_locate_offset(*doc, index, source_offset);
        top_offset = loc.row_offset;
        top_row = loc.data_row;
        needs_rows = true;
        sync_rows();
        gtk_widget_queue_draw(area);

        if (index.complete) {
            g_object_set_data(G_OBJECT(root), "csv-ready", GINT_TO_POINTER(1));
            notify_status();
            return;
        }

        notify_status();
        const auto rev = revision;
        auto token = receiver;
        worker->submit(IndexJob{doc->snapshot(), index, rev, [token](std::uint64_t done_rev, CsvIndex finished) {
            auto* self = *token;
            if (!self || self->destroyed || self->revision != done_rev) return;
            // Preserve any user-widened columns or newly discovered extra columns.
            const auto old_cols = std::move(self->index.columns);
            self->index = std::move(finished);
            if (old_cols.size() > self->index.columns.size()) {
                const auto n = self->index.columns.size();
                self->index.columns.resize(old_cols.size());
                for (std::size_t c = n; c < old_cols.size(); ++c) self->index.columns[c] = old_cols[c];
            }
            // Refresh current top_row if it now lies in the indexed region.
            if (self->doc && self->top_row == csv_unknown_row && self->top_offset < self->index.indexed_bytes) {
                const auto loc = csv_locate_offset(*self->doc, self->index, self->top_offset);
                self->top_offset = loc.row_offset;
                self->top_row = loc.data_row;
                self->needs_rows = true;
            }
            self->sync_rows();
            g_object_set_data(G_OBJECT(self->root), "csv-ready", GINT_TO_POINTER(1));
            gtk_widget_queue_draw(self->area);
            self->notify_status();
        }});
    }

    void clear() {
        worker->cancel();
        ++revision;
        g_object_set_data(G_OBJECT(root), "csv-ready", nullptr);
        doc.reset();
        index = {};
        std::vector<int>().swap(col_widths);
        std::vector<int>().swap(col_x);
        std::vector<bool>().swap(col_user_resized);
        visible.clear();
        std::string().swap(visible.raw);
        std::string().swap(visible.arena);
        std::vector<CsvCell>().swap(visible.cells);
        std::vector<CsvRow>().swap(visible.rows);
        error_message.clear();
        has_selection = false;
        selecting = false;
        resizing_col = -1;
        if (!destroyed) {
            sync_scrollbars();
            gtk_widget_queue_draw(area);
        }
#ifdef __GLIBC__
        malloc_trim(0);
#endif
    }

    std::string status_summary() const {
        if (!doc || !index.has_header) return {};
        std::string out;
        if (has_selection) {
            if (active_row != csv_unknown_row) {
                out += "Row " + format_count(active_row + 1);
            } else {
                out += hex_offset(active_offset);
            }
            if (active_col < index.columns.size()) {
                out += ", Col " + std::to_string(active_col + 1);
            }
            out += "   ·   ";
        }
        if (index.complete) {
            out += format_count(index.indexed_rows) + (index.indexed_rows == 1 ? " row" : " rows");
        } else {
            out += format_count(index.indexed_rows) + "+ rows";
        }
        out += " × " + format_count(index.columns.size()) + (index.columns.size() == 1 ? " col" : " cols");
        return out;
    }
};

CsvPreview::CsvPreview() : impl_(std::make_unique<Impl>(*this)) {}
CsvPreview::~CsvPreview() = default;
GtkWidget* CsvPreview::widget() const { return impl_->root; }
void CsvPreview::set_palette(const Palette& palette) {
    if (impl_->destroyed || impl_->palette == palette) return;
    impl_->palette = palette;
    impl_->colors = TableColors(palette);
    gtk_widget_queue_draw(impl_->area);
}
void CsvPreview::show(Document snapshot, Offset source_offset) {
    if (!impl_->destroyed) impl_->show(std::move(snapshot), source_offset);
}
void CsvPreview::clear() { impl_->clear(); }
void CsvPreview::focus() {
    if (!impl_->destroyed) gtk_widget_grab_focus(impl_->area);
}
void CsvPreview::copy() const { impl_->copy_selection(); }
void CsvPreview::select_all() { impl_->select_all(); }
std::string CsvPreview::status_summary() const { return impl_->status_summary(); }
void CsvPreview::set_ascii_fast_path(bool enabled) { impl_->use_ascii_fast_path = enabled; }
void CsvPreview::scroll_to_row(Offset data_row) { impl_->jump_to_row(data_row); }
void CsvPreview::scroll_to_offset(Offset byte_offset) { impl_->jump_to_offset(byte_offset); }
void CsvPreview::scroll_horizontal(double x) { gtk_adjustment_set_value(impl_->horizontal, x); }

} // namespace slate
