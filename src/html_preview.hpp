#pragma once

#include "document.hpp"

#include <gtk/gtk.h>
#include <functional>
#include <memory>
#include <string>

namespace slate {

class HtmlPreview {
public:
    using OpenLink = std::function<void(const std::filesystem::path&, const std::string&)>;

    static std::unique_ptr<HtmlPreview> create(OpenLink open_link);
    virtual ~HtmlPreview() = default;

    virtual GtkWidget* widget() const = 0;
    virtual void show(const Document& document, const std::string& fragment, bool reload = false) = 0;
    virtual void clear() = 0;
    virtual void copy() const = 0;
    virtual void select_all() const = 0;
};

} // namespace slate
