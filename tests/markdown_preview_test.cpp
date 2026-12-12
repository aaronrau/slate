#include "markdown_preview.hpp"
#include "mermaid_renderer.hpp"
#include "theme.hpp"
#include "workspace.hpp"

#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using slate::Document;
using slate::MarkdownPreview;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

GtkWidget* named(GtkWidget* widget, const char* name) {
    if (g_strcmp0(gtk_widget_get_name(widget), name) == 0) return widget;
    if (!GTK_IS_CONTAINER(widget)) return nullptr;
    auto children = gtk_container_get_children(GTK_CONTAINER(widget));
    GtkWidget* result = nullptr;
    for (auto* it = children; it && !result; it = it->next) result = named(GTK_WIDGET(it->data), name);
    g_list_free(children);
    return result;
}

void wait(MarkdownPreview& preview) {
    auto deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (!g_object_get_data(G_OBJECT(preview.widget()), "markdown-ready")) {
        check(g_get_monotonic_time() < deadline, "preview timed out");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
}

std::string rendered(GtkTextView* view) {
    auto* buffer = gtk_text_view_get_buffer(view);
    GtkTextIter first, last;
    gtk_text_buffer_get_bounds(buffer, &first, &last);
    auto* text = gtk_text_buffer_get_text(buffer, &first, &last, TRUE);
    std::string result(text);
    g_free(text);
    return result;
}

GtkTextIter find(GtkTextView* view, const char* text) {
    GtkTextIter start, found;
    gtk_text_buffer_get_start_iter(gtk_text_view_get_buffer(view), &start);
    check(gtk_text_iter_forward_search(&start, text, GTK_TEXT_SEARCH_TEXT_ONLY, &found, nullptr, nullptr),
          "text missing from preview");
    return found;
}

void has_tag(GtkTextView* view, const char* text, const char* tag) {
    auto iter = find(view, text);
    auto table = gtk_text_buffer_get_tag_table(gtk_text_view_get_buffer(view));
    check(gtk_text_iter_has_tag(&iter, gtk_text_tag_table_lookup(table, tag)), tag);
}

std::vector<GtkWidget*> diagram_children(GtkTextView* view) {
    std::vector<GtkWidget*> children;
    GtkTextIter iter;
    gtk_text_buffer_get_start_iter(gtk_text_view_get_buffer(view), &iter);
    do {
        if (auto* anchor = gtk_text_iter_get_child_anchor(&iter)) {
            auto* widgets = gtk_text_child_anchor_get_widgets(anchor);
            check(widgets && !widgets->next, "one widget per Mermaid anchor");
            auto* box = GTK_WIDGET(widgets->data);
            check(g_str_equal(gtk_widget_get_name(box), "markdown-mermaid"), "Mermaid block anchor");
            children.push_back(gtk_bin_get_child(GTK_BIN(box)));
            g_list_free(widgets);
        }
    } while (gtk_text_iter_forward_char(&iter));
    return children;
}

void wait_for_layout(GtkTextView* view);

std::string pixels(GtkWidget* canvas) {
    auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
        gtk_widget_get_allocated_width(canvas), gtk_widget_get_allocated_height(canvas));
    auto* cr = cairo_create(surface);
    gtk_widget_draw(canvas, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    auto* digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, cairo_image_surface_get_data(surface),
        cairo_image_surface_get_stride(surface) * cairo_image_surface_get_height(surface));
    std::string result(digest);
    g_free(digest);
    cairo_surface_destroy(surface);
    return result;
}

