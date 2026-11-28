#include "html_preview.hpp"

#include <gmodule.h>
#include <webkit2/webkit2.h>

#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace slate {
namespace {

class WebKitPreview final : public HtmlPreview {
public:
    explicit WebKitPreview(OpenLink open_link);
    ~WebKitPreview() override;
    GtkWidget* widget() const override { return view_; }
    void show(const Document& document, const std::string& fragment, bool reload) override;
    void clear() override;
    void copy() const override;
    void select_all() const override;

private:
    GtkWidget* view_;
    OpenLink open_link_;
    std::optional<Document> displayed_;
    std::string page_uri_;
    std::string pending_uri_;
    bool allow_navigation(const char* uri, bool clicked);
    void open_clicked_file(const char* uri);
};

WebKitPreview::WebKitPreview(OpenLink open_link) : open_link_(std::move(open_link)) {
    auto* settings = webkit_settings_new_with_settings("enable-javascript", FALSE,
        "enable-dns-prefetching", FALSE, "enable-page-cache", FALSE, nullptr);
    if (g_strcmp0(g_getenv("GDK_GL"), "disable") == 0)
        webkit_settings_set_hardware_acceleration_policy(settings, WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER);
    auto* context = webkit_web_context_new_ephemeral();
    view_ = GTK_WIDGET(g_object_new(WEBKIT_TYPE_WEB_VIEW, "settings", settings, "web-context", context,
        "default-content-security-policy", "default-src 'none'; style-src file: data: 'unsafe-inline'; "
        "img-src file: data:; font-src file: data:; media-src file: data:; form-action 'none'; base-uri file:",
        nullptr));
    g_object_unref(context);
    g_object_unref(settings);
    g_object_ref_sink(view_);
    g_signal_connect(view_, "decide-policy", G_CALLBACK(+[](WebKitWebView*, WebKitPolicyDecision* decision,
            WebKitPolicyDecisionType type, gpointer data) -> gboolean {
        if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
            auto* response = WEBKIT_RESPONSE_POLICY_DECISION(decision);
            if (webkit_response_policy_decision_is_mime_type_supported(response)) return FALSE;
            webkit_policy_decision_ignore(decision);
            return TRUE;
        }
        auto* self = static_cast<WebKitPreview*>(data);
        auto* action = webkit_navigation_policy_decision_get_navigation_action(
            WEBKIT_NAVIGATION_POLICY_DECISION(decision));
        const char* uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
        const bool clicked = webkit_navigation_action_get_navigation_type(action) == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED;
        if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && self->allow_navigation(uri, clicked))
            return FALSE;
        webkit_policy_decision_ignore(decision);
        if (clicked && uri && !self->page_uri_.empty()) self->open_clicked_file(uri);
        return TRUE;
    }), this);
    g_signal_connect(view_, "context-menu", G_CALLBACK(+[](WebKitWebView*, WebKitContextMenu*,
            GdkEvent*, WebKitHitTestResult*, gpointer) -> gboolean { return TRUE; }), nullptr);
    g_signal_connect(view_, "load-failed", G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent,
            const char*, GError* error, WebKitPreview* self) -> gboolean {
        if (!g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED))
            self->displayed_.reset();
        return FALSE;
    }), this);
    g_signal_connect(view_, "web-process-terminated", G_CALLBACK(+[](WebKitWebView*,
            WebKitWebProcessTerminationReason, WebKitPreview* self) {
        self->displayed_.reset();
    }), this);
}

WebKitPreview::~WebKitPreview() {
    g_signal_handlers_disconnect_by_data(view_, this);
    gtk_widget_destroy(view_);
    g_object_unref(view_);
}

bool WebKitPreview::allow_navigation(const char* uri, bool clicked) {
    if (!uri) return false;
    if (!clicked && pending_uri_ == uri) {
        pending_uri_.clear();
        return true;
    }
    if (!clicked || page_uri_.empty()) return false;
    std::string_view target(uri);
    const auto hash = target.find('#');
    return hash != target.npos && target.substr(0, hash) == page_uri_;
}

void WebKitPreview::open_clicked_file(const char* uri) {
    std::string_view target(uri);
    const auto hash = target.find('#');
    const std::string file_uri(target.substr(0, hash));
    g_autofree char* host = nullptr;
    g_autofree char* file = g_filename_from_uri(file_uri.c_str(), &host, nullptr);
    if (file && !host)
        open_link_(file, hash == target.npos ? "" : std::string(target.substr(hash + 1)));
}

void WebKitPreview::show(const Document& document, const std::string& fragment, bool reload) {
    if (!reload && fragment.empty() && displayed_ && document.shares_content(*displayed_) &&
        document.path() == displayed_->path()) return;

    auto* view = WEBKIT_WEB_VIEW(view_);
    webkit_web_view_stop_loading(view);
    constexpr std::size_t limit = 16 * 1024 * 1024;
    const auto size = document.size();
    if (size > limit) {
        displayed_.emplace(document.snapshot());
        page_uri_.clear();
        pending_uri_ = "about:blank";
        webkit_web_view_load_plain_text(view, "HTML previews support files up to 16 MiB. Switch to Source to edit this file.");
        return;
    }
    g_autofree char* uri = g_filename_to_uri(document.path().c_str(), nullptr, nullptr);
    if (!uri) throw std::runtime_error("Could not open this path in HTML Preview.");
    page_uri_ = uri;
    pending_uri_ = page_uri_;
    if (!fragment.empty()) pending_uri_ += '#' + fragment;
    const bool reload_file = reload && displayed_ && !displayed_->dirty() &&
        g_strcmp0(webkit_web_view_get_uri(view), pending_uri_.c_str()) == 0;
    if (document.dirty()) {
        g_autofree auto* text = static_cast<char*>(g_malloc(size));
        const auto length = document.read_into(0, text, size);
        auto* bytes = g_bytes_new_take(g_steal_pointer(&text), length);
        displayed_.emplace(document.snapshot());
        webkit_web_view_load_bytes(view, bytes, "text/html", "UTF-8", pending_uri_.c_str());
        g_bytes_unref(bytes);
    } else {
        displayed_.emplace(document.snapshot());
        if (reload_file) webkit_web_view_reload_bypass_cache(view);
        else webkit_web_view_load_uri(view, pending_uri_.c_str());
    }
}

void WebKitPreview::clear() {
    auto* view = WEBKIT_WEB_VIEW(view_);
    webkit_web_view_stop_loading(view);
    displayed_.reset();
    page_uri_.clear();
    pending_uri_ = "about:blank";
    webkit_web_view_load_uri(view, pending_uri_.c_str());
}

void WebKitPreview::copy() const {
    webkit_web_view_execute_editing_command(WEBKIT_WEB_VIEW(view_), WEBKIT_EDITING_COMMAND_COPY);
}

void WebKitPreview::select_all() const {
    webkit_web_view_execute_editing_command(WEBKIT_WEB_VIEW(view_), WEBKIT_EDITING_COMMAND_SELECT_ALL);
}

} // namespace

extern "C" G_MODULE_EXPORT HtmlPreview* slate_create_html_preview(HtmlPreview::OpenLink open_link) {
    return new WebKitPreview(std::move(open_link));
}

} // namespace slate
