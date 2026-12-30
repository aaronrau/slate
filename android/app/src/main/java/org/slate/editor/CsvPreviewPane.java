package org.slate.editor;

import android.app.AlertDialog;
import android.content.*;
import android.content.res.ColorStateList;
import android.graphics.*;
import android.os.*;
import android.text.*;
import android.view.*;
import android.widget.*;

import java.text.NumberFormat;
import java.util.*;
import java.util.concurrent.*;

final class CsvPreviewPane extends LinearLayout {
    private static final int CLIPBOARD_LIMIT = 256 * 1024;
    private static final int MIN_COL_DP = 56;
    private static final int MAX_AUTO_COL_DP = 280;
    private static final int MAX_MANUAL_COL_DP = 960;

    static boolean isCsv(String name) {
        return name != null && name.toLowerCase(Locale.ROOT).endsWith(".csv");
    }

    private final ExecutorService indexer = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable onStatusChange;
    private final LinearLayout bar;
    private final View divider;
    private final TextView summaryLabel;
    private final Button copyCellBtn, copyRowBtn;
    private final TableCanvas canvas;

    private Appearance theme;
    private NativeCsv csv;
    private NativeCsv.Stats stats;
    private boolean indexing;
    private boolean destroyed;
    private long revision;

    private int[] colWidths = new int[0];
    private int[] colLefts = new int[0];
    private int totalWidth;
    private int gutterWidth;
    private final int headerHeight;
    private final int rowHeight;
    private final int cellPadX;

    // Vertical state: exact row mode when topRow >= 0, byte-virtualized mode when topRow < 0.
    private long topOffset;
    private long topRow;
    private float subRowOffset;
    private float scrollX;

    // Cached viewport window so repeated paints / selection taps avoid JNI calls.
    private NativeCsv.RowWindow cachedWindow;
    private long cachedOffset = -1;
    private int cachedMaxRows = -1, cachedColBegin = -1, cachedColEnd = -1;

    // Selected cell (by byte offset of its row + column index, so it survives indexing completion).
    private long selRowOffset = -1;
    private long selDataRow = -1;
    private int selCol = -1;
    private String selPreviewText = "";

    CsvPreviewPane(Context context, Appearance theme, Runnable onStatusChange) {
        super(context);
        this.theme = theme;
        this.onStatusChange = onStatusChange;
        setOrientation(VERTICAL);
        setContentDescription("CSV preview");

        headerHeight = dp(38);
        rowHeight = dp(34);
        cellPadX = dp(10);
        gutterWidth = dp(52);

        bar = new LinearLayout(context);
        bar.setOrientation(HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(12), 0, dp(4), 0);

        summaryLabel = new TextView(context);
        summaryLabel.setTextSize(12);
        summaryLabel.setSingleLine();
        summaryLabel.setEllipsize(TextUtils.TruncateAt.END);
        summaryLabel.setOnClickListener(v -> showSelectedCellDialog());
        bar.addView(summaryLabel, new LayoutParams(0, dp(40), 1));

        copyCellBtn = barButton("Copy cell", "Copy selected cell", this::copySelectedCell);
        copyRowBtn = barButton("Copy row", "Copy selected row", this::copySelectedRow);
        copyCellBtn.setVisibility(GONE);
        copyRowBtn.setVisibility(GONE);
        addView(bar, -1, dp(42));

        divider = new View(context);
        addView(divider, -1, Math.max(1, dp(1)));

        canvas = new TableCanvas(context);
        addView(canvas, new LayoutParams(-1, 0, 1));

        restyle(theme);
        updateBar();
    }

    private int dp(int units) {
        return Math.round(getResources().getDisplayMetrics().density * units);
    }

    private Button barButton(String text, String desc, Runnable action) {
        Button b = new Button(getContext(), null, android.R.attr.borderlessButtonStyle);
        b.setText(text);
        b.setContentDescription(desc);
        b.setAllCaps(false);
        b.setMinWidth(dp(40));
        b.setMinimumWidth(dp(40));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setOnClickListener(v -> action.run());
        bar.addView(b, -2, dp(40));
        return b;
    }

    private static int blend(int a, int b, float amount) {
        int ar = Color.red(a), ag = Color.green(a), ab = Color.blue(a);
        int br = Color.red(b), bg = Color.green(b), bb = Color.blue(b);
        return Color.rgb(
            Math.round(ar + (br - ar) * amount),
            Math.round(ag + (bg - ag) * amount),
            Math.round(ab + (bb - ab) * amount));
    }

