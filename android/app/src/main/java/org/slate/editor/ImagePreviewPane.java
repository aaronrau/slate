package org.slate.editor;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.*;
import android.media.ExifInterface;
import android.net.Uri;
import android.os.*;
import android.text.TextUtils;
import android.view.*;
import android.widget.*;

import java.io.*;
import java.util.Locale;
import java.util.concurrent.*;

@SuppressWarnings("deprecation")
final class ImagePreviewPane extends LinearLayout {
    private static final int MAX_DIMENSION = 32768;
    private static final long MAX_PIXELS = 268435456L; // 256 MP
    private static final int OVERVIEW_MAX_DIM = 2048;
    private static final double ZOOM_STEP = 1.25;
    private static final double MAX_ZOOM = 16.0;

    static boolean isImage(String name) {
        if (name == null) return false;
        String lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".jpg") || lower.endsWith(".jpeg") || lower.endsWith(".png");
    }

    private record ImageInfo(String format, int width, int height, int rawWidth, int rawHeight,
                             int orientation, boolean hasAlpha) {}

    private record Decoded(Bitmap bitmap, int srcX, int srcY, int srcW, int srcH, boolean fullResolution) {
        void recycle() {
            if (bitmap != null && !bitmap.isRecycled()) bitmap.recycle();
        }
    }

    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable onStatusChange;
    private final LinearLayout toolbar;
    private final View divider;
    private final Button zoomOutBtn, zoomInBtn, fitBtn, resetBtn;
    private final TextView metaLabel;
    private final CanvasView canvas;

    private Appearance theme;
    private NativeDocument snapshot;
    private Uri sourceUri;
    private final Object regionLock = new Object();
    private BitmapRegionDecoder regionDecoder;
    private ParcelFileDescriptor regionFd;
    private ImageInfo info;
    private Decoded overview;
    private Decoded tile;
    private String errorMessage;
    private boolean loading;
    private boolean destroyed;

    private double zoom = 1.0;
    private double panX = 0.0, panY = 0.0;
    private boolean autoFit = true;
    private boolean forceFit = false;
    private long revision;
    private final Runnable tileTask = this::requestTile;

    ImagePreviewPane(Context context, Appearance theme, Runnable onStatusChange) {
        super(context);
        this.theme = theme;
        this.onStatusChange = onStatusChange;
        setOrientation(VERTICAL);
        setContentDescription("Image preview");

        toolbar = new LinearLayout(context);
        toolbar.setOrientation(HORIZONTAL);
        toolbar.setGravity(Gravity.CENTER_VERTICAL);
        toolbar.setPadding(dp(4), 0, dp(8), 0);
        zoomOutBtn = toolButton("−", "Zoom out", this::zoomOut);
        zoomInBtn = toolButton("+", "Zoom in", this::zoomIn);
        fitBtn = toolButton("Fit", "Fit image", this::zoomFit);
        resetBtn = toolButton("100%", "Actual size", this::zoomActual);
        resetBtn.setMinWidth(dp(56));
        resetBtn.setMinimumWidth(dp(56));

        metaLabel = new TextView(context);
        metaLabel.setTextSize(12);
        metaLabel.setSingleLine();
        metaLabel.setEllipsize(TextUtils.TruncateAt.END);
        metaLabel.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);
        metaLabel.setPadding(dp(8), 0, 0, 0);
        toolbar.addView(metaLabel, new LayoutParams(0, dp(40), 1));
        addView(toolbar, -1, dp(42));

        divider = new View(context);
        addView(divider, -1, Math.max(1, dp(1)));

        canvas = new CanvasView(context);
        addView(canvas, new LayoutParams(-1, 0, 1));

        restyle(theme);
        updateControls();
    }

    private int dp(int units) {
        return Math.round(getResources().getDisplayMetrics().density * units);
    }

    private Button toolButton(String text, String desc, Runnable action) {
        Button b = new Button(getContext(), null, android.R.attr.borderlessButtonStyle);
        b.setText(text);
        b.setContentDescription(desc);
        b.setAllCaps(false);
        b.setMinWidth(dp(40));
        b.setMinimumWidth(dp(40));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setOnClickListener(v -> action.run());
        toolbar.addView(b, -2, dp(40));
        return b;
    }

    void restyle(Appearance theme) {
        this.theme = theme;
        setBackgroundColor(theme.background());
        toolbar.setBackgroundColor(theme.surface());
        divider.setBackgroundColor(blend(theme.surface(), theme.text(), 0.18f));
        metaLabel.setTextColor(theme.muted());
        ColorStateList colors = new ColorStateList(
            new int[][]{{-android.R.attr.state_enabled}, {}},
            new int[]{(theme.muted() & 0xffffff) | 0x65000000, theme.accent()});
        for (Button b : new Button[]{zoomOutBtn, zoomInBtn, fitBtn, resetBtn}) b.setTextColor(colors);
        canvas.rebuildChecker();
        canvas.invalidate();
    }

    private static int blend(int a, int b, float amount) {
        int ar = Color.red(a), ag = Color.green(a), ab = Color.blue(a);
        int br = Color.red(b), bg = Color.green(b), bb = Color.blue(b);
        return Color.rgb(
            Math.round(ar + (br - ar) * amount),
            Math.round(ag + (bg - ag) * amount),
            Math.round(ab + (bb - ab) * amount));
    }

    void show(NativeDocument document, Uri uri) {
        if (destroyed) return;
        clearResources();
        long rev = ++revision;
        snapshot = document.snapshot();
        sourceUri = uri;
        loading = true;
        errorMessage = null;
        autoFit = true;
        forceFit = false;
        zoom = 1.0;
        panX = panY = 0.0;
        updateControls();
        canvas.invalidate();

        NativeDocument jobSnap = snapshot.snapshot();
        worker.execute(() -> {
            try {
                ImageInfo probed = probe(jobSnap);
                if (rev != revision || destroyed) return;
                Decoded decoded = decodeOverview(jobSnap, probed);
                if (rev != revision || destroyed) {
                    decoded.recycle();
                    return;
                }
                main.post(() -> {
                    if (rev != revision || destroyed) {
                        decoded.recycle();
                        return;
                    }
                    loading = false;
                    info = probed;
                    overview = decoded;
                    autoFit = true;
                    forceFit = false;
                    zoom = Math.min(1.0, fitZoom());
                    panX = panY = 0.0;
                    clampPan();
                    updateControls();
                    canvas.invalidate();
                    scheduleTileUpdate();
                });
            } catch (Exception ex) {
                String msg = ex.getMessage() != null && !ex.getMessage().isEmpty()
                    ? ex.getMessage() : "Could not decode image.";
                main.post(() -> {
                    if (rev != revision || destroyed) return;
                    loading = false;
                    errorMessage = msg;
                    updateControls();
                    canvas.invalidate();
                });
            } finally {
                jobSnap.close();
            }
        });
    }

    void clear() {
        ++revision;
        clearResources();
        loading = false;
        errorMessage = null;
        updateControls();
        canvas.invalidate();
    }

    void destroy() {
        destroyed = true;
        ++revision;
        worker.shutdownNow();
        clearResources();
    }

    private void clearResources() {
        main.removeCallbacks(tileTask);
        if (overview != null) { overview.recycle(); overview = null; }
        if (tile != null) { tile.recycle(); tile = null; }
        info = null;
        if (snapshot != null) { snapshot.close(); snapshot = null; }
        sourceUri = null;
        BitmapRegionDecoder dec;
        ParcelFileDescriptor fd;
        synchronized (regionLock) {
            dec = regionDecoder;
            fd = regionFd;
            regionDecoder = null;
            regionFd = null;
        }
        if (dec != null || fd != null) {
            Runnable release = () -> {
                if (dec != null) { try { dec.recycle(); } catch (RuntimeException ignored) {} }
                if (fd != null) { try { fd.close(); } catch (IOException ignored) {} }
            };
            if (!destroyed && !worker.isShutdown()) worker.execute(release);
            else release.run();
        }
    }

    // --- Public inspection & control methods ---

    double zoomLevel() { return zoom; }
    int imageWidth() { return info == null ? 0 : info.width; }
    int imageHeight() { return info == null ? 0 : info.height; }
    boolean hasAlpha() { return info != null && info.hasAlpha; }
    boolean isReady() { return overview != null; }
    String errorMessage() { return errorMessage; }

    String statusSummary() {
        if (overview != null && info != null) {
            long pct = Math.max(1, Math.round(zoom * 100.0));
            return info.width + " × " + info.height + "  ·  " + info.format + "  ·  " + pct + "%";
        }
        if (loading) return "Loading image…";
        return errorMessage != null ? "Image error" : "";
    }

    void zoomIn() { zoomBy(ZOOM_STEP); }
    void zoomOut() { zoomBy(1.0 / ZOOM_STEP); }

    void zoomFit() {
        if (overview == null) return;
        forceFit = true;
        autoFit = false;
        zoom = fitZoom();
        panX = panY = 0.0;
        clampPan();
        updateControls();
        canvas.invalidate();
        scheduleTileUpdate();
    }

    void zoomActual() {
        if (overview == null) return;
        forceFit = false;
        autoFit = false;
        zoom = 1.0;
        panX = panY = 0.0;
        clampPan();
        updateControls();
        canvas.invalidate();
        scheduleTileUpdate();
    }

    private double fitZoom() {
        if (info == null || info.width <= 0 || info.height <= 0) return 1.0;
        double margin = dp(16);
        double aw = Math.max(32.0, canvas.getWidth() - margin);
        double ah = Math.max(32.0, canvas.getHeight() - margin);
        return Math.max(0.01, Math.min(aw / info.width, ah / info.height));
    }

    private double minZoom() { return Math.min(0.05, fitZoom() * 0.5); }

    private boolean canPan() {
        if (overview == null || info == null) return false;
        return info.width * zoom > canvas.getWidth() + 1.0 || info.height * zoom > canvas.getHeight() + 1.0;
    }

    private void clampPan() {
        if (overview == null || info == null) { panX = panY = 0.0; return; }
        int vw = Math.max(1, canvas.getWidth()), vh = Math.max(1, canvas.getHeight());
        double dw = info.width * zoom, dh = info.height * zoom;
        double maxPx = Math.max(0.0, (dw - vw) * 0.5 + dp(16));
        double maxPy = Math.max(0.0, (dh - vh) * 0.5 + dp(16));
        panX = dw <= vw ? 0.0 : Math.max(-maxPx, Math.min(maxPx, panX));
        panY = dh <= vh ? 0.0 : Math.max(-maxPy, Math.min(maxPy, panY));
    }

    private void zoomTo(double target, double anchorX, double anchorY) {
        if (overview == null) return;
        target = Math.max(minZoom(), Math.min(MAX_ZOOM, target));
        if (Math.abs(target - zoom) < 1e-6) return;
        double ratio = target / zoom;
        double dx = anchorX - canvas.getWidth() * 0.5;
        double dy = anchorY - canvas.getHeight() * 0.5;
        panX = dx - (dx - panX) * ratio;
        panY = dy - (dy - panY) * ratio;
        zoom = target;
        autoFit = false;
        forceFit = false;
        clampPan();
        updateControls();
        canvas.invalidate();
        scheduleTileUpdate();
    }

    private void zoomBy(double factor) {
        zoomTo(zoom * factor, canvas.getWidth() * 0.5, canvas.getHeight() * 0.5);
    }

    private void updateControls() {
        boolean ready = overview != null;
        long pct = Math.max(1, Math.round(zoom * 100.0));
        resetBtn.setText(pct + "%");
        zoomOutBtn.setEnabled(ready && zoom > minZoom() + 1e-6);
        zoomInBtn.setEnabled(ready && zoom < MAX_ZOOM - 1e-6);
        fitBtn.setEnabled(ready);
        resetBtn.setEnabled(ready);
        if (ready && info != null) {
            metaLabel.setText(info.width + " × " + info.height + "  ·  " + info.format);
        } else if (loading) {
            metaLabel.setText("Loading image…");
        } else {
            metaLabel.setText("");
        }
        if (onStatusChange != null) onStatusChange.run();
    }

    // --- Streaming probe, overview decode, EXIF orientation, and zoomed region decode ---

    private static final class DocumentInputStream extends InputStream {
        private final NativeDocument doc;
        private final long size;
        private final byte[] buf = new byte[64 * 1024];
        private long pos;
        private int bufPos, bufLen;
        private long markPos;

        DocumentInputStream(NativeDocument doc) {
            this.doc = doc;
            this.size = doc.size();
        }

        private boolean refill() {
            if (pos >= size) return false;
            int want = (int)Math.min(buf.length, size - pos);
            byte[] chunk = doc.read(pos, want);
            if (chunk.length == 0) return false;
            System.arraycopy(chunk, 0, buf, 0, chunk.length);
            pos += chunk.length;
            bufPos = 0;
            bufLen = chunk.length;
            return true;
        }

        @Override public int read() {
            if (bufPos >= bufLen && !refill()) return -1;
            return buf[bufPos++] & 0xff;
        }

        @Override public int read(byte[] dst, int off, int len) {
            if (len <= 0) return 0;
            if (bufPos >= bufLen && !refill()) return -1;
            int n = Math.min(len, bufLen - bufPos);
            System.arraycopy(buf, bufPos, dst, off, n);
            bufPos += n;
            return n;
        }

        @Override public long skip(long n) {
            if (n <= 0) return 0;
            int buffered = bufLen - bufPos;
            if (n <= buffered) { bufPos += (int)n; return n; }
            long logicalPos = pos - buffered;
            long target = Math.min(size, logicalPos + n);
            long skipped = target - logicalPos;
            pos = target;
            bufPos = bufLen = 0;
            return skipped;
        }

        @Override public boolean markSupported() { return true; }
        @Override public synchronized void mark(int readlimit) { markPos = pos - (bufLen - bufPos); }
        @Override public synchronized void reset() { pos = markPos; bufPos = bufLen = 0; }
    }

    private static ImageInfo probe(NativeDocument doc) throws IOException {
        long size = doc.size();
        if (size < 8) throw new IOException("Image file is empty or truncated.");
        byte[] head = doc.read(0, (int)Math.min(65536, size));
        boolean png = head.length >= 24 && head[0] == (byte)0x89 && head[1] == 'P' && head[2] == 'N'
            && head[3] == 'G' && head[4] == '\r' && head[5] == '\n' && head[6] == 0x1a && head[7] == '\n';
        boolean jpeg = head.length >= 3 && (head[0] & 0xff) == 0xff && (head[1] & 0xff) == 0xd8 && (head[2] & 0xff) == 0xff;
        if (!png && !jpeg) throw new IOException("Unsupported image format. Only JPEG and PNG are supported.");

        BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        try (InputStream in = new DocumentInputStream(doc)) {
            BitmapFactory.decodeStream(in, null, bounds);
        }
        int rawW = bounds.outWidth;
        int rawH = bounds.outHeight;
        if (rawW <= 0 || rawH <= 0) throw new IOException("Could not read image dimensions.");
        if (rawW > MAX_DIMENSION || rawH > MAX_DIMENSION || (long)rawW * rawH > MAX_PIXELS) {
            throw new IOException("Image exceeds maximum supported size (" + rawW + " × " + rawH + ").");
        }

        boolean hasAlpha = false;
        if (png) {
            int colorType = head[25] & 0xff;
            hasAlpha = (colorType == 4 || colorType == 6 || pngHasTrns(head));
        }

        int orientation = ExifInterface.ORIENTATION_NORMAL;
        if (jpeg) {
            try (InputStream in = new DocumentInputStream(doc)) {
                ExifInterface exif = new ExifInterface(in);
                orientation = exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL);
            } catch (IOException | RuntimeException ignored) {}
        }
        boolean swapped = orientation == ExifInterface.ORIENTATION_TRANSPOSE
            || orientation == ExifInterface.ORIENTATION_ROTATE_90
            || orientation == ExifInterface.ORIENTATION_TRANSVERSE
            || orientation == ExifInterface.ORIENTATION_ROTATE_270;
        int dispW = swapped ? rawH : rawW;
        int dispH = swapped ? rawW : rawH;
        return new ImageInfo(png ? "PNG" : "JPEG", dispW, dispH, rawW, rawH, orientation, hasAlpha);
    }

    private static boolean pngHasTrns(byte[] head) {
        int i = 8;
        while (i + 12 <= head.length) {
            int len = ((head[i] & 0xff) << 24) | ((head[i + 1] & 0xff) << 16)
                | ((head[i + 2] & 0xff) << 8) | (head[i + 3] & 0xff);
            if (len < 0) return false;
            if (head[i + 4] == 't' && head[i + 5] == 'R' && head[i + 6] == 'N' && head[i + 7] == 'S') return true;
            if (head[i + 4] == 'I' && head[i + 5] == 'D' && head[i + 6] == 'A' && head[i + 7] == 'T') return false;
            long next = (long)i + 12L + len;
            if (next > head.length) return false;
            i = (int)next;
        }
        return false;
    }

    private static int computeSampleSize(int srcW, int srcH, int maxW, int maxH) {
        int sample = 1;
        while ((srcW / (sample * 2)) >= maxW || (srcH / (sample * 2)) >= maxH) {
            sample *= 2;
        }
        if ((srcW / sample) > maxW * 2 || (srcH / sample) > maxH * 2) sample *= 2;
        return Math.max(1, sample);
    }

    private static Matrix exifMatrix(int orientation) {
        Matrix m = new Matrix();
        switch (orientation) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL -> m.setScale(-1, 1);
            case ExifInterface.ORIENTATION_ROTATE_180 -> m.setRotate(180);
            case ExifInterface.ORIENTATION_FLIP_VERTICAL -> m.setScale(1, -1);
            case ExifInterface.ORIENTATION_TRANSPOSE -> { m.setRotate(90); m.postScale(-1, 1); }
            case ExifInterface.ORIENTATION_ROTATE_90 -> m.setRotate(90);
            case ExifInterface.ORIENTATION_TRANSVERSE -> { m.setRotate(-90); m.postScale(-1, 1); }
            case ExifInterface.ORIENTATION_ROTATE_270 -> m.setRotate(270);
            default -> {}
        }
        return m;
    }

    private static Bitmap applyExif(Bitmap raw, int orientation) {
        if (orientation <= ExifInterface.ORIENTATION_NORMAL || orientation > ExifInterface.ORIENTATION_ROTATE_270) {
            return raw;
        }
        Matrix m = exifMatrix(orientation);
        Bitmap oriented = Bitmap.createBitmap(raw, 0, 0, raw.getWidth(), raw.getHeight(), m, true);
        if (oriented != raw) raw.recycle();
        return oriented;
    }

    private static Decoded decodeOverview(NativeDocument doc, ImageInfo info) throws IOException {
        int sample = computeSampleSize(info.rawWidth, info.rawHeight, OVERVIEW_MAX_DIM, OVERVIEW_MAX_DIM);
        BitmapFactory.Options opts = new BitmapFactory.Options();
        opts.inSampleSize = sample;
        opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
        Bitmap bmp;
        try (InputStream in = new DocumentInputStream(doc)) {
            bmp = BitmapFactory.decodeStream(in, null, opts);
        }
        if (bmp == null) throw new IOException("Could not decode image data.");
        bmp = applyExif(bmp, info.orientation);
        boolean full = bmp.getWidth() >= info.width && bmp.getHeight() >= info.height;
        return new Decoded(bmp, 0, 0, info.width, info.height, full);
    }

    // Map an oriented display rectangle back into raw stored pixel coordinates for BitmapRegionDecoder.
    private static Rect orientedToRawRect(Rect oriented, ImageInfo info) {
        int rw = info.rawWidth, rh = info.rawHeight;
        int x0 = oriented.left, y0 = oriented.top, x1 = oriented.right, y1 = oriented.bottom;
        int rx0, ry0, rx1, ry1;
        switch (info.orientation) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL -> { rx0 = rw - x1; ry0 = y0; rx1 = rw - x0; ry1 = y1; }
            case ExifInterface.ORIENTATION_ROTATE_180 -> { rx0 = rw - x1; ry0 = rh - y1; rx1 = rw - x0; ry1 = rh - y0; }
            case ExifInterface.ORIENTATION_FLIP_VERTICAL -> { rx0 = x0; ry0 = rh - y1; rx1 = x1; ry1 = rh - y0; }
            case ExifInterface.ORIENTATION_TRANSPOSE -> { rx0 = y0; ry0 = x0; rx1 = y1; ry1 = x1; }
            case ExifInterface.ORIENTATION_ROTATE_90 -> { rx0 = y0; ry0 = rh - x1; rx1 = y1; ry1 = rh - x0; }
            case ExifInterface.ORIENTATION_TRANSVERSE -> { rx0 = rw - y1; ry0 = rh - x1; rx1 = rw - y0; ry1 = rh - x0; }
            case ExifInterface.ORIENTATION_ROTATE_270 -> { rx0 = rw - y1; ry0 = x0; rx1 = rw - y0; ry1 = x1; }
            default -> { rx0 = x0; ry0 = y0; rx1 = x1; ry1 = y1; }
        }
        rx0 = Math.max(0, Math.min(rw - 1, rx0));
        ry0 = Math.max(0, Math.min(rh - 1, ry0));
        rx1 = Math.max(rx0 + 1, Math.min(rw, rx1));
        ry1 = Math.max(ry0 + 1, Math.min(rh, ry1));
        return new Rect(rx0, ry0, rx1, ry1);
    }

    private void scheduleTileUpdate() {
        main.removeCallbacks(tileTask);
        if (snapshot == null || overview == null || info == null || overview.fullResolution) {
            if (tile != null) { tile.recycle(); tile = null; canvas.invalidate(); }
            return;
        }
        double neededScale = Math.min(1.0, zoom);
        double ovScale = (double)overview.bitmap.getWidth() / Math.max(1, info.width);
        if (neededScale <= ovScale * 1.15) {
            if (tile != null) { tile.recycle(); tile = null; canvas.invalidate(); }
            return;
        }
        int vw = canvas.getWidth(), vh = canvas.getHeight();
        if (vw <= 0 || vh <= 0) return;
        double imgLeft = (vw - info.width * zoom) * 0.5 + panX;
        double imgTop = (vh - info.height * zoom) * 0.5 + panY;
        int vx0 = Math.max(0, Math.min(info.width, (int)Math.floor(-imgLeft / zoom)));
        int vy0 = Math.max(0, Math.min(info.height, (int)Math.floor(-imgTop / zoom)));
        int vx1 = Math.max(vx0, Math.min(info.width, (int)Math.ceil((vw - imgLeft) / zoom)));
        int vy1 = Math.max(vy0, Math.min(info.height, (int)Math.ceil((vh - imgTop) / zoom)));
        if (vx1 <= vx0 || vy1 <= vy0) return;
        if (tile != null) {
            double tileScale = (double)tile.bitmap.getWidth() / Math.max(1, tile.srcW);
            if (vx0 >= tile.srcX && vy0 >= tile.srcY && vx1 <= tile.srcX + tile.srcW && vy1 <= tile.srcY + tile.srcH
                && tileScale >= neededScale * 0.85 && tileScale <= neededScale * 2.2) {
                return;
            }
        }
        main.postDelayed(tileTask, 60);
    }

    private void requestTile() {
        if (destroyed || snapshot == null || overview == null || info == null || overview.fullResolution) return;
        int vw = canvas.getWidth(), vh = canvas.getHeight();
        if (vw <= 0 || vh <= 0) return;
        double imgLeft = (vw - info.width * zoom) * 0.5 + panX;
        double imgTop = (vh - info.height * zoom) * 0.5 + panY;
        int marginX = (int)Math.ceil((vw / zoom) * 0.2);
        int marginY = (int)Math.ceil((vh / zoom) * 0.2);
        int x0 = Math.max(0, Math.min(info.width - 1, (int)Math.floor(-imgLeft / zoom) - marginX));
        int y0 = Math.max(0, Math.min(info.height - 1, (int)Math.floor(-imgTop / zoom) - marginY));
        int x1 = Math.max(x0 + 1, Math.min(info.width, (int)Math.ceil((vw - imgLeft) / zoom) + marginX));
        int y1 = Math.max(y0 + 1, Math.min(info.height, (int)Math.ceil((vh - imgTop) / zoom) + marginY));
        Rect orientedRect = new Rect(x0, y0, x1, y1);
        Rect rawRect = orientedToRawRect(orientedRect, info);
        double neededScale = Math.min(1.0, zoom);
        int targetW = Math.max(1, Math.min(OVERVIEW_MAX_DIM, (int)Math.ceil(orientedRect.width() * neededScale)));
        int targetH = Math.max(1, Math.min(OVERVIEW_MAX_DIM, (int)Math.ceil(orientedRect.height() * neededScale)));
        int sample = computeSampleSize(rawRect.width(), rawRect.height(), targetW, targetH);

        long rev = revision;
        ImageInfo jobInfo = info;
        Uri uri = sourceUri;
        NativeDocument jobSnap = snapshot.snapshot();
        worker.execute(() -> {
            try {
                if (rev != revision || destroyed) return;
                BitmapRegionDecoder dec;
                synchronized (regionLock) { dec = regionDecoder; }
                if (dec == null) {
                    ParcelFileDescriptor openedFd = null;
                    if (uri != null) {
                        try {
                            ParcelFileDescriptor fd = getContext().getContentResolver().openFileDescriptor(uri, "r");
                            if (fd != null) {
                                dec = BitmapRegionDecoder.newInstance(fd.getFileDescriptor(), false);
                                openedFd = fd;
                            }
                        } catch (IOException | RuntimeException ignored) {}
                    }
                    if (dec == null) {
                        try (InputStream in = new DocumentInputStream(jobSnap)) {
                            dec = BitmapRegionDecoder.newInstance(in, false);
                        }
                    }
                    synchronized (regionLock) {
                        if (rev != revision || destroyed) {
                            if (dec != null) { try { dec.recycle(); } catch (RuntimeException ignored) {} }
                            if (openedFd != null) { try { openedFd.close(); } catch (IOException ignored) {} }
                            return;
                        }
                        regionDecoder = dec;
                        regionFd = openedFd;
                    }
                }
                if (dec == null || rev != revision || destroyed) return;
                BitmapFactory.Options opts = new BitmapFactory.Options();
                opts.inSampleSize = sample;
                opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
                Bitmap raw;
                synchronized (regionLock) {
                    if (regionDecoder != dec || rev != revision || destroyed) return;
                    raw = dec.decodeRegion(rawRect, opts);
                }
                if (raw == null) return;
                Bitmap bmp = applyExif(raw, jobInfo.orientation);
                Decoded result = new Decoded(bmp, x0, y0, x1 - x0, y1 - y0, sample == 1);
                main.post(() -> {
                    if (rev != revision || destroyed) { result.recycle(); return; }
                    if (tile != null) tile.recycle();
                    tile = result;
                    canvas.invalidate();
                });
            } catch (IOException | RuntimeException ignored) {
            } finally {
                jobSnap.close();
            }
        });
    }

    // --- Interactive Canvas View ---

    private final class CanvasView extends View {
        private final Paint bitmapPaint = new Paint();
        private final Paint checkerPaint = new Paint();
        private final Paint borderPaint = new Paint();
        private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF dstRect = new RectF();
        private final OverScroller scroller;
        private final ScaleGestureDetector scaleDetector;
        private final GestureDetector gestureDetector;

        CanvasView(Context context) {
            super(context);
            setFocusable(true);
            setFocusableInTouchMode(true);
            setContentDescription("Image canvas");
            borderPaint.setStyle(Paint.Style.STROKE);
            borderPaint.setStrokeWidth(Math.max(1f, dp(1)));
            textPaint.setTextSize(dp(14));
            textPaint.setTextAlign(Paint.Align.CENTER);
            scroller = new OverScroller(context);

            scaleDetector = new ScaleGestureDetector(context, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
                @Override public boolean onScaleBegin(ScaleGestureDetector d) {
                    scroller.forceFinished(true);
                    return overview != null;
                }
                @Override public boolean onScale(ScaleGestureDetector d) {
                    float factor = d.getScaleFactor();
                    if (Float.isFinite(factor) && factor > 0f) {
                        zoomTo(zoom * factor, d.getFocusX(), d.getFocusY());
                    }
                    return true;
                }
            });

            gestureDetector = new GestureDetector(context, new GestureDetector.SimpleOnGestureListener() {
                @Override public boolean onDown(MotionEvent e) {
                    scroller.forceFinished(true);
                    return true;
                }
                @Override public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                    if (overview == null || !canPan()) return false;
                    panX -= dx;
                    panY -= dy;
                    clampPan();
                    invalidate();
                    scheduleTileUpdate();
                    return true;
                }
                @Override public boolean onFling(MotionEvent e1, MotionEvent e2, float vx, float vy) {
                    if (overview == null || !canPan()) return false;
                    int vw = Math.max(1, getWidth()), vh = Math.max(1, getHeight());
                    int maxPx = (int)Math.max(0, (info.width * zoom - vw) * 0.5 + dp(16));
                    int maxPy = (int)Math.max(0, (info.height * zoom - vh) * 0.5 + dp(16));
                    scroller.fling((int)Math.round(panX), (int)Math.round(panY),
                        Math.round(vx), Math.round(vy), -maxPx, maxPx, -maxPy, maxPy);
                    postInvalidateOnAnimation();
                    return true;
                }
                @Override public boolean onDoubleTap(MotionEvent e) {
                    if (overview == null) return false;
                    double fit = Math.min(1.0, fitZoom());
                    if (Math.abs(zoom - fit) > 0.05) {
                        autoFit = true;
                        forceFit = false;
                        zoom = fit;
                        panX = panY = 0.0;
                        clampPan();
                        updateControls();
                        invalidate();
                        scheduleTileUpdate();
                    } else {
                        double target = fit < 0.9 ? 1.0 : Math.min(MAX_ZOOM, Math.max(2.0, fit * 2.0));
                        zoomTo(target, e.getX(), e.getY());
                    }
                    return true;
                }
            });
            rebuildChecker();
        }

        void rebuildChecker() {
            int cell = Math.max(8, dp(8));
            Bitmap pattern = Bitmap.createBitmap(cell * 2, cell * 2, Bitmap.Config.ARGB_8888);
            Canvas c = new Canvas(pattern);
            int c1 = theme.surface();
            int c2 = blend(theme.surface(), theme.text(), theme.dark ? 0.12f : 0.08f);
            Paint p = new Paint();
            p.setColor(c1);
            c.drawRect(0, 0, cell * 2, cell * 2, p);
            p.setColor(c2);
            c.drawRect(0, 0, cell, cell, p);
            c.drawRect(cell, cell, cell * 2, cell * 2, p);
            checkerPaint.setShader(new BitmapShader(pattern, Shader.TileMode.REPEAT, Shader.TileMode.REPEAT));
            borderPaint.setColor(blend(theme.surface(), theme.text(), 0.22f));
            textPaint.setColor(theme.muted());
        }

        @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
            super.onSizeChanged(w, h, oldw, oldh);
            if (overview != null && w > 0 && h > 0) {
                if (forceFit) zoom = fitZoom();
                else if (autoFit) zoom = Math.min(1.0, fitZoom());
                clampPan();
                updateControls();
                scheduleTileUpdate();
            }
        }

        @Override public void computeScroll() {
            if (scroller.computeScrollOffset()) {
                panX = scroller.getCurrX();
                panY = scroller.getCurrY();
                clampPan();
                invalidate();
                if (scroller.isFinished()) scheduleTileUpdate();
                else postInvalidateOnAnimation();
            }
        }

        @Override public boolean onTouchEvent(MotionEvent event) {
            boolean handled = scaleDetector.onTouchEvent(event);
            if (!scaleDetector.isInProgress()) handled |= gestureDetector.onTouchEvent(event);
            return handled || super.onTouchEvent(event);
        }

        @Override public boolean onKeyDown(int keyCode, KeyEvent event) {
            if (overview == null) return super.onKeyDown(keyCode, event);
            double step = dp(48);
            switch (keyCode) {
                case KeyEvent.KEYCODE_PLUS, KeyEvent.KEYCODE_EQUALS, KeyEvent.KEYCODE_NUMPAD_ADD -> { zoomIn(); return true; }
                case KeyEvent.KEYCODE_MINUS, KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> { zoomOut(); return true; }
                case KeyEvent.KEYCODE_0, KeyEvent.KEYCODE_NUMPAD_0 -> { zoomActual(); return true; }
                case KeyEvent.KEYCODE_F -> { if (!event.isCtrlPressed()) { zoomFit(); return true; } }
                case KeyEvent.KEYCODE_DPAD_LEFT -> { if (canPan()) { panX += step; clampPan(); invalidate(); scheduleTileUpdate(); return true; } }
                case KeyEvent.KEYCODE_DPAD_RIGHT -> { if (canPan()) { panX -= step; clampPan(); invalidate(); scheduleTileUpdate(); return true; } }
                case KeyEvent.KEYCODE_DPAD_UP -> { if (canPan()) { panY += step; clampPan(); invalidate(); scheduleTileUpdate(); return true; } }
                case KeyEvent.KEYCODE_DPAD_DOWN -> { if (canPan()) { panY -= step; clampPan(); invalidate(); scheduleTileUpdate(); return true; } }
                default -> {}
            }
            return super.onKeyDown(keyCode, event);
        }

        @Override protected void onDraw(Canvas c) {
            c.drawColor(theme.background());
            int vw = getWidth(), vh = getHeight();
            if (errorMessage != null) {
                c.drawText(errorMessage, vw * 0.5f, vh * 0.5f, textPaint);
                return;
            }
            if (overview == null || info == null) {
                if (loading) c.drawText("Loading image…", vw * 0.5f, vh * 0.5f, textPaint);
                return;
            }
            float left = (float)((vw - info.width * zoom) * 0.5 + panX);
            float top = (float)((vh - info.height * zoom) * 0.5 + panY);
            float right = left + (float)(info.width * zoom);
            float bottom = top + (float)(info.height * zoom);

            if (info.hasAlpha) {
                c.drawRect(Math.max(0f, left), Math.max(0f, top), Math.min(vw, right), Math.min(vh, bottom), checkerPaint);
            }
            boolean filter = zoom <= 2.0;
            bitmapPaint.setFilterBitmap(filter);
            bitmapPaint.setDither(true);

            dstRect.set(left, top, right, bottom);
            if (!overview.bitmap.isRecycled()) {
                c.drawBitmap(overview.bitmap, null, dstRect, bitmapPaint);
            }
            if (tile != null && !tile.bitmap.isRecycled()) {
                dstRect.set(
                    left + (float)(tile.srcX * zoom),
                    top + (float)(tile.srcY * zoom),
                    left + (float)((tile.srcX + tile.srcW) * zoom),
                    top + (float)((tile.srcY + tile.srcH) * zoom));
                c.drawBitmap(tile.bitmap, null, dstRect, bitmapPaint);
            }
            c.drawRect(left, top, right, bottom, borderPaint);
        }
    }
}
