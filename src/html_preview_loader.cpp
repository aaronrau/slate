#include "html_preview.hpp"

#include <gmodule.h>

#include <stdexcept>
#include <utility>

namespace slate {

std::unique_ptr<HtmlPreview> HtmlPreview::create(OpenLink open_link) {
    using Factory = HtmlPreview* (*)(OpenLink);
    static const auto factory = [] {
        g_autofree char* executable = g_file_read_link("/proc/self/exe", nullptr);
        if (!executable) throw std::runtime_error("Could not locate the HTML preview module.");
        const auto bin = std::filesystem::path(executable).parent_path();
        const auto installed = bin / SLATE_HTML_PREVIEW_PATH;
        const auto build = bin / installed.filename();
        const auto& module_path = g_file_test(build.c_str(), G_FILE_TEST_IS_REGULAR) ? build : installed;
        auto* module = g_module_open(module_path.c_str(), G_MODULE_BIND_LOCAL);
        if (!module) throw std::runtime_error(std::string("Could not load HTML Preview: ") + g_module_error());
        gpointer symbol = nullptr;
        if (!g_module_symbol(module, "slate_create_html_preview", &symbol)) {
            g_module_close(module);
            throw std::runtime_error("Could not initialize the HTML preview module.");
        }
        g_module_make_resident(module);
        g_module_close(module);
        return reinterpret_cast<Factory>(symbol);
    }();
    return std::unique_ptr<HtmlPreview>(factory(std::move(open_link)));
}

} // namespace slate
