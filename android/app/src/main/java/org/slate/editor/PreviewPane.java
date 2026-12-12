package org.slate.editor;

import android.annotation.SuppressLint;
import android.content.Context;
import android.net.Uri;
import android.webkit.*;
import org.json.JSONException;
import org.json.JSONObject;
import java.io.ByteArrayInputStream;

@SuppressLint("SetJavaScriptEnabled")
final class PreviewPane extends WebView {
    private static final String PAGE = "file:///android_asset/preview/index.html";

    interface EditListener {
        void onPreviewEdit(long byteOffset, long eraseBytes, String inserted, boolean coalesce);
    }

    private final EditListener listener;
    private String pendingSource;
    private Appearance pendingTheme;
    private boolean pendingEditable;
    private boolean ready;

    PreviewPane(Context context, EditListener listener) {
        super(context);
        this.listener = listener;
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
                if ("file".equals(uri.getScheme()) && path != null &&
                    path.startsWith("/android_asset/preview/") && !path.contains("..")) return null;
                return new WebResourceResponse("text/plain", "utf-8", new ByteArrayInputStream(new byte[0]));
            }
            @Override public void onPageFinished(WebView view, String url) {
                ready = true;
                if (pendingSource != null && pendingTheme != null) {
                    String src = pendingSource;
                    Appearance t = pendingTheme;
                    boolean ed = pendingEditable;
                    pendingSource = null;
                    pendingTheme = null;
                    render(src, t, ed);
                }
            }
        });
        loadUrl(PAGE);
    }

    private final class HostBridge {
        @JavascriptInterface
        public void replace(long byteOffset, long eraseBytes, String inserted, boolean coalesce) {
            if (inserted == null) return;
            post(() -> {
                if (listener != null) listener.onPreviewEdit(byteOffset, eraseBytes, inserted, coalesce);
            });
        }
    }

    void render(String source, Appearance theme, boolean editable) {
        setBackgroundColor(theme.background());
        if (!ready) {
            pendingSource = source;
            pendingTheme = theme;
            pendingEditable = editable;
            return;
        }
        pendingSource = null;
        pendingTheme = null;
        JSONObject options = theme.json();
        try { options.put("editable", editable); }
        catch (JSONException e) { throw new IllegalStateException(e); }
        evaluateJavascript("window.slatePreview.render(" + JSONObject.quote(source) + "," + options + ",true)", null);
    }

    void restyle(Appearance theme, boolean editable) {
        setBackgroundColor(theme.background());
        if (!ready) {
            pendingTheme = theme;
            pendingEditable = editable;
            return;
        }
        JSONObject options = theme.json();
        try { options.put("editable", editable); }
        catch (JSONException e) { throw new IllegalStateException(e); }
        evaluateJavascript("window.slatePreview.render(null," + options + ",true)", null);
    }

    void commitEdit() {
        if (ready) evaluateJavascript("window.slatePreview.commit()", null);
    }
}
