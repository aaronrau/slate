#include "mermaid_view.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace slate {
namespace {

constexpr auto state_key = "slate-mermaid-view";
constexpr double min_zoom = .25, max_zoom = 4., zoom_step = 1.25;
constexpr std::size_t raster_budget = 8 * 1024 * 1024;
std::size_t raster_pixels = 0;

struct DiagramView {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget* canvas = gtk_drawing_area_new();
    GtkWidget *zoom_out, *zoom_in, *reset;
    GtkGesture* drag;
    MermaidImage image;
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> raster{nullptr, &cairo_surface_destroy};
    std::size_t raster_size = 0;
    int raster_scale = 0;
    int width = 0, height = 0;
    double zoom = 1, left = 0, top = 0, drag_left = 0, drag_top = 0;
    bool fitting = false, dragging = false;

    DiagramView() {
        gtk_widget_set_name(box, "markdown-mermaid-view");
        auto* tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_halign(tools, GTK_ALIGN_START);
        gtk_style_context_add_class(gtk_widget_get_style_context(tools), GTK_STYLE_CLASS_LINKED);
        gtk_box_pack_start(GTK_BOX(box), tools, FALSE, FALSE, 0);
        auto button = [&](const char* text, const char* name, const char* hint, GCallback clicked) {
            auto* item = gtk_button_new_with_label(text);
            gtk_widget_set_name(item, name);
            gtk_widget_set_tooltip_text(item, hint);
            atk_object_set_name(gtk_widget_get_accessible(item), hint);
            gtk_box_pack_start(GTK_BOX(tools), item, FALSE, FALSE, 0);
            g_signal_connect(item, "clicked", clicked, this);
            return item;
        };
        zoom_out = button("−", "markdown-mermaid-zoom-out", "Zoom out", G_CALLBACK(+[](GtkButton*, DiagramView* self) {
            self->zoom_at_center(self->zoom / zoom_step);
        }));
        zoom_in = button("+", "markdown-mermaid-zoom-in", "Zoom in", G_CALLBACK(+[](GtkButton*, DiagramView* self) {
            self->zoom_at_center(self->zoom * zoom_step);
        }));
        button("Fit", "markdown-mermaid-fit", "Fit to width", G_CALLBACK(+[](GtkButton*, DiagramView* self) {
            self->reset_view(true);
        }));
        reset = button("100%", "markdown-mermaid-reset", "Reset to 100%", G_CALLBACK(+[](GtkButton*, DiagramView* self) {
            self->reset_view(false);
        }));
        gtk_widget_set_size_request(reset, 62, -1);

        gtk_widget_set_name(canvas, "markdown-mermaid-canvas");
        gtk_widget_set_can_focus(canvas, TRUE);
        gtk_widget_add_events(canvas, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
        gtk_box_pack_start(GTK_BOX(box), canvas, FALSE, FALSE, 0);
        auto* accessible = gtk_widget_get_accessible(canvas);
        atk_object_set_name(accessible, "Mermaid diagram");
        atk_object_set_description(accessible, "Drag or use the arrow keys to pan. Control-scroll zooms.");

        g_signal_connect(canvas, "draw", G_CALLBACK(+[](GtkWidget* widget, cairo_t* cr, DiagramView* self) -> gboolean {
            self->draw(cr, gtk_widget_get_scale_factor(widget));
            if (gtk_widget_has_visible_focus(widget)) {
                gtk_render_focus(gtk_widget_get_style_context(widget), cr, 0, 0,
                    gtk_widget_get_allocated_width(widget), gtk_widget_get_allocated_height(widget));
            }
            return FALSE;
        }), this);
        g_signal_connect(canvas, "realize", G_CALLBACK(+[](GtkWidget*, DiagramView* self) {
            self->update_cursor();
        }), this);
        g_signal_connect(canvas, "size-allocate", G_CALLBACK(+[](GtkWidget*, GtkAllocation*, DiagramView* self) {
            self->pan(self->left, self->top);
            self->update_cursor();
        }), this);
        g_signal_connect(canvas, "scroll-event", G_CALLBACK(+[](GtkWidget*, GdkEventScroll* event, DiagramView* self) -> gboolean {
            if (!(event->state & GDK_CONTROL_MASK)) return FALSE;
            double delta = 0;
            switch (event->direction) {
            case GDK_SCROLL_UP: delta = -1; break;
            case GDK_SCROLL_DOWN: delta = 1; break;
            case GDK_SCROLL_SMOOTH: delta = event->delta_y; break;
            default: return FALSE;
            }
            if (delta == 0) return FALSE;
            self->zoom_to(self->zoom * std::pow(zoom_step, -std::clamp(delta, -3., 3.)), event->x, event->y);
            return TRUE;
        }), this);
        g_signal_connect(canvas, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* event, DiagramView* self) -> gboolean {
            constexpr double step = 36;
            if (event->state & gtk_accelerator_get_default_mod_mask()) return FALSE;
            switch (event->keyval) {
            case GDK_KEY_Left: return self->pan(self->left - step, self->top);
            case GDK_KEY_Right: return self->pan(self->left + step, self->top);
            case GDK_KEY_Up: return self->pan(self->left, self->top - step);
            case GDK_KEY_Down: return self->pan(self->left, self->top + step);
            default: return FALSE;
            }
        }), this);

