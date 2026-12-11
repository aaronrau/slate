#pragma once

#include "document.hpp"

#include <gtk/gtk.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace slate {

struct Palette;

class CsvPreview {
public:
    CsvPreview();
    ~CsvPreview();
    CsvPreview(const CsvPreview&) = delete;
    CsvPreview& operator=(const CsvPreview&) = delete;

    GtkWidget* widget() const;
    void set_palette(const Palette& palette);
    void show(Document snapshot, std::uint64_t source_offset = 0);
    void clear();
    void focus();
    void copy() const;
    void select_all();
    std::string status_summary() const;

    // Benchmark / diagnostics hooks (read-only).
    void set_ascii_fast_path(bool enabled);
    void scroll_to_row(std::uint64_t data_row);
    void scroll_to_offset(std::uint64_t byte_offset);
    void scroll_horizontal(double x);

    std::function<void()> on_status_change;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace slate
