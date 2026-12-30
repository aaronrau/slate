package org.slate.editor;

import android.annotation.SuppressLint;
import android.content.ContentResolver;
import android.content.Context;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.webkit.*;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.URI;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

@SuppressLint("SetJavaScriptEnabled")
final class PreviewPane extends WebView {
    private static final String PAGE = "file:///android_asset/preview/index.html";
    private static final String ASSET_HOST = "slate-asset.invalid";
    private static final byte[] EMPTY = new byte[0];
    private static final Map<String, String> ASSET_HEADERS;
    static {
        Map<String, String> headers = new HashMap<>();
        headers.put("Cache-Control", "no-store");
        headers.put("X-Content-Type-Options", "nosniff");
        ASSET_HEADERS = Collections.unmodifiableMap(headers);
    }

    interface EditListener {
        void onPreviewEdit(long byteOffset, long eraseBytes, String inserted, boolean coalesce);
    }

    interface LinkListener {
        void onOpenLocal(Uri target, String fragment);
        void onOpenExternal(String url);
        void onLinkMessage(String message);
    }

    private record AssetScope(Uri document, Uri baseUrl, Uri docUrl, Uri tree) {
        Uri resolveUrl(Uri target) {
            if (tree == null || baseUrl == null || !"https".equals(target.getScheme())
                || !ASSET_HOST.equals(target.getAuthority())) return null;
            List<String> parts = target.getPathSegments();
            List<String> baseParts = baseUrl.getPathSegments();
            if (parts.size() < 2 || baseParts.isEmpty() || !parts.get(0).equals(baseParts.get(0))) return null;
            for (String part : parts.subList(1, parts.size())) {
                if (Workspace.invalidName(part) != null) return null;
            }
            String id = DirectoryIndex.childPrefix(DocumentsContract.getTreeDocumentId(tree))
                + String.join("/", parts.subList(1, parts.size()));
            return DocumentsContract.buildDocumentUriUsingTree(tree, id);
        }

        Uri resolveRelative(String relativePath) {
            if (docUrl == null || relativePath == null) return null;
            int q = relativePath.indexOf('?');
            String pathOnly = q >= 0 ? relativePath.substring(0, q) : relativePath;
            try {
                URI resolved = URI.create(docUrl.toString()).resolve(pathOnly);
                return resolveUrl(Uri.parse(resolved.toString()));
            } catch (IllegalArgumentException ignored) {
                try {
                    String encoded = pathOnly.replace(" ", "%20");
                    URI resolved = URI.create(docUrl.toString()).resolve(encoded);
                    return resolveUrl(Uri.parse(resolved.toString()));
                } catch (IllegalArgumentException stillBad) {
                    return null;
                }
            }
        }
    }

    private final EditListener editListener;
    private final LinkListener linkListener;
    private volatile AssetScope scope;
    private int generation;
    private String pendingSource;
    private Appearance pendingTheme;
    private boolean pendingEditable;
    private String pendingFragment;
    private boolean ready;