        drag = gtk_gesture_drag_new(canvas);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
        g_signal_connect(drag, "drag-begin", G_CALLBACK(+[](GtkGestureDrag* gesture, double, double, DiagramView* self) {
            if (!gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED)) return;
            self->dragging = true;
            self->drag_left = self->left;
            self->drag_top = self->top;
            self->update_cursor();
        }), this);
        g_signal_connect(drag, "drag-update", G_CALLBACK(+[](GtkGestureDrag*, double dx, double dy, DiagramView* self) {
            if (self->dragging) self->pan(self->drag_left - dx, self->drag_top - dy);
        }), this);
        g_signal_connect(drag, "drag-end", G_CALLBACK(+[](GtkGestureDrag*, double dx, double dy, DiagramView* self) {
            if (self->dragging) self->pan(self->drag_left - dx, self->drag_top - dy);
            self->end_drag();
        }), this);
        g_signal_connect(drag, "cancel", G_CALLBACK(+[](GtkGesture*, GdkEventSequence*, DiagramView* self) {
            self->end_drag();
        }), this);
    }

    ~DiagramView() {
        g_signal_handlers_disconnect_by_data(drag, this);
        g_object_unref(drag);
        clear_raster();
    }

    double fit_zoom() const { return width / image->width; }
    double minimum_zoom() const { return std::min(min_zoom, fit_zoom()); }
    double maximum_zoom() const { return max_zoom * std::max(1., fit_zoom()); }
    int viewport_width() const { return std::max(width, gtk_widget_get_allocated_width(canvas)); }

    void clear_raster() {
        raster.reset();
        raster_pixels -= raster_size;
        raster_size = 0;
        raster_scale = 0;
    }

    void prepare_raster(int scale) {
        if (raster_scale == scale) return;
        clear_raster();
        raster_scale = scale;
        const auto w = std::ceil(image->width * zoom * scale);
        const auto h = std::ceil(image->height * zoom * scale);
        if (w > 8192 || h > 8192 || w * h > raster_budget - raster_pixels) return;
        raster.reset(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(w), int(h)));
        cairo_surface_set_device_scale(raster.get(), scale, scale);
        auto* cr = cairo_create(raster.get());
        cairo_scale(cr, zoom, zoom);
        const bool valid = image->draw(cr) && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
        cairo_destroy(cr);
        if (!valid) {
            raster.reset();
            return;
        }
        raster_size = std::size_t(w * h);
        raster_pixels += raster_size;
    }

    void draw(cairo_t* cr, int scale) {
        prepare_raster(scale);
        cairo_save(cr);
        if (raster) {
            // Blit at device resolution so panning does not resample the drawing.
            cairo_set_source_surface(cr, raster.get(), -std::round(left * scale) / scale,
                                     -std::round(top * scale) / scale);
            cairo_paint(cr);
        } else {
            cairo_translate(cr, -left, -top);
            cairo_scale(cr, zoom, zoom);
            image->draw(cr);
        }
        cairo_restore(cr);
    }

    void update_cursor() const {
        auto* window = gtk_widget_get_window(canvas);
        if (!window) return;
        auto* cursor = gdk_cursor_new_from_name(gdk_window_get_display(window), dragging ? "grabbing" : "grab");
        gdk_window_set_cursor(window, cursor);
        if (cursor) g_object_unref(cursor);
    }

    void end_drag() {
        dragging = false;
        update_cursor();
    }

    static double pan_offset(double offset, double content, double viewport) {
        // Allow movement in either direction, but leave some of the diagram in reach.
        const auto visible = std::min({96., content / 2, viewport / 2});
        return std::clamp(offset, visible - viewport, content - visible);
    }

    bool pan(double x, double y) {
        x = pan_offset(x, zoom * image->width, viewport_width());
        y = pan_offset(y, zoom * image->height, height);
        if (x == left && y == top) return false;
        left = x;
        top = y;
        gtk_widget_queue_draw(canvas);
        return true;
    }

    void update() {
        auto percent = std::to_string(std::lround(zoom * 100)) + '%';
        gtk_button_set_label(GTK_BUTTON(reset), percent.c_str());
        gtk_widget_set_sensitive(zoom_out, zoom > minimum_zoom());
        gtk_widget_set_sensitive(zoom_in, zoom < maximum_zoom());
        update_cursor();
        gtk_widget_queue_draw(canvas);
    }

    void zoom_to(double scale, double x, double y) {
        scale = std::clamp(scale, minimum_zoom(), maximum_zoom());
        const double ratio = scale / zoom;
        fitting = false;
        set_scale(scale);
        pan((left + x) * ratio - x, (top + y) * ratio - y);
        update();
    }

    void zoom_at_center(double scale) {
        auto visible_center = [](double offset, double content, double viewport) {
            return (std::max(0., -offset) + std::min(viewport, content - offset)) / 2;
        };
        zoom_to(scale, visible_center(left, zoom * image->width, viewport_width()),
                        visible_center(top, zoom * image->height, height));
    }

    void reset_view(bool fit) {
        fitting = fit;
        set_scale(fit ? fit_zoom() : 1);
        pan(0, 0);
        update();
    }

    void set_scale(double scale) {
        if (scale != zoom) clear_raster();
        zoom = scale;
    }

    bool resize(int available_width) {
        const int new_height = std::clamp(int(std::ceil(image->height)), 120, 540);
        const bool resized = available_width != width || new_height != height;
        width = available_width;
        height = new_height;
        set_scale(fitting ? fit_zoom() : std::clamp(zoom, minimum_zoom(), maximum_zoom()));
        if (resized) gtk_widget_set_size_request(canvas, width, height);
        pan(left, top);
        update();
        return resized;
    }

    bool set_image(MermaidImage drawing, int available_width) {
        clear_raster();
        image = std::move(drawing);
        return resize(available_width);
    }
};

DiagramView* diagram(GtkWidget* widget) {
    return widget ? static_cast<DiagramView*>(g_object_get_data(G_OBJECT(widget), state_key)) : nullptr;
}

} // namespace

GtkWidget* mermaid_view_new(MermaidImage image, int available_width) {
    auto* view = new DiagramView;
    g_object_set_data_full(G_OBJECT(view->box), state_key, view, +[](gpointer data) {
        delete static_cast<DiagramView*>(data);
    });
    view->set_image(std::move(image), available_width);
    return view->box;
}

bool mermaid_view_is(GtkWidget* widget) { return diagram(widget) != nullptr; }

bool mermaid_view_set_image(GtkWidget* widget, MermaidImage image, int available_width) {
    return diagram(widget)->set_image(std::move(image), available_width);
}

bool mermaid_view_resize(GtkWidget* widget, int available_width) {
    return diagram(widget)->resize(available_width);
}

} // namespace slate
