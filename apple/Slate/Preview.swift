import SwiftUI
import WebKit

struct PreviewContent: Equatable {
    private enum Key: Equatable {
        case revision(Int)
        case text(String)
    }

    private let key: Key
    let dark: Bool
    let colors: [String: String]
    // The base text size in CSS pixels; nil keeps the stylesheet's 1rem.
    let fontSize: Double?
    let editable: Bool
    let markdown: () -> String

    init(_ page: TextPage, _ palette: Appearance, fontSize: Double? = nil, editable: Bool = true) {
        let text = page.text
        self.key = .text(text)
        self.dark = palette.dark
        self.fontSize = fontSize
        self.editable = editable
        self.colors = Dictionary(uniqueKeysWithValues: Ink.allCases.map { ($0.rawValue, palette.hex($0)) })
        self.markdown = { text }
    }

    init(_ revision: Int, _ palette: Appearance, editable: Bool, fontSize: Double? = nil, markdown: @escaping () -> String) {
        self.key = .revision(revision)
        self.dark = palette.dark
        self.fontSize = fontSize
        self.editable = editable
        self.colors = Dictionary(uniqueKeysWithValues: Ink.allCases.map { ($0.rawValue, palette.hex($0)) })
        self.markdown = markdown
    }

    func sameSource(as other: PreviewContent) -> Bool {
        key == other.key
    }

    static func == (lhs: PreviewContent, rhs: PreviewContent) -> Bool {
        lhs.key == rhs.key && lhs.dark == rhs.dark && lhs.colors == rhs.colors &&
            lhs.fontSize == rhs.fontSize && lhs.editable == rhs.editable
    }
}

private final class WeakScriptMessageHandler: NSObject, WKScriptMessageHandler {
    weak var target: WKScriptMessageHandler?
    init(_ target: WKScriptMessageHandler) { self.target = target }
    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
        target?.userContentController(controller, didReceive: message)
    }
}

final class PreviewController: NSObject, WKNavigationDelegate, WKScriptMessageHandler {
    private var ready = false
    private var restartAttempted = false
    private var pending: PreviewContent?
    private var displayed: PreviewContent?
    var onEdit: ((Int, Int, String, Bool) -> Void)?
    private let entry = Bundle.main.url(forResource: "index", withExtension: "html", subdirectory: "preview")

    func makeView() -> WKWebView {
        let config = WKWebViewConfiguration()
        config.websiteDataStore = .nonPersistent()
        config.userContentController.add(WeakScriptMessageHandler(self), name: "slateEdit")
        let view = WKWebView(frame: .zero, configuration: config)
        view.navigationDelegate = self
        if let entry {
            view.loadFileURL(entry, allowingReadAccessTo: entry.deletingLastPathComponent())
        } else {
            view.loadHTMLString("<p>Preview resources could not be loaded.</p>", baseURL: nil)
        }
        return view
    }

    func update(_ view: WKWebView, _ content: PreviewContent, onEdit: ((Int, Int, String, Bool) -> Void)? = nil) {
        if let onEdit { self.onEdit = onEdit }
        pending = content
        render(view)
    }

    func dismantle(_ view: WKWebView) {
        view.configuration.userContentController.removeScriptMessageHandler(forName: "slateEdit")
    }

    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
        guard message.name == "slateEdit",
              let body = message.body as? [String: Any],
              let offset = (body["offset"] as? NSNumber)?.intValue,
              let erase = (body["erase"] as? NSNumber)?.intValue,
              let text = body["text"] as? String else { return }
        let coalesce = body["coalesce"] as? Bool ?? false
        onEdit?(offset, erase, text, coalesce)
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        ready = true
        displayed = nil
        render(webView)
    }

    func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
        ready = false
        guard !restartAttempted, let entry else { return }
        restartAttempted = true
        webView.loadFileURL(entry, allowingReadAccessTo: entry.deletingLastPathComponent())
    }

    private func render(_ view: WKWebView) {
        guard ready, let pending, pending != displayed else { return }
        let restyleOnly = displayed?.sameSource(as: pending) == true
        displayed = pending
        var palette: [String: Any] = pending.colors
        palette["dark"] = pending.dark
        palette["editable"] = pending.editable
        if let fontSize = pending.fontSize { palette["fontSize"] = fontSize }
        if restyleOnly {
            view.callAsyncJavaScript("await window.slatePreview.render(null, palette); return true;",
                                     arguments: ["palette": palette],
                                     in: nil, in: .page, completionHandler: nil)
        } else {
            view.callAsyncJavaScript("await window.slatePreview.render(markdown, palette); return true;",
                                     arguments: ["markdown": pending.markdown(), "palette": palette],
                                     in: nil, in: .page, completionHandler: nil)
        }
    }

    func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction,
                 decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
        let url = action.request.url
        // Only the bundled renderer and its same-page anchors can be top-level pages.
        let local = url?.isFileURL == true && url?.standardizedFileURL.path == entry?.standardizedFileURL.path
        decisionHandler(local || (entry == nil && url?.absoluteString == "about:blank") ? .allow : .cancel)
    }
}

#if os(macOS)
struct PreviewView: NSViewRepresentable {
    let content: PreviewContent
    let onEdit: (Int, Int, String, Bool) -> Void
    func makeCoordinator() -> PreviewController { PreviewController() }
    func makeNSView(context: Context) -> WKWebView { context.coordinator.makeView() }
    func updateNSView(_ view: WKWebView, context: Context) { context.coordinator.update(view, content, onEdit: onEdit) }
    static func dismantleNSView(_ view: WKWebView, coordinator: PreviewController) { coordinator.dismantle(view) }
}
#else
struct PreviewView: UIViewRepresentable {
    let content: PreviewContent
    let onEdit: (Int, Int, String, Bool) -> Void
    func makeCoordinator() -> PreviewController { PreviewController() }
    func makeUIView(context: Context) -> WKWebView { context.coordinator.makeView() }
    func updateUIView(_ view: WKWebView, context: Context) { context.coordinator.update(view, content, onEdit: onEdit) }
    static func dismantleUIView(_ view: WKWebView, coordinator: PreviewController) { coordinator.dismantle(view) }
}
#endif