    void restyle(Appearance theme) {
        this.theme = theme;
        setBackgroundColor(theme.background());
        bar.setBackgroundColor(theme.surface());
        divider.setBackgroundColor(blend(theme.surface(), theme.text(), 0.18f));
        summaryLabel.setTextColor(theme.muted());
        ColorStateList colors = new ColorStateList(
            new int[][]{{-android.R.attr.state_enabled}, {}},
            new int[]{(theme.muted() & 0xffffff) | 0x65000000, theme.accent()});
        copyCellBtn.setTextColor(colors);
        copyRowBtn.setTextColor(colors);
        canvas.updateColors();
        canvas.invalidate();
    }

    void show(NativeDocument document, long sourceOffset) {
        if (destroyed) return;
        closeCsv();
        long rev = ++revision;
        csv = new NativeCsv(document);
        stats = csv.stats();
        indexing = !stats.complete();
        clearSelection();
        invalidateCache();
        scrollX = 0f;
        subRowOffset = 0f;

        computeInitialColumns();
        updateGutterWidth();

        if (stats.hasHeader() && sourceOffset > stats.dataOffset()) {
            NativeCsv.Location loc = csv.locateOffset(Math.min(sourceOffset, stats.fileSize()));
            topOffset = loc.rowOffset();
            topRow = loc.dataRow();
        } else {
            topOffset = stats.dataOffset();
            topRow = 0;
        }
        updateBar();
        canvas.invalidate();

        if (indexing) {
            NativeCsv jobCsv = csv;
            indexer.execute(() -> {
                boolean done = false;
                try { done = jobCsv.buildIndex(); }
                catch (RuntimeException ignored) {}
                if (!done || rev != revision || destroyed) return;
                NativeCsv.Stats updated = jobCsv.stats();
                main.post(() -> {
                    if (rev != revision || destroyed || csv != jobCsv) return;
                    stats = updated;
                    indexing = false;
                    if (topRow < 0 && topOffset < stats.indexedBytes()) {
                        NativeCsv.Location loc = csv.locateOffset(topOffset);
                        topOffset = loc.rowOffset();
                        topRow = loc.dataRow();
                    }
                    updateGutterWidth();
                    invalidateCache();
                    updateBar();
                    canvas.invalidate();
                });
            });
        }
    }

    void clear() {
        ++revision;
        closeCsv();
        clearSelection();
        invalidateCache();
        updateBar();
        canvas.invalidate();
    }

    void destroy() {
        destroyed = true;
        ++revision;
        closeCsv();
        indexer.shutdownNow();
    }

    private void closeCsv() {
        if (csv != null) {
            csv.close();
            csv = null;
        }
        stats = null;
        indexing = false;
        colWidths = new int[0];
        colLefts = new int[0];
        totalWidth = 0;
    }

    private void clearSelection() {
        selRowOffset = -1;
        selDataRow = -1;
        selCol = -1;
        selPreviewText = "";
    }

    private void invalidateCache() {
        cachedWindow = null;
        cachedOffset = -1;
    }

    // --- Public inspection & control helpers ---

    int columnCount() { return csv == null ? 0 : csv.columnNames.length; }
    long indexedRows() { return stats == null ? 0 : stats.indexedRows(); }
    boolean isComplete() { return stats != null && stats.complete(); }
    long currentByteOffset() { return topOffset; }
    long fileSize() { return stats == null ? 0 : stats.fileSize(); }
    boolean isNumericColumn(int col) {
        return csv != null && col >= 0 && col < csv.columnNumeric.length && csv.columnNumeric[col];
    }
    String columnName(int col) {
        return csv != null && col >= 0 && col < csv.columnNames.length ? csv.columnNames[col] : "";
    }
    int columnWidth(int col) {
        return col >= 0 && col < colWidths.length ? colWidths[col] : 0;
    }

    String statusSummary() {
        if (csv == null || stats == null) return "";
        int cols = csv.columnNames.length;
        if (!stats.hasHeader() && stats.fileSize() == 0) return "Empty CSV";
        NumberFormat nf = NumberFormat.getIntegerInstance(Locale.US);
        String rowsPart;
        if (indexing) {
            rowsPart = nf.format(stats.indexedRows()) + "+ rows (indexing…)";
        } else if (stats.complete()) {
            rowsPart = nf.format(stats.indexedRows()) + (stats.indexedRows() == 1 ? " row" : " rows");
        } else {
            rowsPart = nf.format(stats.indexedRows()) + "+ rows";
        }
        return rowsPart + "  ·  " + cols + (cols == 1 ? " col" : " cols");
    }