void mermaid_fences(MarkdownPreview& preview, GtkTextView* view) {
    Document doc;
    doc.replace(0, 0, "```mermaid\nflowchart LR\nSource --> Preview\n```\n\n"
                      "~~~mermaid\nunknown diagram syntax\n~~~\n\n"
                      "```text\nflowchart LR\nOrdinary --> Fence\n```\n");
    preview.show(doc.snapshot());
    wait(preview);
    has_tag(view, "Ordinary --> Fence", "md-code-block");
    const auto text = rendered(view);
    check(text.find("Source --> Preview") == text.npos && text.find("unknown diagram syntax") == text.npos,
          "Mermaid fences use widget anchors");

    // The page becomes selectable before the diagram worker finishes.
    const auto deadline = g_get_monotonic_time() + 12 * G_TIME_SPAN_SECOND;
    std::vector<GtkWidget*> children;
    for (;;) {
        children = diagram_children(view);
        if (children.size() == 2 && children[0] && !GTK_IS_LABEL(children[0]) &&
            children[1] && !GTK_IS_LABEL(children[1])) break;
        check(g_get_monotonic_time() < deadline, "Mermaid preview widgets timed out");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
    const bool available = slate::mermaid_renderer_available();
    auto* canvas = available ? named(children[0], "markdown-mermaid-canvas") : nullptr;
    if (available) {
        check(GTK_IS_DRAWING_AREA(canvas), "valid Mermaid fence rendered a diagram viewport");
        wait_for_layout(view);
        check(gtk_widget_get_allocated_width(canvas) > 100 && gtk_widget_get_allocated_height(canvas) > 40,
              "rendered diagram viewport size");
    } else {
        check(GTK_IS_EXPANDER(children[0]), "missing renderer offers diagram source");
    }
    check(GTK_IS_EXPANDER(children[1]), "invalid Mermaid fence offers its source");
    auto* expander = GTK_EXPANDER(children[1]);
    check(g_str_equal(gtk_expander_get_label(expander), available ? "Could not render Mermaid diagram"
                                                                  : "Mermaid renderer unavailable"),
          "diagram fallback explains its status");
    gtk_expander_set_expanded(expander, TRUE);
    auto* source = gtk_bin_get_child(GTK_BIN(expander));
    check(GTK_IS_LABEL(source) && gtk_label_get_selectable(GTK_LABEL(source)) &&
          g_str_equal(gtk_label_get_text(GTK_LABEL(source)), "unknown diagram syntax"),
          "fallback exposes original selectable Mermaid source");

    auto* buffer = gtk_text_view_get_buffer(view);
    auto first = find(view, "Ordinary"), last = first;
    gtk_text_iter_forward_word_end(&last);
    gtk_text_buffer_select_range(buffer, &first, &last);
    const auto original = canvas ? pixels(canvas) : std::string{};
    auto light = slate::default_palette(false);
    light.code_text = "#4931a0";
    preview.set_palette(light);
    check(gtk_text_view_get_buffer(view) == buffer, "changing appearance keeps the current preview buffer");
    auto* tags = gtk_text_buffer_get_tag_table(buffer);
    GdkRGBA *foreground = nullptr, expected{};
    g_object_get(gtk_text_tag_table_lookup(tags, "md-code-block"), "foreground-rgba", &foreground, nullptr);
    gdk_rgba_parse(&expected, light.code_text.c_str());
    check(foreground && gdk_rgba_equal(foreground, &expected), "custom code color applied to current document");
    gdk_rgba_free(foreground);
    if (canvas) {
        const auto timeout = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
        for (;;) {
            auto widgets = diagram_children(view);
            check(!widgets.empty() && named(widgets[0], "markdown-mermaid-canvas") == canvas,
                  "theme switch keeps the diagram viewport");
            if (pixels(canvas) != original) break;
            check(g_get_monotonic_time() < timeout, "theme switch did not refresh the diagram");
            g_main_context_iteration(nullptr, FALSE);
            g_usleep(1000);
        }
    }
    check(gtk_text_view_get_buffer(view) == buffer && gtk_text_buffer_get_selection_bounds(buffer, &first, &last),
          "changing appearance preserves the rendered text and selection");
    auto* selected = gtk_text_buffer_get_text(buffer, &first, &last, FALSE);
    check(g_str_equal(selected, "Ordinary"), "selected text preserved through theme switch");
    g_free(selected);
}

GdkRectangle location(GtkTextView* view, const char* value, bool end = false) {
    auto iter = find(view, value);
    if (end) gtk_text_iter_forward_chars(&iter, g_utf8_strlen(value, -1));
    GdkRectangle rect{};
    gtk_text_view_get_iter_location(view, &iter, &rect);
    return rect;
}

void wait_for_layout(GtkTextView* view) {
    bool painted = false;
    auto handler = g_signal_connect_after(view, "draw", G_CALLBACK(+[](GtkWidget*, cairo_t*, bool* flag) -> gboolean {
        *flag = true;
        return FALSE;
    }), &painted);
    gtk_widget_queue_draw(GTK_WIDGET(view));
    const auto deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
    while (!painted && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
    g_signal_handler_disconnect(view, handler);
    check(painted, "table layout drawn");
}

void mermaid_resize(MarkdownPreview& preview, GtkTextView* view, GtkWindow* window) {
    if (!slate::mermaid_renderer_available()) return;
    Document doc;
    doc.replace(0, 0, "```mermaid\nflowchart LR\n A[Open file] --> B[Parse Markdown] --> C[Draw preview]\n```\n\n"
                      "```mermaid\nsequenceDiagram\n Editor->>Preview: Parse document\n Preview-->>Editor: Ready\n```\n\nAfter diagrams\n");
    preview.show(doc.snapshot());
    wait(preview);
    auto allocation = [&](int requested, int expected_width = 0) {
        gtk_window_resize(window, requested, 460);
        const auto deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        for (;;) {
            wait_for_layout(view);
            auto widgets = diagram_children(view);
            const int width = gtk_widget_get_allocated_width(GTK_WIDGET(view));
            auto* first = widgets.size() == 2 ? named(widgets[0], "markdown-mermaid-canvas") : nullptr;
            auto* second = widgets.size() == 2 ? named(widgets[1], "markdown-mermaid-canvas") : nullptr;
            if (std::abs(width - requested) > 16 || !first || !second) {
                check(g_get_monotonic_time() < deadline, "diagram viewport did not settle");
                continue;
            }
            GtkAllocation a{}, b{};
            gtk_widget_get_allocation(gtk_widget_get_parent(widgets[0]), &a);
            gtk_widget_get_allocation(gtk_widget_get_parent(widgets[1]), &b);
            const auto right = width - gtk_text_view_get_right_margin(view);
            GtkAllocation canvas{}, sequence{};
            gtk_widget_get_allocation(first, &canvas);
            gtk_widget_get_allocation(second, &sequence);
            if (a.x + canvas.width == right && b.x + sequence.width == right && a.y + a.height <= b.y &&
                canvas.width > 100 && b.height > 100 && (!expected_width || canvas.width == expected_width))
                return canvas;
            check(g_get_monotonic_time() < deadline, "diagram clipped or overlapping its neighbor");
        }
    };
    const auto wide = allocation(760);
    const auto narrow = allocation(360);
    check(narrow.width < wide.width && narrow.height == wide.height, "viewport width follows the window at native zoom");
    check(allocation(760, wide.width).height == wide.height, "diagram did not return to full width");

    const auto widgets = diagram_children(view);
    auto* sequence = named(widgets[1], "markdown-mermaid-canvas");
    auto click = [&](const char* name) {
        auto* button = named(widgets[1], name);
        check(GTK_IS_BUTTON(button), name);
        gtk_button_clicked(GTK_BUTTON(button));
        wait_for_layout(view);
    };
    auto label = [&](GtkWidget* diagram) {
        return std::string(gtk_button_get_label(GTK_BUTTON(named(diagram, "markdown-mermaid-reset"))));
    };
    const auto at_native = pixels(sequence);
    const auto canvas_width = gtk_widget_get_allocated_width(sequence);
    const auto canvas_height = gtk_widget_get_allocated_height(sequence);
    check(label(widgets[0]) == "100%" && label(widgets[1]) == "100%", "diagrams open at native zoom");
    click("markdown-mermaid-zoom-in");
    check(label(widgets[1]) == "125%" && label(widgets[0]) == "100%", "zoom changes only the selected diagram");
    check(gtk_widget_get_allocated_width(sequence) == canvas_width &&
          gtk_widget_get_allocated_height(sequence) == canvas_height, "zoom keeps the diagram viewport size");
    const auto zoomed = pixels(sequence);
    check(zoomed != at_native, "zoom changes the diagram drawing");
    GdkEventKey arrow{};
    arrow.type = GDK_KEY_PRESS;
    arrow.keyval = GDK_KEY_Right;
    arrow.window = gtk_widget_get_window(sequence);
    gboolean handled = FALSE;
    g_signal_emit_by_name(sequence, "key-press-event", &arrow, &handled);
    check(handled && pixels(sequence) != zoomed, "arrow key pans the diagram");
    click("markdown-mermaid-reset");
    check(label(widgets[1]) == "100%" && pixels(sequence) == at_native, "zoom reset restores native scale and position");
    arrow.keyval = GDK_KEY_Up;
    handled = FALSE;
    g_signal_emit_by_name(sequence, "key-press-event", &arrow, &handled);
    check(handled && pixels(sequence) != at_native, "diagram moves down even from its initial position");
    click("markdown-mermaid-fit");
    check(std::stoi(label(widgets[1])) > 100 && gtk_widget_get_allocated_width(sequence) == canvas_width,
          "Fit scales a small diagram to the full-width viewport on request");
}

void follow(GtkTextView* view, const char* text) {
    auto iter = find(view, text);
    gtk_text_buffer_place_cursor(gtk_text_view_get_buffer(view), &iter);
    auto* event = gdk_event_new(GDK_KEY_PRESS);
    event->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(GTK_WIDGET(view))));
    event->key.keyval = GDK_KEY_Return;
    gboolean handled = FALSE;
    g_signal_emit_by_name(view, "key-press-event", &event->key, &handled);
    gdk_event_free(event);
    check(handled, "activate rendered link");
}

