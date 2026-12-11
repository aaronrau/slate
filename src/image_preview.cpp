#include "image_preview.hpp"
#include "image_decoder.hpp"
#include "theme.hpp"

#include <pango/pangocairo.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>

namespace slate {
namespace {

constexpr double zoom_step = 1.25;
constexpr double max_zoom = 16.0;
constexpr double fit_margin = 24.0;
constexpr int overview_max_dim = 2048;

struct Rgba {
    double r = 0, g = 0, b = 0;
};

Rgba parse_hex(const std::string& hex) {
    if (hex.size() < 7 || hex[0] != '#') return {};
    const auto v = static_cast<unsigned>(g_ascii_strtoull(hex.c_str() + 1, nullptr, 16));
    return {((v >> 16) & 255) / 255., ((v >> 8) & 255) / 255., (v & 255) / 255.};
}

const char* format_name(ImageFormat fmt) {
    switch (fmt) {
    case ImageFormat::Jpeg: return "JPEG";
    case ImageFormat::Png: return "PNG";
    default: return "Image";
    }
}

struct OverviewJob {
    Document snapshot;
    int max_w;
    int max_h;
    std::uint64_t revision;
    std::function<void(std::uint64_t, ImageInfo, DecodedImage, std::string)> notify;
};

struct TileJob {
    Document snapshot;
    ImageInfo info;
    int src_x, src_y, src_w, src_h;
    int max_w, max_h;
    std::uint64_t revision;
    std::function<void(std::uint64_t, DecodedImage)> notify;
};

class ImageWorker : public std::enable_shared_from_this<ImageWorker> {
    using Job = std::variant<OverviewJob, TileJob>;
    std::mutex mutex_;
    std::optional<Job> next_;
    std::atomic<std::uint64_t> generation_{0};
    bool running_ = false;

    static void dispatch_main(std::function<void()> fn) {
        auto* task = new std::function<void()>(std::move(fn));
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, +[](gpointer data) -> gboolean {
            (*static_cast<std::function<void()>*>(data))();
            return G_SOURCE_REMOVE;
        }, task, +[](gpointer data) {
            delete static_cast<std::function<void()>*>(data);
        });
    }

    void process() {
        for (;;) {
            std::optional<Job> job;
            std::uint64_t gen = 0;
            {
                std::lock_guard lock(mutex_);
                if (!next_) { running_ = false; return; }
                job.swap(next_);
                gen = generation_.load();
            }
            auto cancelled = [&] { return generation_.load() != gen; };

            if (auto* ov = std::get_if<OverviewJob>(&*job)) {
                ImageInfo info;
                DecodedImage decoded;
                std::string err;
                if (probe_image(ov->snapshot, info, err)) {
                    if (!cancelled()) {
                        decode_image_overview(ov->snapshot, info, ov->max_w, ov->max_h, cancelled, decoded, err);
                    }
                }
                if (cancelled()) continue;
                dispatch_main([cb = std::move(ov->notify), rev = ov->revision,
                               info = std::move(info), decoded = std::move(decoded),
                               err = std::move(err)]() mutable {
                    cb(rev, std::move(info), std::move(decoded), std::move(err));
                });
            } else if (auto* tj = std::get_if<TileJob>(&*job)) {
                DecodedImage decoded;
                std::string err;
                const bool ok = decode_image_region(tj->snapshot, tj->info,
                                                    tj->src_x, tj->src_y, tj->src_w, tj->src_h,
                                                    tj->max_w, tj->max_h, cancelled, decoded, err);
                if (!ok || cancelled()) continue;
                dispatch_main([cb = std::move(tj->notify), rev = tj->revision,
                               decoded = std::move(decoded)]() mutable {
                    cb(rev, std::move(decoded));
                });
            }
        }
    }

public:
    void cancel() {
        std::lock_guard lock(mutex_);
        ++generation_;
        next_.reset();
    }