    double scrollFraction() {
        if (csv == null || stats == null) return 0.0;
        if (stats.complete() && stats.indexedRows() > 0 && topRow >= 0) {
            return Math.min(1.0, (double)topRow / Math.max(1L, stats.indexedRows() - 1));
        }
        long span = Math.max(1L, stats.fileSize() - stats.dataOffset());
        return Math.min(1.0, Math.max(0.0, (double)(topOffset - stats.dataOffset()) / span));
    }

    void seekToFraction(double fraction) {
        if (csv == null || stats == null || !stats.hasHeader()) return;
        double f = Math.max(0.0, Math.min(1.0, fraction));
        canvas.stopFling();
        subRowOffset = 0f;
        if (stats.complete() && stats.indexedRows() > 0) {
            int visRows = Math.max(1, (canvas.getHeight() - headerHeight) / rowHeight);
            long maxTop = Math.max(0L, stats.indexedRows() - visRows);
            long target = Math.round(f * maxTop);
            topRow = Math.max(0L, Math.min(maxTop, target));
            topOffset = csv.offsetForRow(topRow);
        } else {
            long targetByte = stats.dataOffset() + Math.round(f * Math.max(0L, stats.fileSize() - stats.dataOffset()));
            NativeCsv.Location loc = csv.locateOffset(targetByte);
            topOffset = loc.rowOffset();
            topRow = loc.dataRow();
        }
        invalidateCache();
        updateBar();
        canvas.invalidate();
    }

    void scrollToRow(long targetRow) {
        if (csv == null || stats == null || stats.indexedRows() == 0) return;
        canvas.stopFling();
        topRow = Math.max(0L, Math.min(stats.indexedRows() - 1, targetRow));
        topOffset = csv.offsetForRow(topRow);
        subRowOffset = 0f;
        invalidateCache();
        updateBar();
        canvas.invalidate();
    }

    void selectCell(long rowOffset, long dataRow, int col) {
        if (csv == null || col < 0 || col >= csv.columnNames.length || rowOffset < 0) return;
        selRowOffset = rowOffset;
        selDataRow = dataRow;
        selCol = col;
        try {
            selPreviewText = csv.extractTsv(rowOffset, 1, col, col, false, 8192);
        } catch (RuntimeException ex) {
            selPreviewText = "";
        }
        updateBar();
        canvas.invalidate();
    }

    String selectedCellText() {
        if (csv == null || selRowOffset < 0 || selCol < 0) return "";
        try { return csv.extractTsv(selRowOffset, 1, selCol, selCol, false, CLIPBOARD_LIMIT); }
        catch (RuntimeException ex) { return selPreviewText; }
    }

    void copySelectedCell() {
        if (csv == null || selRowOffset < 0 || selCol < 0) return;
        try {
            String value = csv.extractTsv(selRowOffset, 1, selCol, selCol, false, CLIPBOARD_LIMIT);
            copyToClipboard("CSV cell", value);
            Toast.makeText(getContext(), "Copied cell", Toast.LENGTH_SHORT).show();
        } catch (RuntimeException ex) {
            Toast.makeText(getContext(), "Cell exceeds clipboard limit.", Toast.LENGTH_SHORT).show();
        }
    }

    void copySelectedRow() {
        if (csv == null || selRowOffset < 0 || csv.columnNames.length == 0) return;
        try {
            String value = csv.extractTsv(selRowOffset, 1, 0, csv.columnNames.length - 1, false, CLIPBOARD_LIMIT);
            copyToClipboard("CSV row", value);
            Toast.makeText(getContext(), "Copied row as TSV", Toast.LENGTH_SHORT).show();
        } catch (RuntimeException ex) {
            Toast.makeText(getContext(), "Row exceeds clipboard limit.", Toast.LENGTH_SHORT).show();
        }
    }

    private void copyToClipboard(String label, String text) {
        android.content.ClipboardManager cb = (android.content.ClipboardManager)getContext().getSystemService(Context.CLIPBOARD_SERVICE);
        if (cb != null) cb.setPrimaryClip(ClipData.newPlainText(label, text));
    }