void exercise() {
    char tmp[] = "/tmp/slate-preview-XXXXXX";
    check(mkdtemp(tmp), "create test directory");
    const fs::path root(tmp);
    struct Clean { fs::path path; ~Clean() { std::error_code e; fs::remove_all(path, e); } } clean{root};
    auto* image = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 5, 6);
    gdk_pixbuf_fill(image, 0x83cbdfff);
    check(gdk_pixbuf_save(image, (root / "test.png").c_str(), "png", nullptr, nullptr), "write PNG");
    g_object_unref(image);
    std::ofstream(root / "example.md") <<
        "# Hello world\n\n[Go][ref] · [Open another](other%20one.md#anchor)\n\n"
        "> A **bold** and *slanted* quote with `inline code`.\n\n"
        "- [x] done\n  - child\n\n~~~cpp\nint answer = 42;\n~~~\n\n"
        "| Name | Quantity |\n| :--- | ---: |\n| Biscuit | 2 |\n\n"
        "## Destination\n\n![logo](test.png) ![missing image](absent.png)\n\n[ref]: #destination\n";
    Document doc;
    doc.open(root / "example.md");
    auto* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 760, 460);
    MarkdownPreview preview;
    gtk_container_add(GTK_CONTAINER(window), preview.widget());
    gtk_widget_show_all(window);
    auto* view = GTK_TEXT_VIEW(named(preview.widget(), "markdown-text"));
    check(view && !gtk_text_view_get_editable(view), "read-only native text view");
    preview.show(doc.snapshot());
    wait(preview);
    auto text = rendered(view);
    has_tag(view, "Hello world", "md-h1");
    has_tag(view, "slanted", "md-em");
    has_tag(view, "bold", "md-strong");
    has_tag(view, "bold", "md-quote");
    has_tag(view, "inline code", "md-code");
    has_tag(view, "int answer", "md-code-block");
    has_tag(view, "Go", "md-link");
    has_tag(view, "Quantity", "md-table-head");
    has_tag(view, "Biscuit", "md-cell");
    check(text.find("☑") != text.npos, "task rendering");
    check(text.find("**") == text.npos && text.find("[ref]") == text.npos, "Markdown syntax consumed");
    has_tag(view, "missing image", "md-alt");
    auto* buffer = gtk_text_view_get_buffer(view);
    GtkTextIter iter;
    gtk_text_buffer_get_start_iter(buffer, &iter);
    bool got_image = false;
    do { if (gtk_text_iter_get_pixbuf(&iter)) got_image = true; } while (gtk_text_iter_forward_char(&iter));
    check(got_image, "local PNG embedded");
    follow(view, "Go");
    gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));
    auto heading = find(view, "Destination");
    check(gtk_text_iter_equal(&iter, &heading), "cross-document reference scrolls to heading");
    bool opened = false;
    preview.set_open_link([&](const fs::path& path, const std::string& fragment) {
        opened = path == root / "other one.md" && fragment == "anchor";
    });
    follow(view, "Open another");
    check(opened, "decoded relative Markdown link routed to editor");
    mermaid_fences(preview, view);
    mermaid_resize(preview, view, GTK_WINDOW(window));

    Document table_doc;
    table_doc.replace(0, 0,
        "| Right | Center | Details |\n| ---: | :---: | :--- |\n"
        "| 123456 | **Wide label** | Alpha line [link](#table-end) with a long description that "
        "continues across multiple visual lines inside this cell and ends with a final note. |\n"
        "| 27 | 界 | Short row |\n| 910 |\n"
        "| 83 | Picture | Before image ![a small image](" + (root / "test.png").string() +
        ") the text after it wraps within the column and ends with this caption. |\n\n## Table end\n");
    gtk_window_resize(GTK_WINDOW(window), 460, 400);
    const auto resize_deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND;
    while (gtk_widget_get_allocated_width(GTK_WIDGET(view)) > 500) {
        check(g_get_monotonic_time() < resize_deadline, "narrow preview allocation");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
    preview.show(table_doc.snapshot());
    wait(preview);
    wait_for_layout(view);
    // GtkTextBuffer is complete before the next GtkTextView layout/paint.
    bool painted = false;
    auto draw = g_signal_connect_after(view, "draw", G_CALLBACK(+[](GtkWidget*, cairo_t*, bool* seen) -> gboolean {
        *seen = true;
        return FALSE;
    }), &painted);
    gtk_widget_queue_draw(GTK_WIDGET(view));
    const auto paint_deadline = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;
    while (!painted) {
        check(g_get_monotonic_time() < paint_deadline, "narrow preview paint");
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(500);
    }
    g_signal_handler_disconnect(view, draw);
    const auto alpha = location(view, "Alpha line");
    const auto final = location(view, "note.");
    const auto next_row = location(view, "Short row");
    check(final.y > alpha.y && next_row.y > final.y, "wide cells wrap before the next row");
    check(alpha.x == next_row.x && final.x >= alpha.x, "wrapped cells keep their own column");
    check(location(view, "caption.").y > location(view, "Before image").y, "prose wraps around a table image");
    gtk_text_buffer_get_start_iter(gtk_text_view_get_buffer(view), &iter);
    int table_images = 0;
    do {
        if (gtk_text_iter_get_pixbuf(&iter)) ++table_images;
    } while (gtk_text_iter_forward_char(&iter));
    check(table_images == 1, "wrapped image cell embeds a single image");
    check(location(view, "Details").x == alpha.x, "heading and styled data share the column");
    check(location(view, "123456", true).x == location(view, "27", true).x,
          "right alignment is based on actual text width");
    const auto wide_center = location(view, "Wide label").x + location(view, "Wide label", true).x;
    const auto small_center = location(view, "界").x + location(view, "界", true).x;
    check(std::abs(wide_center - small_center) <= 2, "bold and wide Unicode text align to the same center");
    has_tag(view, "Wide label", "md-strong");
    follow(view, "link");
    buffer = gtk_text_view_get_buffer(view);
    gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));
    const auto table_end = find(view, "Table end");
    check(gtk_text_iter_equal(&iter, &table_end), "links in wrapped table cells remain active");

    // A reference can be defined well beyond the size of a large-file page
    // when the document itself fits the ordinary preview budget.
    std::string reference = "[Start here][later]\n\n";
    for (int i = 0; i < 1000; ++i)
        reference += "A regular paragraph of text that leaves room for selecting formatted words.\n\n";
    reference += "## Far destination\n\n[later]: #far-destination\n";
    Document regular;
    regular.replace(0, 0, reference);
    preview.show(regular.snapshot());
    wait(preview);
    follow(view, "Start here");
    buffer = gtk_text_view_get_buffer(view);
    gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));
    heading = find(view, "Far destination");
    check(gtk_text_iter_equal(&iter, &heading), "far reference resolved across source chunks");
    auto end = heading;
    gtk_text_iter_forward_chars(&end, 15);
    gtk_text_buffer_select_range(buffer, &heading, &end);
    auto* clipboard = gtk_widget_get_clipboard(GTK_WIDGET(view), GDK_SELECTION_CLIPBOARD);
    gtk_text_buffer_copy_clipboard(buffer, clipboard);
    auto* copied = gtk_clipboard_wait_for_text(clipboard);
    check(g_strcmp0(copied, "Far destination") == 0, "copy selected formatted text");
    g_free(copied);

    const auto huge = root / "large.md";
    std::uint64_t length = (std::uint64_t{5} << 30) + 1000;
    int fd = open(huge.c_str(), O_CREAT | O_RDWR, 0600);
    check(fd >= 0 && ftruncate(fd, length) == 0, "create large sparse Markdown");
    std::string head = "# First marker\n\n";
    std::string middle = "\n\n# Next marker\n\n";
    std::string tail = "\n\n# Last marker\n";
    check(pwrite(fd, head.data(), head.size(), 0) == (ssize_t)head.size(), "write first page");
    check(pwrite(fd, middle.data(), middle.size(), 8192 + 30) == (ssize_t)middle.size(), "write second page");
    check(pwrite(fd, tail.data(), tail.size(), length - tail.size()) == (ssize_t)tail.size(), "write last page");
    close(fd);
    Document large;
    large.open(huge);
    preview.show(large.snapshot());
    wait(preview);
    check(rendered(view).find("First marker") != std::string::npos, "first page displayed");
    auto* next = named(preview.widget(), "markdown-next");
    auto* prev = named(preview.widget(), "markdown-previous");
    check(gtk_widget_get_visible(next) && !gtk_widget_get_sensitive(prev), "first page controls");
    gtk_button_clicked(GTK_BUTTON(next));
    wait(preview);
    check(rendered(view).find("Next marker") != std::string::npos, "second page displayed");
    gtk_button_clicked(GTK_BUTTON(prev));
    wait(preview);
    has_tag(view, "First marker", "md-h1");
    preview.show(large.snapshot(), length);
    wait(preview);
    has_tag(view, "Last marker", "md-h1");
    check(!gtk_widget_get_sensitive(next) && gtk_widget_get_sensitive(prev), "last page controls");

    Document many;
    std::string lines;
    for (int i = 0; i < 20000; ++i) lines += "- A **bold** item\n";
    many.replace(0, 0, lines);
    preview.show(many.snapshot());
    wait(preview);
    check(gtk_widget_get_visible(next), "dense small file uses bounded pages");
    // A worker may see a shorter backing file than the open snapshot.
    const auto changed = root / "changed.md";
    std::ofstream(changed) << "# original";
    Document stale;
    stale.open(changed);
    fs::resize_file(changed, 0);
    preview.show(stale.snapshot());
    wait(preview);
    auto* status = named(preview.widget(), "markdown-status");
    check(std::string(gtk_label_get_text(GTK_LABEL(status))).find("shortened") != std::string::npos,
          "read failure shown without losing the preview widget");

    doc.replace(0, doc.size(), "# Updated\n");
    preview.show(many.snapshot());
    preview.show(large.snapshot(), length);
    preview.clear();
    preview.show(doc.snapshot());
    wait(preview);
    check(rendered(view) == "Updated", "superseded snapshots cannot replace latest text");

    // Interactive checklists and in-place block editing in Preview (including >5 GiB offsets).
    Document interactive;
    interactive.replace(0, 0, "# Notes\n\n- [ ] First task\n- [x] Second task\n\nPlain paragraph.\n");
    preview.set_on_edit([&](std::uint64_t offset, std::uint64_t erase_len, std::string_view inserted, bool) {
        interactive.replace(offset, erase_len, inserted);
    });
    preview.show(interactive.snapshot());
    wait(preview);
    auto* ibuf = gtk_text_view_get_buffer(view);
    // Toggle first checkbox via Space key on the checkbox glyph (in-place without rebuilding buffer).
    auto task1 = find(view, "☐");
    gtk_text_buffer_place_cursor(ibuf, &task1);
    auto* space = gdk_event_new(GDK_KEY_PRESS);
    space->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(GTK_WIDGET(view))));
    space->key.keyval = GDK_KEY_space;
    gboolean handled = FALSE;
    g_signal_emit_by_name(view, "key-press-event", &space->key, &handled);
    check(handled, "Space toggles task checkbox");
    check(gtk_text_view_get_buffer(view) == ibuf, "toggling checkbox keeps existing buffer");
    check(interactive.read(0, interactive.size()) == "# Notes\n\n- [x] First task\n- [x] Second task\n\nPlain paragraph.\n",
          "toggling checkbox updates document byte directly");
    // Toggle second checkbox back to unchecked.
    auto task2 = find(view, "Second task");
    gtk_text_iter_backward_chars(&task2, 3);
    gtk_text_buffer_place_cursor(ibuf, &task2);
    handled = FALSE;
    g_signal_emit_by_name(view, "key-press-event", &space->key, &handled);
    gdk_event_free(space);
    check(handled, "Space unchecks second checkbox");
    check(interactive.read(0, interactive.size()) == "# Notes\n\n- [x] First task\n- [ ] Second task\n\nPlain paragraph.\n",
          "unchecking updates document byte directly");

    // Inline block editing: press Return on Plain paragraph -> edit live -> Escape commits surgically.
    auto para = find(view, "Plain paragraph.");
    gtk_text_buffer_place_cursor(ibuf, &para);
    auto* ret = gdk_event_new(GDK_KEY_PRESS);
    ret->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(GTK_WIDGET(view))));
    ret->key.keyval = GDK_KEY_Return;
    handled = FALSE;
    g_signal_emit_by_name(view, "key-press-event", &ret->key, &handled);
    gdk_event_free(ret);
    check(handled && preview.editing(), "Return opens inline block editor");
    auto* inline_ed = GTK_TEXT_VIEW(named(preview.widget(), "markdown-inline-editor"));
    check(inline_ed && gtk_text_view_get_editable(inline_ed), "inline editor is editable");
    auto* ebuf = gtk_text_view_get_buffer(inline_ed);
    gtk_text_buffer_set_text(ebuf, "Updated **bold** paragraph.\n\n- [ ] Added task", -1);
    check(interactive.read(0, interactive.size()).find("Updated **bold** paragraph.\n\n- [ ] Added task") != std::string::npos,
          "inline edits sync live into document");
    preview.commit_edit();
    check(!preview.editing(), "commit closes inline editor");
    check(gtk_text_view_get_buffer(view) == ibuf, "surgical commit preserves preview buffer");
    has_tag(view, "bold", "md-strong");
    check(rendered(view).find("Added task") != std::string::npos, "newly added task rendered in place");
    // Toggle the newly added task right away!
    auto added = find(view, "Added task");
    gtk_text_iter_backward_chars(&added, 3);
    gtk_text_buffer_place_cursor(ibuf, &added);
    auto* space2 = gdk_event_new(GDK_KEY_PRESS);
    space2->key.window = GDK_WINDOW(g_object_ref(gtk_widget_get_window(GTK_WIDGET(view))));
    space2->key.keyval = GDK_KEY_space;
    handled = FALSE;
    g_signal_emit_by_name(view, "key-press-event", &space2->key, &handled);
    gdk_event_free(space2);
    check(handled && interactive.read(0, interactive.size()).find("- [x] Added task") != std::string::npos,
          "newly added task checkbox is immediately interactive");

    // Workspace::rename_file tests (.txt <-> .md, collision protection, invalid names).
    {
        slate::Workspace ws(root);
        auto txt = ws.create_file(root, "idea.txt");
        auto md = ws.rename_file(txt, "idea.md");
        check(md == root / "idea.md" && fs::exists(md) && !fs::exists(txt), "rename .txt to .md");
        auto back = ws.rename_file(md, "idea.txt");
        check(back == txt && fs::exists(txt) && !fs::exists(md), "rename .md back to .txt");
        auto other = ws.create_file(root, "taken.md");
        bool threw = false;
        try { ws.rename_file(txt, "taken.md"); } catch (const std::exception&) { threw = true; }
        check(threw && fs::exists(txt) && fs::exists(other), "rename refuses to overwrite existing file");
    }

    preview.set_on_edit({});
    preview.show(large.snapshot());
    gtk_widget_destroy(window);
    for (int i = 0; i < 40; ++i) { g_main_context_iteration(nullptr, FALSE); g_usleep(1000); }
}
} // namespace

int main(int argc, char** argv) {
    if (!gtk_init_check(&argc, &argv)) return 77;
    try { exercise(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