    void submit(Job job) {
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

struct ImagePreview::Impl {
    ImagePreview& owner;
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* zoom_out_btn = nullptr;
    GtkWidget* zoom_in_btn = nullptr;
    GtkWidget* fit_btn = nullptr;
    GtkWidget* reset_btn = nullptr;
    GtkWidget* meta_label = gtk_label_new("");
    GtkWidget* canvas = gtk_drawing_area_new();
    GtkGesture* drag = nullptr;

    Palette palette = default_palette(true);
    Rgba bg_color = parse_hex(palette.background);
    Rgba muted_color = parse_hex(palette.muted);
    Rgba border_color = parse_hex(palette.border);
    cairo_pattern_t* checker = nullptr;

    std::optional<Document> doc;
    ImageInfo info;
    std::optional<DecodedImage> overview;
    std::optional<DecodedImage> tile;
    std::string error_message;
    bool loading = false;
    bool destroyed = false;

    int vp_w = 1, vp_h = 1;
    double zoom = 1.0;
    double pan_x = 0.0, pan_y = 0.0;
    double drag_pan_x = 0.0, drag_pan_y = 0.0;
    bool auto_fit = true;  // initial fit-or-100% (never upscales small images)
    bool force_fit = false; // explicit Fit button (scales up small images too)
    bool dragging = false;
    guint tile_timer = 0;

    std::shared_ptr<ImageWorker> worker = std::make_shared<ImageWorker>();
    std::shared_ptr<Impl*> receiver = std::make_shared<Impl*>(this);
    std::uint64_t revision = 0;

    explicit Impl(ImagePreview& owner) : owner(owner) {
        g_object_ref_sink(box);
        gtk_widget_set_name(box, "image-preview");
        gtk_widget_set_name(bar, "image-toolbar");
        gtk_container_set_border_width(GTK_CONTAINER(bar), 4);
        gtk_box_pack_start(GTK_BOX(box), bar, FALSE, FALSE, 0);

        auto* tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(tools), GTK_STYLE_CLASS_LINKED);
        gtk_box_pack_start(GTK_BOX(bar), tools, FALSE, FALSE, 4);

        auto make_btn = [&](const char* text, const char* name, const char* hint, GCallback cb) {
            auto* b = gtk_button_new_with_label(text);
            gtk_widget_set_name(b, name);
            gtk_widget_set_tooltip_text(b, hint);
            atk_object_set_name(gtk_widget_get_accessible(b), hint);
            gtk_box_pack_start(GTK_BOX(tools), b, FALSE, FALSE, 0);
            g_signal_connect(b, "clicked", cb, this);
            return b;
        };
        zoom_out_btn = make_btn("−", "image-zoom-out", "Zoom out (-)", G_CALLBACK(+[](GtkButton*, Impl* s) {
            s->zoom_by(1.0 / zoom_step);
        }));
        zoom_in_btn = make_btn("+", "image-zoom-in", "Zoom in (+)", G_CALLBACK(+[](GtkButton*, Impl* s) {
            s->zoom_by(zoom_step);
        }));
        fit_btn = make_btn("Fit", "image-fit", "Fit to window (F)", G_CALLBACK(+[](GtkButton*, Impl* s) {
            s->set_fit(true);
        }));
        reset_btn = make_btn("100%", "image-reset", "Actual size (0)", G_CALLBACK(+[](GtkButton*, Impl* s) {
            s->set_actual_size();
        }));
        gtk_widget_set_size_request(reset_btn, 62, -1);

        gtk_widget_set_name(meta_label, "image-meta");
        gtk_label_set_xalign(GTK_LABEL(meta_label), 1.0);
        gtk_label_set_ellipsize(GTK_LABEL(meta_label), PANGO_ELLIPSIZE_END);
        gtk_box_pack_end(GTK_BOX(bar), meta_label, TRUE, TRUE, 6);

        gtk_widget_set_name(canvas, "image-canvas");
        gtk_widget_set_hexpand(canvas, TRUE);
        gtk_widget_set_vexpand(canvas, TRUE);
        gtk_widget_set_can_focus(canvas, TRUE);
        gtk_widget_add_events(canvas,
            GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK | GDK_KEY_PRESS_MASK | GDK_FOCUS_CHANGE_MASK);
        auto* acc = gtk_widget_get_accessible(canvas);
        atk_object_set_name(acc, "Image preview");
        atk_object_set_description(acc, "Drag or use arrow keys to pan. Control-scroll or +/- zooms.");
        gtk_box_pack_start(GTK_BOX(box), canvas, TRUE, TRUE, 0);

        drag = gtk_gesture_drag_new(canvas);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);

        connect();
        update_controls();
    }

    ~Impl() {
        cancel_tile_timer();
        worker->cancel();
        *receiver = nullptr;
        if (checker) { cairo_pattern_destroy(checker); checker = nullptr; }
        g_signal_handlers_disconnect_by_data(drag, this);
        g_object_unref(drag);
        if (!destroyed) {
            for (auto* obj : {G_OBJECT(box), G_OBJECT(canvas), G_OBJECT(zoom_out_btn),
                              G_OBJECT(zoom_in_btn), G_OBJECT(fit_btn), G_OBJECT(reset_btn)}) {
                g_signal_handlers_disconnect_by_data(obj, this);
            }
            gtk_widget_destroy(box);
        } else {
            g_signal_handlers_disconnect_by_data(box, this);
        }
        g_object_unref(box);
    }