    private void showSelectedCellDialog() {
        if (csv == null || selRowOffset < 0 || selCol < 0) return;
        String colTitle = selCol < csv.columnNames.length ? csv.columnNames[selCol] : "Column " + (selCol + 1);
        String rowLabel = selDataRow >= 0 ? "Row " + (selDataRow + 1) : "0x" + Long.toHexString(selRowOffset);
        String full = selectedCellText();
        AlertDialog.Builder builder = new AlertDialog.Builder(getContext(), theme.dialogTheme());
        ScrollView scroll = new ScrollView(builder.getContext());
        TextView text = new TextView(builder.getContext());
        text.setText(full);
        text.setTextIsSelectable(true);
        text.setPadding(dp(20), dp(12), dp(20), dp(12));
        scroll.addView(text);
        builder.setTitle(rowLabel + " · " + colTitle)
            .setView(scroll)
            .setPositiveButton("Copy cell", (d, w) -> copySelectedCell())
            .setNeutralButton("Copy row", (d, w) -> copySelectedRow())
            .setNegativeButton("Close", null)
            .show();
    }

    private void updateBar() {
        if (selRowOffset >= 0 && selCol >= 0 && csv != null) {
            String colTitle = selCol < csv.columnNames.length ? csv.columnNames[selCol] : "Col " + (selCol + 1);
            String rowLabel = selDataRow >= 0 ? "R" + (selDataRow + 1) : "0x" + Long.toHexString(selRowOffset);
            String single = selPreviewText.replace('\r', ' ').replace('\n', ' ');
            summaryLabel.setText(rowLabel + " · " + colTitle + ": " + single);
            summaryLabel.setTextColor(theme.text());
            copyCellBtn.setVisibility(VISIBLE);
            copyRowBtn.setVisibility(VISIBLE);
        } else {
            summaryLabel.setText(statusSummary());
            summaryLabel.setTextColor(theme.muted());
            copyCellBtn.setVisibility(GONE);
            copyRowBtn.setVisibility(GONE);
        }
        if (onStatusChange != null) onStatusChange.run();
    }

    private void computeInitialColumns() {
        if (csv == null) return;
        int n = csv.columnNames.length;
        colWidths = new int[n];
        colLefts = new int[n + 1];
        int minW = dp(MIN_COL_DP), maxAuto = dp(MAX_AUTO_COL_DP);
        for (int i = 0; i < n; i++) {
            float headerW = canvas.headerPaint.measureText(csv.columnNames[i]);
            float sampleW = i < csv.sampleWidest.length ? canvas.cellPaint.measureText(csv.sampleWidest[i]) : 0f;
            int w = (int)Math.ceil(Math.max(headerW, sampleW)) + cellPadX * 2 + dp(6);
            colWidths[i] = Math.max(minW, Math.min(maxAuto, w));
        }
        rebuildColumnOffsets();
    }

    private void rebuildColumnOffsets() {
        int x = 0;
        for (int i = 0; i < colWidths.length; i++) {
            colLefts[i] = x;
            x += colWidths[i];
        }
        if (colLefts.length > 0) colLefts[colWidths.length] = x;
        totalWidth = x;
        clampScrollX();
    }

    private void autoFitColumn(int col) {
        if (csv == null || col < 0 || col >= colWidths.length) return;
        float maxW = canvas.headerPaint.measureText(csv.columnNames[col]);
        if (col < csv.sampleWidest.length) {
            maxW = Math.max(maxW, canvas.cellPaint.measureText(csv.sampleWidest[col]));
        }
        if (cachedWindow != null && col >= cachedWindow.colBegin() && col < cachedWindow.colEnd()) {
            for (int r = 0; r < cachedWindow.rowCount(); r++) {
                maxW = Math.max(maxW, canvas.cellPaint.measureText(cachedWindow.cell(r, col)));
            }
        }
        int fitted = (int)Math.ceil(maxW) + cellPadX * 2 + dp(8);
        colWidths[col] = Math.max(dp(MIN_COL_DP), Math.min(dp(MAX_MANUAL_COL_DP), fitted));
        rebuildColumnOffsets();
        canvas.invalidate();
    }

    private void updateGutterWidth() {
        if (stats == null) { gutterWidth = dp(52); return; }
        String sample;
        if (stats.complete() || topRow >= 0) {
            sample = Long.toString(Math.max(999L, stats.indexedRows() + 1));
        } else {
            sample = "0x" + Long.toHexString(Math.max(0xFFFFL, stats.fileSize()));
        }
        gutterWidth = Math.max(dp(48), (int)Math.ceil(canvas.gutterPaint.measureText(sample)) + dp(16));
    }

    private void clampScrollX() {
        int dataW = Math.max(1, canvas.getWidth() - gutterWidth);
        float maxX = Math.max(0f, totalWidth - dataW);
        scrollX = Math.max(0f, Math.min(maxX, scrollX));
    }