    PreviewPane(Context context, EditListener editListener, LinkListener linkListener) {
        super(context);
        this.editListener = editListener;
        this.linkListener = linkListener;
        ContentResolver resolver = context.getContentResolver();
        setFocusable(true);
        setFocusableInTouchMode(true);
        getSettings().setJavaScriptEnabled(true);
        getSettings().setAllowContentAccess(false);
        getSettings().setAllowFileAccess(false);
        getSettings().setBlockNetworkLoads(true);
        addJavascriptInterface(new HostBridge(), "slateHost");
        setWebViewClient(new WebViewClient() {
            @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                return !request.getUrl().toString().startsWith(PAGE + "#");
            }

            @Override public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest req) {
                Uri uri = req.getUrl();
                String path = uri.getPath();
                if ("file".equals(uri.getScheme()) && path != null
                    && path.startsWith("/android_asset/preview/") && !path.contains("..")) {
                    return null;
                }
                AssetScope current = scope;
                if (current != null && "GET".equals(req.getMethod())
                    && "https".equals(uri.getScheme()) && ASSET_HOST.equals(uri.getAuthority())) {
                    String mime = imageMime(uri.getLastPathSegment());
                    Uri target = mime == null ? null : current.resolveUrl(uri);
                    if (target != null) {
                        try {
                            android.content.res.AssetFileDescriptor afd = resolver.openAssetFileDescriptor(target, "r");
                            if (afd != null) {
                                long len = afd.getLength();
                                if (len > 16L * 1024 * 1024) {
                                    afd.close();
                                } else {
                                    return new WebResourceResponse(mime, null, 200, "OK", ASSET_HEADERS, afd.createInputStream());
                                }
                            }
                        } catch (IOException | RuntimeException ignored) {
                            /* Missing or ungranted image; fall through to 404 so alt text displays. */
                        }
                    }
                    return new WebResourceResponse("text/plain", "utf-8", 404, "Not found",
                        Collections.emptyMap(), new ByteArrayInputStream(EMPTY));
                }
                return new WebResourceResponse("text/plain", "utf-8", 404, "Not found",
                    Collections.emptyMap(), new ByteArrayInputStream(EMPTY));
            }

            @Override public void onPageFinished(WebView view, String url) {
                ready = true;
                if (pendingSource != null && pendingTheme != null) {
                    String src = pendingSource;
                    Appearance t = pendingTheme;
                    boolean ed = pendingEditable;
                    String frag = pendingFragment;
                    pendingSource = null;
                    pendingTheme = null;
                    pendingFragment = null;
                    dispatchRender(src, t, ed, frag);
                }
            }
        });
        loadUrl(PAGE);
    }

    private static String imageMime(String name) {
        if (name == null || !name.contains(".")) return null;
        String ext = name.substring(name.lastIndexOf('.') + 1).toLowerCase(Locale.ROOT);
        return switch (ext) {
            case "png" -> "image/png";
            case "jpg", "jpeg" -> "image/jpeg";
            case "webp" -> "image/webp";
            case "gif" -> "image/gif";
            default -> null;
        };
    }

    private AssetScope buildScope(Uri document, List<Workspace.Scope> folders) {
        if (document == null || folders == null || folders.isEmpty()) return null;
        Uri granted = null;
        String relative = "";
        int closest = -1;
        for (Workspace.Scope folder : folders) {
            Uri tree = folder.workspace().tree;
            List<String> path = Workspace.externalPath(tree, document);
            if (path.isEmpty()) continue;
            String prefix = DirectoryIndex.childPrefix(path.get(0));
            if (prefix.length() <= closest) continue;
            closest = prefix.length();
            relative = path.get(path.size() - 1).substring(closest);
            granted = tree;
        }
        if (granted == null || relative.isEmpty()) return null;
        int gen = ++generation;
        String[] segments = relative.split("/");
        Uri.Builder docBuilder = new Uri.Builder().scheme("https").authority(ASSET_HOST).appendPath(Integer.toString(gen));
        Uri.Builder baseBuilder = new Uri.Builder().scheme("https").authority(ASSET_HOST).appendPath(Integer.toString(gen));
        for (int i = 0; i < segments.length; i++) {
            docBuilder.appendPath(segments[i]);
            if (i + 1 < segments.length) baseBuilder.appendPath(segments[i]);
        }
        baseBuilder.appendPath(""); // trailing slash so relative URLs resolve inside this folder
        return new AssetScope(document, baseBuilder.build(), docBuilder.build(), granted);
    }

    private final class HostBridge {
        @JavascriptInterface
        public void replace(long byteOffset, long eraseBytes, String inserted, boolean coalesce) {
            if (inserted == null) return;
            post(() -> {
                if (editListener != null) editListener.onPreviewEdit(byteOffset, eraseBytes, inserted, coalesce);
            });
        }

        @JavascriptInterface
        public void openLink(String href) {
            if (href == null) return;
            post(() -> handleLink(href.trim()));
        }
    }

    private void handleLink(String href) {
        if (href.isEmpty() || linkListener == null) return;
        String lower = href.toLowerCase(Locale.ROOT);
        if (lower.startsWith("https://") || lower.startsWith("http://") || lower.startsWith("mailto:")) {
            linkListener.onOpenExternal(href);
            return;
        }
        if (href.startsWith("//") || hasScheme(href)) {
            linkListener.onLinkMessage("Unsupported link address.");
            return;
        }
        int hash = href.indexOf('#');
        String relPath = hash >= 0 ? href.substring(0, hash) : href;
        String fragment = hash >= 0 ? href.substring(hash + 1) : "";
        if (relPath.isEmpty()) {
            scrollToHeading(fragment);
            return;
        }
        AssetScope current = scope;
        if (current == null) {
            linkListener.onLinkMessage("Open the containing folder to follow local links.");
            return;
        }
        Uri target = current.resolveRelative(relPath);
        if (target == null) {
            linkListener.onLinkMessage("Link points outside the granted folder.");
            return;
        }
        if (current.document != null && Workspace.documentKey(current.document).equals(Workspace.documentKey(target))) {
            scrollToHeading(fragment);
            return;
        }
        linkListener.onOpenLocal(target, fragment);
    }

    private static boolean hasScheme(String href) {
        int colon = href.indexOf(':');
        if (colon <= 0) return false;
        int slash = href.indexOf('/');
        int hash = href.indexOf('#');
        int query = href.indexOf('?');
        if ((slash >= 0 && slash < colon) || (hash >= 0 && hash < colon) || (query >= 0 && query < colon)) {
            return false;
        }
        for (int i = 0; i < colon; i++) {
            char c = href.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (i > 0 && ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'));
            if (!ok) return false;
        }
        return true;
    }

    void render(String source, Appearance theme, boolean editable, Uri document,
                List<Workspace.Scope> folders, String fragment) {
        scope = buildScope(document, folders);
        setBackgroundColor(theme.background());
        if (!ready) {
            pendingSource = source;
            pendingTheme = theme;
            pendingEditable = editable;
            pendingFragment = fragment;
            return;
        }
        pendingSource = null;
        pendingTheme = null;
        pendingFragment = null;
        dispatchRender(source, theme, editable, fragment);
    }

    private void dispatchRender(String source, Appearance theme, boolean editable, String fragment) {
        JSONObject options = theme.json();
        try {
            options.put("editable", editable);
            AssetScope current = scope;
            options.put("imageBase", current != null && current.baseUrl != null ? current.baseUrl.toString() : "");
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        String script = "window.slatePreview.render(" + JSONObject.quote(source) + "," + options + ",true)";
        if (fragment != null && !fragment.isEmpty()) {
            script += ".then(()=>window.slatePreview.scrollToHeading(" + JSONObject.quote(fragment) + "))";
        }
        evaluateJavascript(script, null);
    }

    void restyle(Appearance theme, boolean editable) {
        setBackgroundColor(theme.background());
        if (!ready) {
            pendingTheme = theme;
            pendingEditable = editable;
            return;
        }
        JSONObject options = theme.json();
        try {
            options.put("editable", editable);
            AssetScope current = scope;
            options.put("imageBase", current != null && current.baseUrl != null ? current.baseUrl.toString() : "");
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        evaluateJavascript("window.slatePreview.render(null," + options + ",true)", null);
    }

    void scrollToHeading(String fragment) {
        if (!ready) {
            pendingFragment = fragment;
            return;
        }
        evaluateJavascript("window.slatePreview.scrollToHeading(" + JSONObject.quote(fragment == null ? "" : fragment) + ")", null);
    }

    void commitEdit() {
        if (ready) evaluateJavascript("window.slatePreview.commit()", null);
    }

    void commitEdit(Runnable after) {
        if (!ready) {
            if (after != null) after.run();
            return;
        }
        evaluateJavascript("window.slatePreview.commit()", ignored -> {
            if (after != null) post(after);
        });
    }

    void insertBlock(String kind) {
        if (ready) evaluateJavascript("window.slatePreview.insertBlock(" + JSONObject.quote(kind) + ")", null);
    }
}