    void connect() {
        g_signal_connect(box, "destroy", G_CALLBACK(+[](GtkWidget*, Impl* self) {
            self->destroyed = true;
            *self->receiver = nullptr;
            self->cancel_tile_timer();
            self->worker->cancel();
        }), this);
        g_signal_connect(canvas, "draw", G_CALLBACK(+[](GtkWidget* w, cairo_t* cr, Impl* self) -> gboolean {
            self->draw(cr, gtk_widget_get_scale_factor(w));
            return TRUE;
        }), this);
        g_signal_connect(canvas, "size-allocate", G_CALLBACK(+[](GtkWidget*, GtkAllocation* a, Impl* self) {
            if (self->vp_w == a->width && self->vp_h == a->height) return;
            self->vp_w = std::max(1, a->width);
            self->vp_h = std::max(1, a->height);
            if (self->overview) {
                if (self->force_fit) self->zoom = self->fit_zoom();
                else if (self->auto_fit) self->zoom = std::min(1.0, self->fit_zoom());
                self->clamp_pan();
                self->update_controls();
                self->schedule_tile_update();
            }
        }), this);
        g_signal_connect(canvas, "realize", G_CALLBACK(+[](GtkWidget*, Impl* self) {
            self->update_cursor();
        }), this);
        g_signal_connect(canvas, "scroll-event", G_CALLBACK(+[](GtkWidget*, GdkEventScroll* e, Impl* self) -> gboolean {
            return self->on_scroll(e);
        }), this);
        g_signal_connect(canvas, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* e, Impl* self) -> gboolean {
            return self->on_key(e);
        }), this);