    private void stepVerticalPixels(float dy) {
        if (csv == null || stats == null || !stats.hasHeader() || stats.fileSize() <= stats.dataOffset()) return;
        subRowOffset += dy;
        long rowDelta = 0;
        if (subRowOffset >= rowHeight) {
            rowDelta = (long)(subRowOffset / rowHeight);
            subRowOffset -= rowDelta * rowHeight;
        } else if (subRowOffset < 0f) {
            rowDelta = (long)Math.floor(subRowOffset / rowHeight);
            subRowOffset -= rowDelta * rowHeight;
        }
        if (rowDelta != 0) {
            if (topRow >= 0 && stats.complete()) {
                int visRows = Math.max(1, (canvas.getHeight() - headerHeight) / rowHeight);
                long maxTop = Math.max(0L, stats.indexedRows() - visRows);
                long nextRow = topRow + rowDelta;
                if (nextRow < 0) {
                    topRow = 0;
                    topOffset = stats.dataOffset();
                    subRowOffset = 0f;
                } else if (nextRow > maxTop) {
                    topRow = maxTop;
                    topOffset = csv.offsetForRow(topRow);
                    subRowOffset = 0f;
                } else {
                    topRow = nextRow;
                    topOffset = csv.offsetForRow(topRow);
                }
            } else {
                NativeCsv.Location next = csv.stepRows(topOffset, topRow, rowDelta);
                if (next.rowOffset() == topOffset && rowDelta < 0) subRowOffset = 0f;
                if (next.rowOffset() >= stats.fileSize()) {
                    subRowOffset = 0f;
                } else {
                    topOffset = next.rowOffset();
                    topRow = next.dataRow();
                }
                if (topOffset <= stats.dataOffset()) {
                    topOffset = stats.dataOffset();
                    topRow = 0;
                    if (rowDelta < 0) subRowOffset = 0f;
                }
            }
            updateGutterWidth();
            invalidateCache();
            if (onStatusChange != null) onStatusChange.run();
        } else if (topOffset <= stats.dataOffset() && subRowOffset < 0f) {
            subRowOffset = 0f;
        } else if (topRow >= 0 && stats.complete()) {
            int visRows = Math.max(1, (canvas.getHeight() - headerHeight) / rowHeight);
            long maxTop = Math.max(0L, stats.indexedRows() - visRows);
            if (topRow >= maxTop && subRowOffset > 0f) subRowOffset = 0f;
        }
    }

