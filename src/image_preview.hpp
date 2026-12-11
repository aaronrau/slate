#pragma once

#include "document.hpp"

#include <gtk/gtk.h>
#include <functional>
#include <memory>
#include <string>

namespace slate {

struct Palette;

class ImagePreview {
public:
    ImagePreview();
    ~ImagePreview();
    ImagePreview(const ImagePreview&) = delete;
    ImagePreview& operator=(const ImagePreview&) = delete;

    GtkWidget* widget() const;
    void set_palette(const Palette& palette);
    void show(Document snapshot);
    void clear();
    void focus();
    std::string status_summary() const;

    // Interactive / test / benchmark helpers.
    void zoom_in();
    void zoom_out();
    void zoom_fit();
    void zoom_actual();
    double zoom_level() const;

    std::function<void()> on_status_change;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace slate