        g_signal_connect(drag, "drag-begin", G_CALLBACK(+[](GtkGestureDrag* g, double, double, Impl* self) {
            gtk_widget_grab_focus(self->canvas);
            if (!self->overview || !self->can_pan()) return;
            if (!gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED)) return;
            self->dragging = true;
            self->drag_pan_x = self->pan_x;
            self->drag_pan_y = self->pan_y;
            self->update_cursor();
        }), this);
        g_signal_connect(drag, "drag-update", G_CALLBACK(+[](GtkGestureDrag*, double dx, double dy, Impl* self) {
            if (self->dragging) self->set_pan(self->drag_pan_x + dx, self->drag_pan_y + dy);
        }), this);
        g_signal_connect(drag, "drag-end", G_CALLBACK(+[](GtkGestureDrag*, double dx, double dy, Impl* self) {
            if (self->dragging) self->set_pan(self->drag_pan_x + dx, self->drag_pan_y + dy);
            self->dragging = false;
            self->update_cursor();
            self->schedule_tile_update();
        }), this);
        g_signal_connect(drag, "cancel", G_CALLBACK(+[](GtkGesture*, GdkEventSequence*, Impl* self) {
            self->dragging = false;
            self->update_cursor();
        }), this);
    }

    void cancel_tile_timer() {
        if (tile_timer) { g_source_remove(tile_timer); tile_timer = 0; }
    }

    double fit_zoom() const {
        if (info.width == 0 || info.height == 0) return 1.0;
        const double aw = std::max(32.0, vp_w - fit_margin);
        const double ah = std::max(32.0, vp_h - fit_margin);
        return std::max(0.01, std::min(aw / info.width, ah / info.height));
    }

    double min_zoom() const {
        return std::min(0.05, fit_zoom() * 0.5);
    }

    bool can_pan() const {
        if (!overview) return false;
        return info.width * zoom > vp_w + 1.0 || info.height * zoom > vp_h + 1.0;
    }

    void clamp_pan() {
        if (!overview) { pan_x = pan_y = 0; return; }
        const double dw = info.width * zoom;
        const double dh = info.height * zoom;
        const double max_px = std::max(0.0, (dw - vp_w) * 0.5 + 24.0);
        const double max_py = std::max(0.0, (dh - vp_h) * 0.5 + 24.0);
        pan_x = dw <= vp_w ? 0.0 : std::clamp(pan_x, -max_px, max_px);
        pan_y = dh <= vp_h ? 0.0 : std::clamp(pan_y, -max_py, max_py);
    }

    void set_pan(double nx, double ny) {
        const double ox = pan_x, oy = pan_y;
        pan_x = nx;
        pan_y = ny;
        clamp_pan();
        if (pan_x != ox || pan_y != oy) {
            gtk_widget_queue_draw(canvas);
        }
    }

    void update_cursor() const {
        auto* window = gtk_widget_get_window(canvas);
        if (!window) return;
        const char* name = dragging ? "grabbing" : (can_pan() ? "grab" : nullptr);
        auto* cursor = name ? gdk_cursor_new_from_name(gdk_window_get_display(window), name) : nullptr;
        gdk_window_set_cursor(window, cursor);
        if (cursor) g_object_unref(cursor);
    }

    void notify_status() {
        if (owner.on_status_change) owner.on_status_change();
    }

    void update_controls() {
        const bool ready = overview.has_value();
        const auto pct = std::to_string(std::max<long>(1, std::lround(zoom * 100.0))) + "%";
        gtk_button_set_label(GTK_BUTTON(reset_btn), pct.c_str());
        gtk_widget_set_sensitive(zoom_out_btn, ready && zoom > min_zoom() + 1e-6);
        gtk_widget_set_sensitive(zoom_in_btn, ready && zoom < max_zoom - 1e-6);
        gtk_widget_set_sensitive(fit_btn, ready);
        gtk_widget_set_sensitive(reset_btn, ready);

        if (ready) {
            std::string m = std::to_string(info.width) + " × " + std::to_string(info.height) +
                            "  ·  " + format_name(info.format);
            if (!info.color_space.empty()) m += " · " + info.color_space;
            gtk_label_set_text(GTK_LABEL(meta_label), m.c_str());
        } else if (loading) {
            gtk_label_set_text(GTK_LABEL(meta_label), "Loading image…");
        } else {
            gtk_label_set_text(GTK_LABEL(meta_label), "");
        }
        update_cursor();
        notify_status();
    }

    void zoom_to(double target, double anchor_x, double anchor_y) {
        if (!overview) return;
        target = std::clamp(target, min_zoom(), max_zoom);
        if (std::abs(target - zoom) < 1e-6) return;
        const double ratio = target / zoom;
        // Preserve image point directly under (anchor_x, anchor_y).
        const double dx = anchor_x - vp_w * 0.5;
        const double dy = anchor_y - vp_h * 0.5;
        pan_x = dx - (dx - pan_x) * ratio;
        pan_y = dy - (dy - pan_y) * ratio;
        zoom = target;
        auto_fit = false;
        force_fit = false;
        clamp_pan();
        update_controls();
        gtk_widget_queue_draw(canvas);
        schedule_tile_update();
    }

    void zoom_by(double factor) {
        zoom_to(zoom * factor, vp_w * 0.5, vp_h * 0.5);
    }

    void set_fit(bool explicit_fit) {
        if (!overview) return;
        force_fit = explicit_fit;
        auto_fit = !explicit_fit;
        zoom = explicit_fit ? fit_zoom() : std::min(1.0, fit_zoom());
        pan_x = pan_y = 0;
        update_controls();
        gtk_widget_queue_draw(canvas);
        schedule_tile_update();
    }

    void set_actual_size() {
        if (!overview) return;
        force_fit = false;
        auto_fit = false;
        zoom = 1.0;
        pan_x = pan_y = 0;
        clamp_pan();
        update_controls();
        gtk_widget_queue_draw(canvas);
        schedule_tile_update();
    }

    gboolean on_scroll(GdkEventScroll* e) {
        if (!overview) return FALSE;
        double dx = 0, dy = 0;
        if (e->direction == GDK_SCROLL_SMOOTH) gdk_event_get_scroll_deltas(reinterpret_cast<GdkEvent*>(e), &dx, &dy);
        else if (e->direction == GDK_SCROLL_UP) dy = -1;
        else if (e->direction == GDK_SCROLL_DOWN) dy = 1;
        else if (e->direction == GDK_SCROLL_LEFT) dx = -1;
        else if (e->direction == GDK_SCROLL_RIGHT) dx = 1;

        if (e->state & GDK_CONTROL_MASK) {
            if (dy == 0) return FALSE;
            zoom_to(zoom * std::pow(zoom_step, -std::clamp(dy, -3.0, 3.0)), e->x, e->y);
            return TRUE;
        }
        if (can_pan()) {
            if (e->state & GDK_SHIFT_MASK) { dx += dy; dy = 0; }
            set_pan(pan_x - dx * 48.0, pan_y - dy * 48.0);
            schedule_tile_update();
            return TRUE;
        }
        return FALSE;
    }

    gboolean on_key(GdkEventKey* e) {
        if (!overview) return FALSE;
        constexpr double step = 48.0;
        const auto mods = e->state & gtk_accelerator_get_default_mod_mask();
        const bool ctrl = (mods & GDK_CONTROL_MASK) != 0;
        switch (e->keyval) {
        case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add:
            zoom_by(zoom_step); return TRUE;
        case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
            zoom_by(1.0 / zoom_step); return TRUE;
        case GDK_KEY_0: case GDK_KEY_KP_0:
            set_actual_size(); return TRUE;
        case GDK_KEY_f: case GDK_KEY_F:
            if (!ctrl) { set_fit(true); return TRUE; }
            return FALSE;
        case GDK_KEY_Left: case GDK_KEY_KP_Left:
            if (!mods && can_pan()) { set_pan(pan_x + step, pan_y); schedule_tile_update(); return TRUE; }
            return FALSE;
        case GDK_KEY_Right: case GDK_KEY_KP_Right:
            if (!mods && can_pan()) { set_pan(pan_x - step, pan_y); schedule_tile_update(); return TRUE; }
            return FALSE;
        case GDK_KEY_Up: case GDK_KEY_KP_Up:
            if (!mods && can_pan()) { set_pan(pan_x, pan_y + step); schedule_tile_update(); return TRUE; }
            return FALSE;
        case GDK_KEY_Down: case GDK_KEY_KP_Down:
            if (!mods && can_pan()) { set_pan(pan_x, pan_y - step); schedule_tile_update(); return TRUE; }
            return FALSE;
        default:
            return FALSE;
        }
    }

    // Decide whether a zoomed viewport tile decode is needed for huge images.
    void schedule_tile_update() {
        cancel_tile_timer();
        if (!doc || !overview || overview->full_resolution) {
            tile.reset();
            return;
        }
        const int scale_factor = std::max(1, gtk_widget_get_scale_factor(canvas));
        const double needed_scale = std::min(1.0, zoom * scale_factor);
        const double ov_scale = static_cast<double>(overview->width) / std::max<std::uint32_t>(1, info.width);

        if (needed_scale <= ov_scale * 1.15) {
            // Overview already has enough resolution: release any zoomed tile immediately!
            if (tile) { tile.reset(); gtk_widget_queue_draw(canvas); }
            return;
        }

        // Compute visible rectangle in image coordinates.
        const double img_left = (vp_w - info.width * zoom) * 0.5 + pan_x;
        const double img_top = (vp_h - info.height * zoom) * 0.5 + pan_y;
        const int vis_x0 = std::clamp(static_cast<int>(std::floor((0.0 - img_left) / zoom)), 0, static_cast<int>(info.width));
        const int vis_y0 = std::clamp(static_cast<int>(std::floor((0.0 - img_top) / zoom)), 0, static_cast<int>(info.height));
        const int vis_x1 = std::clamp(static_cast<int>(std::ceil((vp_w - img_left) / zoom)), vis_x0, static_cast<int>(info.width));
        const int vis_y1 = std::clamp(static_cast<int>(std::ceil((vp_h - img_top) / zoom)), vis_y0, static_cast<int>(info.height));
        if (vis_x1 <= vis_x0 || vis_y1 <= vis_y0) return;

        // Check if current tile already covers visible rect at sufficient resolution.
        if (tile) {
            const double tile_scale = static_cast<double>(tile->width) / std::max(1, tile->src_w);
            if (vis_x0 >= tile->src_x && vis_y0 >= tile->src_y &&
                vis_x1 <= tile->src_x + tile->src_w && vis_y1 <= tile->src_y + tile->src_h &&
                tile_scale >= needed_scale * 0.88 && tile_scale <= needed_scale * 2.2) {
                return;
            }
        }

        tile_timer = g_timeout_add(45, +[](gpointer data) -> gboolean {
            auto* self = static_cast<Impl*>(data);
            self->tile_timer = 0;
            self->request_tile();
            return G_SOURCE_REMOVE;
        }, this);
    }

    void request_tile() {
        if (!doc || !overview || overview->full_resolution) return;
        const int scale_factor = std::max(1, gtk_widget_get_scale_factor(canvas));
        const double needed_scale = std::min(1.0, zoom * scale_factor);
        const double img_left = (vp_w - info.width * zoom) * 0.5 + pan_x;
        const double img_top = (vp_h - info.height * zoom) * 0.5 + pan_y;

        const double vis_w = vp_w / zoom;
        const double vis_h = vp_h / zoom;
        // Expand by 20% pan margin on each side so small drags stay sharp without re-decoding.
        const int margin_x = static_cast<int>(std::ceil(vis_w * 0.2));
        const int margin_y = static_cast<int>(std::ceil(vis_h * 0.2));
        const int x0 = std::clamp(static_cast<int>(std::floor((0.0 - img_left) / zoom)) - margin_x,
                                  0, static_cast<int>(info.width) - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor((0.0 - img_top) / zoom)) - margin_y,
                                  0, static_cast<int>(info.height) - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil((vp_w - img_left) / zoom)) + margin_x,
                                  x0 + 1, static_cast<int>(info.width));
        const int y1 = std::clamp(static_cast<int>(std::ceil((vp_h - img_top) / zoom)) + margin_y,
                                  y0 + 1, static_cast<int>(info.height));
        const int sw = x1 - x0;
        const int sh = y1 - y0;
        const int max_w = std::clamp(static_cast<int>(std::ceil(sw * needed_scale)), 1, std::min(overview_max_dim, vp_w * scale_factor * 2));
        const int max_h = std::clamp(static_cast<int>(std::ceil(sh * needed_scale)), 1, std::min(overview_max_dim, vp_h * scale_factor * 2));

        const auto rev = revision;
        auto token = receiver;
        worker->submit(TileJob{doc->snapshot(), info, x0, y0, sw, sh, max_w, max_h, rev,
            [token](std::uint64_t done_rev, DecodedImage result) {
                auto* self = *token;
                if (!self || self->destroyed || self->revision != done_rev) return;
                self->tile = std::move(result);
                gtk_widget_queue_draw(self->canvas);
            }});
    }

    cairo_pattern_t* ensure_checker() {
        if (checker) return checker;
        constexpr int cell = 8;
        auto* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, cell * 2, cell * 2);
        auto* cr = cairo_create(surf);
        const auto c1 = parse_hex(palette.surface);
        const auto c2 = parse_hex(palette.raised);
        cairo_set_source_rgb(cr, c1.r, c1.g, c1.b);
        cairo_paint(cr);
        cairo_set_source_rgb(cr, c2.r, c2.g, c2.b);
        cairo_rectangle(cr, 0, 0, cell, cell);
        cairo_rectangle(cr, cell, cell, cell, cell);
        cairo_fill(cr);
        cairo_destroy(cr);
        checker = cairo_pattern_create_for_surface(surf);
        cairo_pattern_set_extend(checker, CAIRO_EXTEND_REPEAT);
        cairo_surface_destroy(surf);
        return checker;
    }

    void draw_message(cairo_t* cr, const std::string& msg) const {
        auto* layout = gtk_widget_create_pango_layout(canvas, msg.c_str());
        auto* desc = pango_font_description_from_string("Sans 11");
        pango_layout_set_font_description(layout, desc);
        pango_font_description_free(desc);
        pango_layout_set_width(layout, std::max(120, vp_w - 48) * PANGO_SCALE);
        pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        cairo_set_source_rgb(cr, muted_color.r, muted_color.g, muted_color.b);
        cairo_move_to(cr, (vp_w - std::max(120, vp_w - 48)) * 0.5, (vp_h - th) * 0.5);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }

    void paint_decoded(cairo_t* cr, const DecodedImage& img, double origin_x, double origin_y, int scale_factor) const {
        const double sx = (static_cast<double>(img.src_w) * zoom) / std::max(1, img.width);
        const double sy = (static_cast<double>(img.src_h) * zoom) / std::max(1, img.height);
        const double dst_x = origin_x + img.src_x * zoom;
        const double dst_y = origin_y + img.src_y * zoom;
        const double dst_w = img.src_w * zoom;
        const double dst_h = img.src_h * zoom;

        // Clip to visible intersection so pixman never resamples off-screen pixels!
        const double cx0 = std::max(0.0, dst_x);
        const double cy0 = std::max(0.0, dst_y);
        const double cx1 = std::min<double>(vp_w, dst_x + dst_w);
        const double cy1 = std::min<double>(vp_h, dst_y + dst_h);
        if (cx1 <= cx0 || cy1 <= cy0) return;

        cairo_save(cr);
        cairo_rectangle(cr, cx0, cy0, cx1 - cx0, cy1 - cy0);
        cairo_clip(cr);

        const double dev_x = std::round(dst_x * scale_factor) / scale_factor;
        const double dev_y = std::round(dst_y * scale_factor) / scale_factor;
        cairo_translate(cr, dev_x, dev_y);
        cairo_scale(cr, sx, sy);
        cairo_set_source_surface(cr, img.surface.get(), 0, 0);
        if (!img.has_alpha) cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);

        auto* pat = cairo_get_source(cr);
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
        if (zoom >= 2.0) {
            cairo_pattern_set_filter(pat, CAIRO_FILTER_NEAREST);
        } else if (std::abs(sx * scale_factor - 1.0) < 0.002 && std::abs(sy * scale_factor - 1.0) < 0.002) {
            cairo_pattern_set_filter(pat, CAIRO_FILTER_FAST);
        } else {
            cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
        }
        cairo_paint(cr);
        cairo_restore(cr);
    }

    void draw(cairo_t* cr, int scale_factor) {
        if (!error_message.empty()) {
            cairo_set_source_rgb(cr, bg_color.r, bg_color.g, bg_color.b);
            cairo_paint(cr);
            draw_message(cr, error_message);
            return;
        }
        if (!overview) {
            cairo_set_source_rgb(cr, bg_color.r, bg_color.g, bg_color.b);
            cairo_paint(cr);
            if (loading) draw_message(cr, "Loading image…");
            return;
        }

        const double dw = info.width * zoom;
        const double dh = info.height * zoom;
        const double origin_x = (vp_w - dw) * 0.5 + pan_x;
        const double origin_y = (vp_h - dh) * 0.5 + pan_y;

        const double bx0 = std::max(0.0, origin_x);
        const double by0 = std::max(0.0, origin_y);
        const double bx1 = std::min<double>(vp_w, origin_x + dw);
        const double by1 = std::min<double>(vp_h, origin_y + dh);

        // Skip painting background underneath the image when it covers the whole viewport!
        const bool covers_viewport = (bx0 <= 0.0 && by0 <= 0.0 && bx1 >= vp_w && by1 >= vp_h);
        if (!covers_viewport) {
            cairo_save(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
            cairo_set_source_rgb(cr, bg_color.r, bg_color.g, bg_color.b);
            cairo_paint(cr);
            cairo_restore(cr);
        }

        if (bx1 > bx0 && by1 > by0) {
            // Draw checkerboard strictly under images with actual alpha transparency.
            if (overview->has_alpha) {
                cairo_save(cr);
                cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
                cairo_rectangle(cr, bx0, by0, bx1 - bx0, by1 - by0);
                cairo_set_source(cr, ensure_checker());
                cairo_fill(cr);
                cairo_restore(cr);
            }

            if (tile) {
                const double tx0 = origin_x + tile->src_x * zoom;
                const double ty0 = origin_y + tile->src_y * zoom;
                const double tx1 = tx0 + tile->src_w * zoom;
                const double ty1 = ty0 + tile->src_h * zoom;
                const bool tile_covers_all = (tx0 <= bx0 + 0.5 && ty0 <= by0 + 0.5 &&
                                              tx1 >= bx1 - 0.5 && ty1 >= by1 - 0.5);
                if (!tile_covers_all) {
                    // Paint overview ONLY outside the tile rect so alpha PNGs never double-blend!
                    auto clip_overview = [&](double rx0, double ry0, double rx1, double ry1) {
                        if (rx1 <= rx0 || ry1 <= ry0) return;
                        cairo_save(cr);
                        cairo_rectangle(cr, rx0, ry0, rx1 - rx0, ry1 - ry0);
                        cairo_clip(cr);
                        paint_decoded(cr, *overview, origin_x, origin_y, scale_factor);
                        cairo_restore(cr);
                    };
                    const double ix0 = std::clamp(tx0, bx0, bx1);
                    const double iy0 = std::clamp(ty0, by0, by1);
                    const double ix1 = std::clamp(tx1, bx0, bx1);
                    const double iy1 = std::clamp(ty1, by0, by1);
                    clip_overview(bx0, by0, bx1, iy0);
                    clip_overview(bx0, iy1, bx1, by1);
                    clip_overview(bx0, iy0, ix0, iy1);
                    clip_overview(ix1, iy0, bx1, iy1);
                }
                paint_decoded(cr, *tile, origin_x, origin_y, scale_factor);
            } else {
                paint_decoded(cr, *overview, origin_x, origin_y, scale_factor);
            }

            // Subtle 1px frame around the image boundary (only if visible inside viewport).
            if (!covers_viewport) {
                cairo_set_source_rgb(cr, border_color.r, border_color.g, border_color.b);
                cairo_set_line_width(cr, 1.0);
                cairo_rectangle(cr, std::floor(origin_x) - 0.5, std::floor(origin_y) - 0.5,
                                std::ceil(dw) + 1.0, std::ceil(dh) + 1.0);
                cairo_stroke(cr);
            }
        }
    }

    void show(Document snapshot) {
        cancel_tile_timer();
        worker->cancel();
        ++revision;
        g_object_set_data(G_OBJECT(box), "image-ready", nullptr);
        doc.emplace(std::move(snapshot));
        info = {};
        overview.reset();
        tile.reset();
        error_message.clear();
        loading = true;
        auto_fit = true;
        force_fit = false;
        zoom = 1.0;
        pan_x = pan_y = 0;
        update_controls();
        gtk_widget_queue_draw(canvas);

        const int scale_factor = std::max(1, gtk_widget_get_scale_factor(canvas));
        const int base_w = vp_w > 1 ? vp_w : 896;
        const int base_h = vp_h > 1 ? vp_h : 640;
        const int target_w = std::clamp(base_w * scale_factor, 256, overview_max_dim);
        const int target_h = std::clamp(base_h * scale_factor, 256, overview_max_dim);

        const auto rev = revision;
        auto token = receiver;
        worker->submit(OverviewJob{doc->snapshot(), target_w, target_h, rev,
            [token](std::uint64_t done_rev, ImageInfo probed, DecodedImage result, std::string err) {
                auto* self = *token;
                if (!self || self->destroyed || self->revision != done_rev) return;
                self->loading = false;
                if (!err.empty() || !result.surface) {
                    self->error_message = err.empty() ? "Could not decode image." : std::move(err);
                    self->info = {};
                    self->overview.reset();
                } else {
                    self->info = std::move(probed);
                    self->overview = std::move(result);
                    self->zoom = std::min(1.0, self->fit_zoom());
                    self->pan_x = self->pan_y = 0;
                }
                g_object_set_data(G_OBJECT(self->box), "image-ready", GINT_TO_POINTER(1));
                self->update_controls();
                gtk_widget_queue_draw(self->canvas);
            }});
    }

    void clear() {
        cancel_tile_timer();
        worker->cancel();
        ++revision;
        g_object_set_data(G_OBJECT(box), "image-ready", nullptr);
        doc.reset();
        info = {};
        overview.reset();
        tile.reset();
        error_message.clear();
        loading = false;
        if (checker) { cairo_pattern_destroy(checker); checker = nullptr; }
        if (!destroyed) {
            update_controls();
            gtk_widget_queue_draw(canvas);
        }
#ifdef __GLIBC__
        malloc_trim(0);
#endif
    }

    std::string status_summary() const {
        if (!overview) return {};
        return std::to_string(info.width) + " × " + std::to_string(info.height) +
               "   ·   " + std::to_string(std::max<long>(1, std::lround(zoom * 100.0))) + "%";
    }
};