    private int findColumnAtX(float contentX) {
        if (colWidths.length == 0 || contentX < 0 || contentX >= totalWidth) return -1;
        int lo = 0, hi = colWidths.length - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >>> 1;
            if (contentX < colLefts[mid]) hi = mid - 1;
            else if (contentX >= colLefts[mid + 1]) lo = mid + 1;
            else return mid;
        }
        return -1;
    }

    private int findHeaderDivider(float viewX) {
        if (colWidths.length == 0) return -1;
        float contentX = viewX - gutterWidth + scrollX;
        int radius = dp(16);
        int best = -1;
        float bestDist = radius + 1f;
        for (int i = 0; i < colWidths.length; i++) {
            float edge = colLefts[i + 1];
            float d = Math.abs(contentX - edge);
            if (d <= radius && d < bestDist) {
                bestDist = d;
                best = i;
            }
        }
        return best;
    }

    private NativeCsv.RowWindow fetchWindow(int maxRows, int colBegin, int colEnd) {
        if (cachedWindow != null && cachedOffset == topOffset && cachedMaxRows == maxRows
            && cachedColBegin == colBegin && cachedColEnd == colEnd) {
            return cachedWindow;
        }
        cachedWindow = csv.readRows(topOffset, maxRows, topRow, colBegin, colEnd);
        cachedOffset = topOffset;
        cachedMaxRows = maxRows;
        cachedColBegin = colBegin;
        cachedColEnd = colEnd;
        return cachedWindow;
    }

    // --- Custom Virtualized Canvas ---

    private final class TableCanvas extends View {
        final TextPaint headerPaint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        final TextPaint cellPaint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        final TextPaint gutterPaint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        private final Paint bgPaint = new Paint();
        private final Paint stripePaint = new Paint();
        private final Paint headerBgPaint = new Paint();
        private final Paint gutterBgPaint = new Paint();
        private final Paint gridPaint = new Paint();
        private final Paint selBgPaint = new Paint();
        private final Paint selStrokePaint = new Paint();
        private final Paint emptyPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

        private final OverScroller scroller;
        private final GestureDetector gestures;
        private int lastFlingX, lastFlingY;
        private int resizingCol = -1;
        private float resizeStartX;
        private int resizeStartWidth;

        TableCanvas(Context context) {
            super(context);
            setFocusable(true);
            setFocusableInTouchMode(true);
            setContentDescription("CSV table");

            float textPx = dp(13);
            headerPaint.setTextSize(textPx);
            headerPaint.setTypeface(Typeface.DEFAULT_BOLD);
            cellPaint.setTextSize(textPx);
            cellPaint.setTypeface(Typeface.DEFAULT);
            gutterPaint.setTextSize(dp(11));
            gutterPaint.setTypeface(Typeface.MONOSPACE);
            emptyPaint.setTextSize(dp(14));
            emptyPaint.setTextAlign(Paint.Align.CENTER);
            selStrokePaint.setStyle(Paint.Style.STROKE);
            selStrokePaint.setStrokeWidth(Math.max(2f, dp(1)));
            gridPaint.setStrokeWidth(Math.max(1f, getResources().getDisplayMetrics().density * 0.75f));

            scroller = new OverScroller(context);
            gestures = new GestureDetector(context, new GestureDetector.SimpleOnGestureListener() {
                @Override public boolean onDown(MotionEvent e) {
                    scroller.forceFinished(true);
                    return true;
                }
                @Override public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                    if (csv == null) return false;
                    scrollX += dx;
                    clampScrollX();
                    stepVerticalPixels(dy);
                    invalidate();
                    return true;
                }
                @Override public boolean onFling(MotionEvent e1, MotionEvent e2, float vx, float vy) {
                    if (csv == null) return false;
                    lastFlingX = 0;
                    lastFlingY = 0;
                    scroller.fling(0, 0, Math.round(-vx), Math.round(-vy),
                        -100000, 100000, -1000000, 1000000);
                    postInvalidateOnAnimation();
                    return true;
                }
                @Override public boolean onSingleTapConfirmed(MotionEvent e) {
                    if (csv == null) return false;
                    if (e.getY() < headerHeight) return true;
                    selectAtPoint(e.getX(), e.getY());
                    return true;
                }
                @Override public boolean onDoubleTap(MotionEvent e) {
                    if (csv == null) return false;
                    if (e.getY() <= headerHeight) {
                        int dividerCol = findHeaderDivider(e.getX());
                        if (dividerCol >= 0) {
                            autoFitColumn(dividerCol);
                            return true;
                        }
                    } else if (selectAtPoint(e.getX(), e.getY())) {
                        showSelectedCellDialog();
                        return true;
                    }
                    return false;
                }
                @Override public void onLongPress(MotionEvent e) {
                    if (csv == null || e.getY() < headerHeight) return;
                    if (selectAtPoint(e.getX(), e.getY())) showCellMenu();
                }
            });
            updateColors();
        }

        void stopFling() { scroller.forceFinished(true); }

        void updateColors() {
            int bg = theme.background();
            int surf = theme.surface();
            int text = theme.text();
            int muted = theme.muted();
            int accent = theme.accent();
            int raised = blend(surf, text, theme.dark ? 0.10f : 0.06f);
            int border = blend(surf, text, 0.22f);
            int sel = blend(bg, accent, theme.dark ? 0.32f : 0.25f);

            bgPaint.setColor(bg);
            stripePaint.setColor(surf);
            headerBgPaint.setColor(raised);
            gutterBgPaint.setColor(surf);
            gridPaint.setColor(border);
            selBgPaint.setColor(sel);
            selStrokePaint.setColor(accent);
            headerPaint.setColor(text);
            cellPaint.setColor(text);
            gutterPaint.setColor(muted);
            emptyPaint.setColor(muted);
        }

        private boolean selectAtPoint(float x, float y) {
            if (csv == null || x < gutterWidth || y < headerHeight) return false;
            int col = findColumnAtX(x - gutterWidth + scrollX);
            if (col < 0) return false;
            int visRow = (int)Math.floor((y - headerHeight + subRowOffset) / rowHeight);
            if (cachedWindow == null || visRow < 0 || visRow >= cachedWindow.rowCount()) return false;
            selectCell(cachedWindow.byteStarts()[visRow], cachedWindow.rowNumbers()[visRow], col);
            return true;
        }

        private void showCellMenu() {
            PopupMenu menu = new PopupMenu(new ContextThemeWrapper(getContext(),
                theme.dark ? android.R.style.Theme_Material : android.R.style.Theme_Material_Light), copyCellBtn);
            menu.getMenu().add("Copy cell").setOnMenuItemClickListener(i -> { copySelectedCell(); return true; });
            menu.getMenu().add("Copy row (TSV)").setOnMenuItemClickListener(i -> { copySelectedRow(); return true; });
            menu.getMenu().add("View full cell…").setOnMenuItemClickListener(i -> { showSelectedCellDialog(); return true; });
            menu.show();
        }

        @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
            super.onSizeChanged(w, h, oldw, oldh);
            clampScrollX();
        }

        @Override public void computeScroll() {
            if (scroller.computeScrollOffset()) {
                int cx = scroller.getCurrX(), cy = scroller.getCurrY();
                int dx = cx - lastFlingX, dy = cy - lastFlingY;
                lastFlingX = cx;
                lastFlingY = cy;
                if (dx != 0) { scrollX += dx; clampScrollX(); }
                if (dy != 0) stepVerticalPixels(dy);
                invalidate();
                postInvalidateOnAnimation();
            }
        }

        @Override public boolean onTouchEvent(MotionEvent event) {
            if (csv == null) return super.onTouchEvent(event);
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN -> {
                    if (event.getY() <= headerHeight) {
                        int div = findHeaderDivider(event.getX());
                        if (div >= 0) {
                            scroller.forceFinished(true);
                            resizingCol = div;
                            resizeStartX = event.getX();
                            resizeStartWidth = colWidths[div];
                            gestures.onTouchEvent(event);
                            return true;
                        }
                    }
                }
                case MotionEvent.ACTION_MOVE -> {
                    if (resizingCol >= 0) {
                        int delta = Math.round(event.getX() - resizeStartX);
                        if (Math.abs(delta) > dp(4)) {
                            colWidths[resizingCol] = Math.max(dp(MIN_COL_DP),
                                Math.min(dp(MAX_MANUAL_COL_DP), resizeStartWidth + delta));
                            rebuildColumnOffsets();
                            invalidate();
                        }
                        return true;
                    }
                }
                case MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    if (resizingCol >= 0) {
                        resizingCol = -1;
                        gestures.onTouchEvent(event);
                        return true;
                    }
                }
            }
            return gestures.onTouchEvent(event) || super.onTouchEvent(event);
        }

        @Override public boolean onKeyDown(int keyCode, KeyEvent event) {
            if (csv == null) return super.onKeyDown(keyCode, event);
            if (event.isCtrlPressed() && keyCode == KeyEvent.KEYCODE_C && selRowOffset >= 0) {
                copySelectedCell();
                return true;
            }
            switch (keyCode) {
                case KeyEvent.KEYCODE_DPAD_DOWN -> { stepVerticalPixels(rowHeight); invalidate(); return true; }
                case KeyEvent.KEYCODE_DPAD_UP -> { stepVerticalPixels(-rowHeight); invalidate(); return true; }
                case KeyEvent.KEYCODE_DPAD_RIGHT -> { scrollX += dp(60); clampScrollX(); invalidate(); return true; }
                case KeyEvent.KEYCODE_DPAD_LEFT -> { scrollX -= dp(60); clampScrollX(); invalidate(); return true; }
                default -> {}
            }
            return super.onKeyDown(keyCode, event);
        }

        @Override protected void onDraw(Canvas c) {
            int vw = getWidth(), vh = getHeight();
            c.drawRect(0, 0, vw, vh, bgPaint);
            if (csv == null || stats == null) return;
            int colCount = csv.columnNames.length;
            if (!stats.hasHeader() || colCount == 0) {
                c.drawText("Empty CSV file", vw * 0.5f, vh * 0.5f, emptyPaint);
                return;
            }

            // Binary-search visible column range [visColBegin, visColEnd).
            int dataRight = vw - gutterWidth;
            int visColBegin = findColumnAtX(scrollX);
            if (visColBegin < 0) visColBegin = 0;
            int visColEnd = visColBegin;
            while (visColEnd < colCount && colLefts[visColEnd] - scrollX < dataRight) visColEnd++;

            int dataHeight = Math.max(0, vh - headerHeight);
            int maxRows = dataHeight / rowHeight + 2;
            NativeCsv.RowWindow win = fetchWindow(maxRows, visColBegin, visColEnd);

            Paint.FontMetrics cellFm = cellPaint.getFontMetrics();
            float cellBaselineOff = (rowHeight - (cellFm.bottom - cellFm.top)) * 0.5f - cellFm.top;
            Paint.FontMetrics gutFm = gutterPaint.getFontMetrics();
            float gutBaselineOff = (rowHeight - (gutFm.bottom - gutFm.top)) * 0.5f - gutFm.top;

            // --- Data rows (clipped below header) ---
            c.save();
            c.clipRect(0, headerHeight, vw, vh);
            for (int r = 0; r < win.rowCount(); r++) {
                float y = headerHeight + r * rowHeight - subRowOffset;
                if (y >= vh) break;
                if (y + rowHeight <= headerHeight) continue;

                long rowOff = win.byteStarts()[r];
                long rowNum = win.rowNumbers()[r];
                boolean stripe = (rowNum >= 0 ? (rowNum & 1L) == 1L : (r & 1) == 1);
                c.drawRect(gutterWidth, y, vw, y + rowHeight, stripe ? stripePaint : bgPaint);

                // Gutter cell
                c.drawRect(0, y, gutterWidth, y + rowHeight, gutterBgPaint);
                String numStr = rowNum >= 0 ? Long.toString(rowNum + 1) : "0x" + Long.toHexString(rowOff);
                gutterPaint.setTextAlign(Paint.Align.RIGHT);
                c.drawText(numStr, gutterWidth - dp(8), y + gutBaselineOff, gutterPaint);

                // Visible data cells
                for (int col = visColBegin; col < visColEnd; col++) {
                    float cx = gutterWidth + colLefts[col] - scrollX;
                    int cw = colWidths[col];
                    boolean selected = (rowOff == selRowOffset && col == selCol);
                    if (selected) {
                        c.drawRect(cx, y, cx + cw, y + rowHeight, selBgPaint);
                    }
                    String text = win.cell(r, col);
                    if (!text.isEmpty()) {
                        float avail = Math.max(1f, cw - cellPadX * 2);
                        CharSequence shown = TextUtils.ellipsize(text, cellPaint, avail, TextUtils.TruncateAt.END);
                        boolean numeric = csv.columnNumeric[col];
                        float tx = numeric
                            ? cx + cw - cellPadX - cellPaint.measureText(shown, 0, shown.length())
                            : cx + cellPadX;
                        c.save();
                        c.clipRect(cx + cellPadX * 0.5f, y, cx + cw - cellPadX * 0.5f, y + rowHeight);
                        c.drawText(shown, 0, shown.length(), tx, y + cellBaselineOff, cellPaint);
                        c.restore();
                    }
                    c.drawLine(cx + cw, y, cx + cw, y + rowHeight, gridPaint);
                    if (selected) {
                        c.drawRect(cx + 1, y + 1, cx + cw - 1, y + rowHeight - 1, selStrokePaint);
                    }
                }
                c.drawLine(0, y + rowHeight, vw, y + rowHeight, gridPaint);
            }
            // Gutter right divider
            c.drawLine(gutterWidth, headerHeight, gutterWidth, vh, gridPaint);
            c.restore();

            // --- Pinned header row ---
            Paint.FontMetrics hdrFm = headerPaint.getFontMetrics();
            float hdrBaselineOff = (headerHeight - (hdrFm.bottom - hdrFm.top)) * 0.5f - hdrFm.top;

            c.drawRect(0, 0, vw, headerHeight, headerBgPaint);
            c.save();
            c.clipRect(gutterWidth, 0, vw, headerHeight);
            for (int col = visColBegin; col < visColEnd; col++) {
                float cx = gutterWidth + colLefts[col] - scrollX;
                int cw = colWidths[col];
                String title = csv.columnNames[col];
                float avail = Math.max(1f, cw - cellPadX * 2);
                CharSequence shown = TextUtils.ellipsize(title, headerPaint, avail, TextUtils.TruncateAt.END);
                boolean numeric = csv.columnNumeric[col];
                float tx = numeric
                    ? cx + cw - cellPadX - headerPaint.measureText(shown, 0, shown.length())
                    : cx + cellPadX;
                c.drawText(shown, 0, shown.length(), tx, hdrBaselineOff, headerPaint);
                c.drawLine(cx + cw, 0, cx + cw, headerHeight, gridPaint);
            }
            c.restore();

            // Top-left gutter corner
            c.drawRect(0, 0, gutterWidth, headerHeight, headerBgPaint);
            gutterPaint.setTextAlign(Paint.Align.RIGHT);
            c.drawText("#", gutterWidth - dp(8), hdrBaselineOff, gutterPaint);
            c.drawLine(gutterWidth, 0, gutterWidth, headerHeight, gridPaint);
            c.drawLine(0, headerHeight - 1, vw, headerHeight - 1, gridPaint);
        }
    }
}
