#pragma once

#include "mermaid_renderer.hpp"

#include <gtk/gtk.h>

namespace slate {

// Each diagram widget shares the artwork and owns its interaction state.
GtkWidget* mermaid_view_new(MermaidImage image, int available_width);
bool mermaid_view_is(GtkWidget* widget);
bool mermaid_view_set_image(GtkWidget* widget, MermaidImage image, int available_width);
bool mermaid_view_resize(GtkWidget* widget, int available_width);

} // namespace slate