ImagePreview::ImagePreview() : impl_(std::make_unique<Impl>(*this)) {}
ImagePreview::~ImagePreview() = default;
GtkWidget* ImagePreview::widget() const { return impl_->box; }
void ImagePreview::set_palette(const Palette& palette) {
    if (impl_->destroyed || impl_->palette == palette) return;
    impl_->palette = palette;
    impl_->bg_color = parse_hex(palette.background);
    impl_->muted_color = parse_hex(palette.muted);
    impl_->border_color = parse_hex(palette.border);
    if (impl_->checker) { cairo_pattern_destroy(impl_->checker); impl_->checker = nullptr; }
    gtk_widget_queue_draw(impl_->canvas);
}
void ImagePreview::show(Document snapshot) {
    if (!impl_->destroyed) impl_->show(std::move(snapshot));
}
void ImagePreview::clear() { impl_->clear(); }
void ImagePreview::focus() {
    if (!impl_->destroyed) gtk_widget_grab_focus(impl_->canvas);
}
std::string ImagePreview::status_summary() const { return impl_->status_summary(); }
void ImagePreview::zoom_in() { impl_->zoom_by(zoom_step); }
void ImagePreview::zoom_out() { impl_->zoom_by(1.0 / zoom_step); }
void ImagePreview::zoom_fit() { impl_->set_fit(true); }
void ImagePreview::zoom_actual() { impl_->set_actual_size(); }
double ImagePreview::zoom_level() const { return impl_->zoom; }

} // namespace slate
