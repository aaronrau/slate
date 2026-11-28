package org.slate.editor;

import android.content.ContentResolver;
import android.content.Context;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.webkit.*;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.function.Consumer;

final class HtmlPreviewPane extends WebView {
    static final int LIMIT = 16 * 1024 * 1024;
    private static final String HOST = "slate.invalid";
    private static final Map<String, String> HEADERS;
    static {
        Map<String, String> headers = new HashMap<>();
        headers.put("Content-Security-Policy", "default-src 'none'; img-src 'self' data:; " +
            "style-src 'self' 'unsafe-inline' data:; font-src 'self' data:; base-uri 'self'; form-action 'none'");
        headers.put("Cache-Control", "no-store");
        headers.put("X-Content-Type-Options", "nosniff");
        HEADERS = Collections.unmodifiableMap(headers);
    }
    private static final byte[] EMPTY = new byte[0];

    private record Page(Uri url, Uri tree, byte[] bytes) {
        Uri resolve(Uri target) {
            if (tree == null || !"https".equals(target.getScheme()) || !HOST.equals(target.getAuthority())) return null;
            List<String> parts = target.getPathSegments();
            if (parts.size() < 2 || !parts.get(0).equals(url.getPathSegments().get(0))) return null;
            for (String part : parts.subList(1, parts.size())) {
                if (Workspace.invalidName(part) != null) return null;
            }
            String id = DirectoryIndex.childPrefix(DocumentsContract.getTreeDocumentId(tree)) +
                String.join("/", parts.subList(1, parts.size()));
            return DocumentsContract.buildDocumentUriUsingTree(tree, id);
        }
    }
    private volatile Page page;
    private int generation;

    HtmlPreviewPane(Context context, Consumer<Uri> openLink) {
        super(context);
        ContentResolver resolver = context.getContentResolver();
        getSettings().setJavaScriptEnabled(false);
        getSettings().setAllowFileAccess(false);
        getSettings().setAllowContentAccess(false);
        getSettings().setBlockNetworkLoads(true);
        getSettings().setUseWideViewPort(true);
        getSettings().setLoadWithOverviewMode(true);
        getSettings().setBuiltInZoomControls(true);
        getSettings().setDisplayZoomControls(false);
        setWebViewClient(new WebViewClient() {
            @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                Page current = page;
                Uri target = request.getUrl();
                if (current == null || !request.isForMainFrame()) return true;
                if (target.getFragment() != null && current.url.equals(target.buildUpon().fragment(null).build())) return false;
                if (request.hasGesture() && isHtml(target.getLastPathSegment())) {
                    Uri document = current.resolve(target);
                    if (document != null && !current.url.equals(target)) openLink.accept(document);
                }
                return true;
            }

            @Override public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
                Page current = page;
                Uri target = request.getUrl();
                if (current != null && request.getMethod().equals("GET")) {
                    if (current.url.equals(target.buildUpon().fragment(null).build()) && request.isForMainFrame())
                        return response("text/html", current.bytes == null ? "UTF-8" : null, new ByteArrayInputStream(
                            current.bytes == null ? "<p>HTML previews support files up to 16 MiB. Switch to Source to edit this file.</p>"
                                .getBytes(java.nio.charset.StandardCharsets.UTF_8) : current.bytes));
                    if (!request.isForMainFrame()) {
                        Uri file = current.resolve(target);
                        String mime = assetType(target.getLastPathSegment());
                        if (file != null && mime != null) {
                            try {
                                InputStream stream = resolver.openInputStream(file);
                                if (stream != null) return response(mime, null, stream);
                            } catch (IOException | RuntimeException ignored) { /* Missing or ungranted asset. */ }
                        }
                    }
                }
                return new WebResourceResponse("text/plain", "UTF-8", 404, "Not found", Collections.emptyMap(),
                    new ByteArrayInputStream(EMPTY));
            }
        });
    }

    static boolean isHtml(String name) {
        if (name == null) return false;
        String lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".html") || lower.endsWith(".htm");
    }

    private static String assetType(String name) {
        if (name == null || !name.contains(".")) return null;
        String extension = name.substring(name.lastIndexOf('.') + 1).toLowerCase(Locale.ROOT);
        String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension);
        if (mime != null && (mime.equals("text/css") || mime.startsWith("image/") || mime.startsWith("font/"))) return mime;
        return switch (extension) {
            case "woff", "woff2", "ttf", "otf" -> "font/" + extension;
            default -> null;
        };
    }

    private static WebResourceResponse response(String mime, String encoding, InputStream bytes) {
        return new WebResourceResponse(mime, encoding, 200, "OK", HEADERS, bytes);
    }

    void render(Uri document, String name, List<Workspace.Scope> folders, byte[] bytes) {
        Uri granted = null;
        String relative = "";
        int closest = -1;
        if (document != null) for (Workspace.Scope folder : folders) {
            Uri tree = folder.workspace().tree;
            List<String> path = Workspace.externalPath(tree, document);
            if (path.isEmpty()) continue;
            String prefix = DirectoryIndex.childPrefix(path.get(0));
            if (prefix.length() <= closest) continue;
            closest = prefix.length();
            relative = path.get(path.size() - 1).substring(closest);
            granted = tree;
        }
        Uri.Builder url = new Uri.Builder().scheme("https").authority(HOST).appendPath(Integer.toString(++generation));
        if (granted == null) url.appendPath(name);
        else for (String part : relative.split("/")) url.appendPath(part);
        Page next = new Page(url.build(), granted, bytes);
        stopLoading();
        page = next;
        loadUrl(next.url.toString());
        clearHistory();
    }
}
