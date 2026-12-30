package org.slate.editor;

import android.app.*;
import android.content.*;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.*;
import android.provider.DocumentsContract;
import android.text.*;
import android.text.method.*;
import android.view.*;
import android.view.inputmethod.InputMethodManager;
import android.widget.*;

import java.util.*;
import java.util.concurrent.*;
import java.util.function.Consumer;
import static java.nio.charset.StandardCharsets.UTF_8;

@SuppressWarnings("deprecation")
public final class MainActivity extends Activity {
    private static final int OPEN = 1, FOLDER = 2, CREATE = 3, NEW_PARENT = 4, LOCATION = 5;
    private Uri locatingFile;
    private static final int SOURCE_PAGE = 32 * 1024, PREVIEW_PAGE = 128 * 1024;
    private static final int HISTORY_BYTES = 8 * 1024 * 1024;
    private final ExecutorService io = Executors.newSingleThreadExecutor();
    private final ExecutorService tabPruner = Executors.newSingleThreadExecutor();
    private EditorFile file;
    private Appearance theme;
    private Navigation navigation;
    private WorkspaceTree workspace;
    private Runnable afterCreate;
    private boolean busy, previewing, loading, readable, wholeSelection;
    private long start, end;
    private String pageText = "", operation = "";
    private long currentTab;
    private LinearLayout root, toolbar, tabBar, modeBar, footer;
    private View modeDivider;
    private FrameLayout body, workspaceFrame;
    private LinearLayout documentColumn;
    private View drawerScrim;
    private boolean wide, drawerOpen, updatingSwitch;
    private ImageButton files;
    private Gallery tabs;
    private Button back, forward, save, more, previous, next, insertTask, insertTable;
    private Switch previewSwitch;
    private TextView brand, status;
    private SourceEditor editor;
    private PreviewPane preview;
    private HtmlPreviewPane htmlPreview;
    private CsvPreviewPane csvPreview;
    private ImagePreviewPane imagePreview;
    private EditorFile htmlFile, csvFile;
    private Uri htmlUri;
    private long editVersion, htmlVersion = -1, csvVersion = -1;
    private String pendingFragment;
    private SeekBar seek;
    private TabAdapter tabAdapter;
    private final ArrayDeque<Change> undo = new ArrayDeque<>(), redo = new ArrayDeque<>();
    private int undoBytes;
    private record Change(long offset, byte[] before, byte[] after) {
        int cost() { return before.length + after.length + 64; }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        theme = new Appearance(this);
        setTheme(theme.dark ? android.R.style.Theme_Material_NoActionBar : android.R.style.Theme_Material_Light_NoActionBar);
        file = new EditorFile();
        navigation = new Navigation(this);
        workspace = new WorkspaceTree(this, theme);
        drawerOpen = state != null && state.getBoolean("filesDrawer");
        if (state != null) locatingFile = state.getParcelable("locatingFile");
        build();
        paint();
        showPage(0, 0);
        Uri launch = getIntent().getData();
        Navigation.Place last = navigation.relative(0);
        if (state == null && launch != null && "content".equals(launch.getScheme())) {
            persist(launch, getIntent());
            requestOpen(launch, -1, 0, null, false, true);
        } else if ((state == null || !state.getBoolean("untitled")) && last != null) {
            followHistory(last, -1, true);
        } else {
            pruneMissingTabs();
        }
    }

    int dp(int units) { return Math.round(getResources().getDisplayMetrics().density * units); }
    AlertDialog.Builder dialog() { return new AlertDialog.Builder(this, theme.dialogTheme()); }
    private LinearLayout row() {
        LinearLayout result = new LinearLayout(this);
        result.setGravity(Gravity.CENTER_VERTICAL);
        return result;
    }
    private Button button(LinearLayout row, String text, String label, Runnable action) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setText(text);
        b.setContentDescription(label);
        b.setAllCaps(false);
        b.setMinWidth(dp(40)); b.setMinimumWidth(dp(40));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setOnClickListener(v -> { if (!busy) action.run(); });
        row.addView(b, -2, dp(48));
        return b;
    }
    private LinearLayout.LayoutParams flex() { return new LinearLayout.LayoutParams(0, -2, 1); }

    private void build() {
        root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setFocusableInTouchMode(true);
        setContentView(root);
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            root.setOnApplyWindowInsetsListener((v, insets) -> {
                android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars()
                    | WindowInsets.Type.displayCutout() | WindowInsets.Type.ime());
                v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return insets;
            });
        }
        toolbar = row();
        toolbar.setPadding(dp(8), 0, 0, 0);
        root.addView(toolbar);
        files = new ImageButton(this, null, android.R.attr.borderlessButtonStyle);
        files.setImageResource(R.drawable.menu_files);
        files.setContentDescription("Files");
        files.setOnClickListener(v -> setDrawerOpen(!drawerOpen));
        toolbar.addView(files, dp(48), dp(48));
        ImageView icon = new ImageView(this);
        icon.setImageResource(R.drawable.slate_icon);
        toolbar.addView(icon, dp(30), dp(30));
        brand = new TextView(this);
        brand.setText("Slate");
        brand.setTextSize(19);
        brand.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        brand.setPadding(dp(6), 0, 0, 0);
        brand.setSingleLine();
        toolbar.addView(brand, flex());
        save = button(toolbar, "Save", "Save file", () -> save(false, null));
        more = button(toolbar, "⋮", "More options", this::menu);
        more.setTextSize(22);

        workspaceFrame = new FrameLayout(this);
        root.addView(workspaceFrame, new LinearLayout.LayoutParams(-1, 0, 1));
        documentColumn = new LinearLayout(this);
        documentColumn.setOrientation(LinearLayout.VERTICAL);
        workspaceFrame.addView(documentColumn, -1, -1);
        drawerScrim = new View(this);
        drawerScrim.setBackgroundColor(0x70000000);
        drawerScrim.setContentDescription("Close Files");
        drawerScrim.setOnClickListener(v -> setDrawerOpen(false));
        workspaceFrame.addView(drawerScrim, -1, -1);
        workspaceFrame.addView(workspace.view(), new FrameLayout.LayoutParams(dp(280), -1, Gravity.START));
        workspaceFrame.addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            if (r - l != oldR - oldL) layoutFiles(r - l);
        });
        layoutFiles(getResources().getDisplayMetrics().widthPixels);
        tabBar = row();
        documentColumn.addView(tabBar);
        back = button(tabBar, "‹", "Previous file", () -> travel(-1));
        back.setTextSize(24);
        tabs = new Gallery(this);
        tabs.setGravity(Gravity.CENTER_VERTICAL);
        tabs.setUnselectedAlpha(1f);
        tabs.setSpacing(dp(2));
        tabAdapter = new TabAdapter();
        tabs.setAdapter(tabAdapter);
        tabs.setOnItemClickListener((p, v, index, id) -> {
            if (busy) return;
            Navigation.Place place = navigation.tab(id);
            if (place != null && !place.uri().equals(file.uri))
                openTab(place);
        });
        tabBar.addView(tabs, new LinearLayout.LayoutParams(0, dp(42), 1));
        forward = button(tabBar, "›", "Next file", () -> travel(1));
        forward.setTextSize(24);

        modeBar = row();
        modeBar.setPadding(dp(12), 0, dp(6), 0);
        previewSwitch = new Switch(this);
        previewSwitch.setText("MD Preview");
        previewSwitch.setContentDescription("Switch preview");
        previewSwitch.setSwitchPadding(dp(8));
        previewSwitch.setTextSize(13);
        previewSwitch.setMinHeight(dp(40));
        previewSwitch.setOnCheckedChangeListener((btn, checked) -> {
            if (!updatingSwitch && !busy && checked != previewing) setPreviewEnabled(checked);
        });
        modeBar.addView(previewSwitch, new LinearLayout.LayoutParams(-2, dp(40)));
        modeBar.addView(new View(this), flex());
        insertTask = button(modeBar, "+ ☐", "Insert checklist item", () -> insertMarkdownSnippet("task"));
        insertTask.setLayoutParams(new LinearLayout.LayoutParams(-2, dp(40)));
        insertTable = button(modeBar, "+ Table", "Insert table", () -> insertMarkdownSnippet("table"));
        insertTable.setLayoutParams(new LinearLayout.LayoutParams(-2, dp(40)));
        modeBar.setVisibility(View.GONE);
        documentColumn.addView(modeBar, -1, dp(44));
        modeDivider = new View(this);
        modeDivider.setVisibility(View.GONE);
        documentColumn.addView(modeDivider, -1, Math.max(1, dp(1)));

        body = new FrameLayout(this);
        documentColumn.addView(body, new LinearLayout.LayoutParams(-1, 0, 1));
        editor = new SourceEditor();
        editor.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE
            | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        editor.setTypeface(Typeface.MONOSPACE);
        editor.setTextSize(15);
        editor.setBackgroundColor(theme.background());
        editor.setGravity(Gravity.TOP | Gravity.START);
        editor.setPadding(dp(16), dp(12), dp(16), dp(12));
        editor.setVerticalScrollBarEnabled(true);
        editor.setHorizontallyScrolling(false);
        editor.setSaveEnabled(false);
        editor.setHint("Write here…");
        editor.setFilters(new InputFilter[]{(source, from, to, dest, dstart, dend) -> {
            if (!loading && to - from > 1024 * 1024) {
                toast("Paste up to 1 MiB of text at a time.");
                return dest.subSequence(dstart, dend);
            }
            return null;
        }});
        editor.addTextChangedListener(new TextWatcher() {
            int changedAt, removed, inserted;
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {
                changedAt = start;
                removed = count;
                inserted = after;
            }
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {}
            @Override public void afterTextChanged(Editable s) {
                if (!loading && !busy) applyText(s.toString(), changedAt, removed, inserted);
            }
        });
        body.addView(editor, -1, -1);
        footer = row();
        footer.setPadding(dp(6), 0, dp(6), 0);
        documentColumn.addView(footer);
        previous = button(footer, "‹", "Previous page", () -> showPage(Math.max(0, start - (previewing ? PREVIEW_PAGE : SOURCE_PAGE)), 0, true));
        status = new TextView(this);
        status.setTextSize(12);
        status.setPadding(dp(6), 0, dp(6), 0);
        footer.addView(status, flex());
        seek = new SeekBar(this);
        seek.setContentDescription("Document position");
        seek.setMax(10000);
        footer.addView(seek, new LinearLayout.LayoutParams(dp(96), dp(36)));
        seek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean user) {}
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {
                if (busy) return;
                if (previewing && csv() && csvPreview != null) {
                    csvPreview.seekToFraction(bar.getProgress() / 10000.0);
                } else {
                    showPage(Math.round((bar.getProgress() / 10000.0) * file.document.size()), 0);
                }
            }
        });
        next = button(footer, "›", "Next page", () -> showPage(end, 0, true));
    }

    private void layoutFiles(int width) {
        wide = width >= dp(700);
        int paneWidth = wide ? dp(280) : Math.max(1, Math.min(dp(320), width - dp(48)));
        FrameLayout.LayoutParams pane = (FrameLayout.LayoutParams)workspace.view().getLayoutParams();
        if (pane.width != paneWidth) {
            pane.width = paneWidth;
            workspace.view().setLayoutParams(pane);
        }
        FrameLayout.LayoutParams content = (FrameLayout.LayoutParams)documentColumn.getLayoutParams();
        int margin = wide ? paneWidth : 0;
        if (content.getMarginStart() != margin) {
            content.setMarginStart(margin);
            documentColumn.setLayoutParams(content);
        }
        boolean open = wide || drawerOpen;
        workspace.view().setVisibility(open ? View.VISIBLE : View.GONE);
        drawerScrim.setVisibility(drawerOpen && !wide ? View.VISIBLE : View.GONE);
        documentColumn.setImportantForAccessibility(drawerOpen && !wide ? View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS
            : View.IMPORTANT_FOR_ACCESSIBILITY_AUTO);
        files.setVisibility(wide ? View.GONE : View.VISIBLE);
        workspace.visible(open);
    }

    private void setDrawerOpen(boolean open) {
        if (open && editor != null)
            ((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(editor.getWindowToken(), 0);
        drawerOpen = open;
        layoutFiles(workspaceFrame.getWidth() > 0 ? workspaceFrame.getWidth() : getResources().getDisplayMetrics().widthPixels);
        if (open && !wide) workspace.view().requestFocus();
    }

    void showFiles() { setDrawerOpen(true); }

    private final class TabAdapter extends BaseAdapter {
        private int count;
        void refresh() {
            count = navigation.tabCount();
            notifyDataSetChanged();
        }
        @Override public int getCount() { return count; }
        @Override public Navigation.Place getItem(int index) { return navigation.tabAt(index); }
        @Override public long getItemId(int index) {
            Navigation.Place place = getItem(index);
            return place == null ? AdapterView.INVALID_ROW_ID : place.tab();
        }
        @Override public boolean hasStableIds() { return true; }
        @Override public View getView(int index, View reuse, ViewGroup parent) {
            TextView label = reuse instanceof TextView ? (TextView)reuse : new TextView(MainActivity.this);
            Navigation.Place place = getItem(index);
            if (place == null) { label.setText(""); label.setContentDescription(null); return label; }
            boolean active = place.tab() == currentTab;
            label.setText(place.name());
            label.setContentDescription(place.name() + (active ? ", current tab" : ""));
            label.setTextColor(active ? theme.text() : theme.muted());
            label.setTypeface(Typeface.DEFAULT, active ? Typeface.BOLD : Typeface.NORMAL);
            label.setBackgroundColor(active ? theme.background() : theme.surface());
            label.setGravity(Gravity.CENTER);
            label.setSingleLine();
            label.setEllipsize(TextUtils.TruncateAt.END);
            label.setMaxWidth(dp(190));
            label.setPadding(dp(14), 0, dp(14), 0);
            label.setLayoutParams(new Gallery.LayoutParams(-2, dp(38)));
            return label;
        }
    }

    private void updateTabs() {
        Navigation.Place place = navigation.relative(0);
        workspace.select(file.uri);
        currentTab = file.uri != null && place != null && file.uri.equals(place.uri()) ? place.tab() : 0;
        tabAdapter.refresh();
        if (currentTab > 0) tabs.setSelection(navigation.indexOf(currentTab), false);
        tabBar.setVisibility(tabAdapter.getCount() > 0 ? View.VISIBLE : View.GONE);
        back.setEnabled(!busy && navigation.relative(currentTab == 0 ? 0 : -1) != null);
        forward.setEnabled(!busy && currentTab != 0 && navigation.relative(1) != null);
    }

    private void travel(int delta) {
        Navigation.Place p = navigation.relative(currentTab == 0 && delta < 0 ? 0 : delta);
        if (p != null) followHistory(p, delta, false);
    }

    private record HistoryTarget(EditorFile file, Navigation.Place place) {}
    private record HistoryOutcome(HistoryTarget opened, List<Uri> removed) {}

    private static boolean isMissingFileError(Throwable ex) {
        for (Throwable cur = ex; cur != null; cur = cur.getCause()) {
            if (cur instanceof java.io.FileNotFoundException
                || cur instanceof SecurityException
                || cur instanceof IllegalArgumentException) {
                return true;
            }
            if (cur instanceof java.io.IOException || cur instanceof IllegalStateException) {
                String msg = cur.getMessage();
                if (msg != null) {
                    String lower = msg.toLowerCase(Locale.ROOT);
                    if (lower.contains("no such file") || lower.contains("enoent")
                        || lower.contains("not found") || lower.contains("does not exist")
                        || lower.contains("no longer available")
                        || lower.contains("could not open this file")) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    private boolean isFileAvailable(Uri uri) {
        if (uri == null) return false;
        try (android.os.ParcelFileDescriptor fd = getContentResolver().openFileDescriptor(uri, "r")) {
            return fd != null;
        } catch (Exception ex) {
            return !isMissingFileError(ex);
        }
    }

    private void forgetMissingFile(Uri uri) {
        try { navigation.remove(uri); }
        catch (RuntimeException ignored) {}
        try { DirectoryIndex.get(this).deleteDocument(uri); }
        catch (RuntimeException ignored) {}
    }

    private boolean startupPruned;

    private void pruneMissingTabsOnce() {
        if (startupPruned) return;
        startupPruned = true;
        pruneMissingTabs();
    }

    private void pruneMissingTabs() {
        tabPruner.execute(() -> {
            if (isDestroyed()) return;
            Uri active = file.uri;
            List<Navigation.Place> open = navigation.openTabs(100);
            ArrayList<Uri> removed = new ArrayList<>();
            for (Navigation.Place tab : open) {
                if (isDestroyed()) return;
                if (active != null && Workspace.documentKey(active).equals(Workspace.documentKey(tab.uri()))) continue;
                if (!isFileAvailable(tab.uri())) {
                    forgetMissingFile(tab.uri());
                    removed.add(tab.uri());
                }
            }
            if (!removed.isEmpty()) {
                runOnUiThread(() -> {
                    if (isDestroyed()) return;
                    for (Uri gone : removed) workspace.removeMissingFile(gone);
                    updateTabs();
                });
            }
        });
    }

    private void openTab(Navigation.Place place) {
        if (busy || place == null) return;
        leave(() -> {
            remember();
            runIO("Opening file…", () -> {
                try {
                    return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, place.uri()), place), Collections.emptyList());
                } catch (Exception ex) {
                    if (!isMissingFileError(ex)) throw ex;
                    forgetMissingFile(place.uri());
                    return new HistoryOutcome(null, Collections.singletonList(place.uri()));
                }
            }, outcome -> {
                for (Uri gone : outcome.removed()) workspace.removeMissingFile(gone);
                if (outcome.opened() == null) {
                    updateTabs();
                    toast("Closed missing file: " + place.name());
                    return;
                }
                Navigation.Place target = outcome.opened().place();
                install(outcome.opened().file(), target.offset(), 0, target);
            });
        });
    }

    private void followHistory(Navigation.Place place, int direction) {
        followHistory(place, direction, false);
    }

    private void followHistory(Navigation.Place place, int direction, boolean fallbackAnyTab) {
        leave(() -> {
            remember();
            runIO("Opening file…", () -> {
                ArrayList<Uri> removed = new ArrayList<>();
                Navigation.Place target = place;
                while (target != null && !isDestroyed()) {
                    try {
                        return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, target.uri()), target), removed);
                    } catch (Exception ex) {
                        if (!isMissingFileError(ex)) throw ex;
                        long prevVisit = target.visit();
                        forgetMissingFile(target.uri());
                        removed.add(target.uri());
                        target = navigation.from(prevVisit, direction);
                    }
                }
                if (fallbackAnyTab && !isDestroyed()) {
                    Navigation.Place forward = navigation.from(place.visit(), -direction);
                    while (forward != null && !isDestroyed()) {
                        try {
                            return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, forward.uri()), forward), removed);
                        } catch (Exception ex) {
                            if (!isMissingFileError(ex)) throw ex;
                            long prevVisit = forward.visit();
                            forgetMissingFile(forward.uri());
                            removed.add(forward.uri());
                            forward = navigation.from(prevVisit, -direction);
                        }
                    }
                    while (!isDestroyed()) {
                        Navigation.Place candidate = navigation.tabAt(0);
                        if (candidate == null) break;
                        try {
                            return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, candidate.uri()), candidate), removed);
                        } catch (Exception ex) {
                            if (!isMissingFileError(ex)) throw ex;
                            forgetMissingFile(candidate.uri());
                            removed.add(candidate.uri());
                        }
                    }
                }
                return new HistoryOutcome(null, removed);
            }, outcome -> {
                for (Uri gone : outcome.removed()) workspace.removeMissingFile(gone);
                if (outcome.opened() == null) {
                    updateTabs();
                    if (!fallbackAnyTab) toast("The file is no longer available.");
                    else if (!outcome.removed().isEmpty()) {
                        int n = outcome.removed().size();
                        toast("Closed " + n + (n == 1 ? " missing tab." : " missing tabs."));
                    }
                    if (fallbackAnyTab) pruneMissingTabsOnce();
                    return;
                }
                Navigation.Place target = outcome.opened().place();
                install(outcome.opened().file(), target.offset(), 0, target);
                if (!outcome.removed().isEmpty()) {
                    int n = outcome.removed().size();
                    toast("Closed " + n + (n == 1 ? " missing tab." : " missing tabs."));
                }
                if (fallbackAnyTab) pruneMissingTabsOnce();
            });
        });
    }

    private void paint() {
        workspace.paint();
        files.setColorFilter(theme.accent());
        root.setBackgroundColor(theme.surface());
        body.setBackgroundColor(theme.background());
        editor.setBackgroundColor(theme.background());
        editor.setTextColor(theme.text());
        editor.setHintTextColor(theme.muted());
        if (Build.VERSION.SDK_INT >= 29 && editor.getTextCursorDrawable() != null) {
            android.graphics.drawable.Drawable cursor = editor.getTextCursorDrawable().mutate();
            cursor.setTint(theme.accent());
            editor.setTextCursorDrawable(cursor);
        }
        editor.setHighlightColor((theme.accent() & 0x00ffffff) | 0x66000000);
        status.setTextColor(theme.muted());
        brand.setTextColor(theme.text());
        seek.setProgressTintList(ColorStateList.valueOf(theme.accent()));
        seek.setThumbTintList(ColorStateList.valueOf(theme.accent()));
        for (Button b : new Button[]{back, forward, save, more, previous, next, insertTask, insertTable}) {
            b.setTextColor(new ColorStateList(new int[][]{{-android.R.attr.state_enabled}, {}},
                new int[]{(theme.muted() & 0xffffff) | 0x65000000, theme.accent()}));
        }
        modeBar.setBackgroundColor(theme.surface());
        modeDivider.setBackgroundColor((theme.muted() & 0xffffff) | 0x38000000);
        previewSwitch.setTextColor(theme.text());
        previewSwitch.setThumbTintList(new ColorStateList(
            new int[][]{{android.R.attr.state_checked}, {}},
            new int[]{theme.accent(), theme.muted()}));
        previewSwitch.setTrackTintList(new ColorStateList(
            new int[][]{{android.R.attr.state_checked}, {}},
            new int[]{(theme.accent() & 0xffffff) | 0x66000000, (theme.muted() & 0xffffff) | 0x44000000}));
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(theme.dark ? 0 : View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        getWindow().setStatusBarColor(theme.surface());
        getWindow().setNavigationBarColor(theme.surface());
        updateTabs();
        if (preview != null) preview.restyle(theme, readable);
        if (csvPreview != null) csvPreview.restyle(theme);
        if (imagePreview != null) imagePreview.restyle(theme);
    }

    private boolean markdown() {
        String n = file.name.toLowerCase(Locale.ROOT);
        return n.endsWith(".md") || n.endsWith(".markdown") || n.endsWith(".mdown");
    }
    private boolean html() { return HtmlPreviewPane.isHtml(file.name); }
    private boolean csv() { return CsvPreviewPane.isCsv(file.name); }
    private boolean image() { return ImagePreviewPane.isImage(file.name); }
    private boolean hasSource() { return !image(); }
    private boolean previewable() { return markdown() || html() || csv() || image(); }
    private boolean toggleablePreview() { return hasSource() && previewable(); }
    private long caret() {
        if (previewing) {
            if (csv() && csvPreview != null) return csvPreview.currentByteOffset();
            return start;
        }
        int point = Math.max(0, Math.min(editor.getSelectionStart(), pageText.length()));
        return start + pageText.substring(0, point).getBytes(UTF_8).length;
    }
    private long boundary(long target) {
        long b = file.document.boundary(target);
        if (b < 0) throw new IllegalStateException("Unable to read page boundary");
        return b;
    }

    private void showPage(long offset, int selectedBytes) {
        showPage(offset, selectedBytes, false);
    }

    private void showPage(long offset, int selectedBytes, boolean atPageStart) {
        if (image()) { previewing = true; showImage(); return; }
        removeImagePreview();
        if (previewing && html()) { showHtml(offset); return; }
        if (previewing && csv()) { showCsv(offset); return; }
        removeCsvPreview();
        if (htmlPreview != null) {
            if (htmlFile != file || !html()) removeHtmlPreview();
            else htmlPreview.setVisibility(View.GONE);
        }
        long size = file.document.size();
        long point = Math.max(0, Math.min(size, offset));
        int unit = previewing ? PREVIEW_PAGE : SOURCE_PAGE;
        long page = Math.min(point, Math.max(0, size - 1)) / unit;
        try {
            long nominal = atPageStart ? point : page * unit;
            long first = boundary(nominal);
            if (!atPageStart && first > point && page > 0) { nominal -= unit; first = boundary(nominal); }
            long last = boundary(size - nominal <= unit ? size : nominal + unit);
            byte[] bytes = file.document.read(first, (int)(last - first));
            String text = new String(bytes, UTF_8);
            readable = Arrays.equals(bytes, text.getBytes(UTF_8));
            loading = true;
            wholeSelection = false;
            start = first; end = last; pageText = text;
            if (previewing) {
                if (preview == null) {
                    ((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(editor.getWindowToken(), 0);
                    editor.setVisibility(View.GONE);
                    editor.setText("");
                    preview = new PreviewPane(this, this::applyPreviewEdit, new PreviewPane.LinkListener() {
                        @Override public void onOpenLocal(Uri target, String fragment) {
                            requestOpen(target, -1, 0, null, false, false, fragment);
                        }
                        @Override public void onOpenExternal(String url) {
                            try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url))); }
                            catch (ActivityNotFoundException ex) { toast("No app available to open this link."); }
                        }
                        @Override public void onLinkMessage(String message) { toast(message); }
                    });
                    body.addView(preview, -1, -1);
                }
                String fragment = pendingFragment;
                pendingFragment = null;
                preview.render(text, theme, readable, file.uri, workspace.searchFolders(), fragment);
            } else {
                removePreview();
                editor.setVisibility(View.VISIBLE);
                editor.setText(text);
                int cursorBytes = (int)Math.max(0, Math.min(bytes.length, point - first));
                int selectionEnd = (int)Math.min(bytes.length, (long)cursorBytes + selectedBytes);
                int a = new String(bytes, 0, cursorBytes, UTF_8).length();
                int b = new String(bytes, 0, selectionEnd, UTF_8).length();
                editor.setFocusableInTouchMode(readable);
                editor.setEnabled(!busy && readable);
                if (selectedBytes > 0 && readable) editor.requestFocus();
                editor.setSelection(Math.min(a, text.length()), Math.min(b, text.length()));
                editor.scrollTo(0, 0);
                editor.setCursorVisible(readable);
            }
        } catch (Exception e) {
            readable = false;
            if (isMissingFileError(e) && file.uri != null && !file.dirty) {
                Uri gone = file.uri;
                forgetMissingFile(gone);
                workspace.removeMissingFile(gone);
                resetDocument();
                toast("Closed missing file.");
                return;
            }
            error(e);
        } finally {
            loading = false;
            refresh();
        }
    }

    private void showHtml(long offset) {
        removePreview();
        removeCsvPreview();
        removeImagePreview();
        ((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(editor.getWindowToken(), 0);
        editor.setVisibility(View.GONE);
        long size = file.document.size();
        start = Math.max(0, Math.min(size, offset));
        end = size;
        readable = true;
        wholeSelection = false;
        if (htmlPreview != null && htmlFile == file && editVersion == htmlVersion &&
            java.util.Objects.equals(htmlUri, file.uri)) {
            htmlPreview.setVisibility(View.VISIBLE);
            refresh();
            return;
        }
        if (htmlPreview != null) htmlPreview.setVisibility(View.GONE);
        EditorFile opened = file;
        runIO("Loading HTML…", () -> size <= HtmlPreviewPane.LIMIT ? opened.document.read(0, (int)size) : null,
            bytes -> {
                if (htmlPreview == null) {
                    htmlPreview = new HtmlPreviewPane(this, target -> requestOpen(target, -1, 0, null));
                    body.addView(htmlPreview, -1, -1);
                }
                htmlFile = opened;
                htmlUri = opened.uri;
                htmlVersion = editVersion;
                htmlPreview.render(opened.uri, opened.name, workspace.searchFolders(), bytes);
                htmlPreview.setVisibility(View.VISIBLE);
            });
    }

    private void clearEditorText() {
        loading = true;
        try {
            editor.setVisibility(View.GONE);
            editor.setText("");
        } finally {
            loading = false;
        }
    }

    private void showCsv(long offset) {
        removePreview();
        removeHtmlPreview();
        removeImagePreview();
        ((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(editor.getWindowToken(), 0);
        clearEditorText();
        long size = file.document.size();
        start = Math.max(0, Math.min(size, offset));
        end = size;
        readable = true;
        wholeSelection = false;
        if (csvPreview == null) {
            csvPreview = new CsvPreviewPane(this, theme, this::refresh);
            body.addView(csvPreview, -1, -1);
        }
        if (csvFile != file || csvVersion != editVersion) {
            csvFile = file;
            csvVersion = editVersion;
            csvPreview.show(file.document, start);
        }
        csvPreview.setVisibility(View.VISIBLE);
        refresh();
    }

    private void showImage() {
        removePreview();
        removeHtmlPreview();
        removeCsvPreview();
        ((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(editor.getWindowToken(), 0);
        clearEditorText();
        long size = file.document.size();
        start = 0;
        end = size;
        readable = true;
        wholeSelection = false;
        if (imagePreview == null) {
            imagePreview = new ImagePreviewPane(this, theme, this::refresh);
            body.addView(imagePreview, -1, -1);
        }
        imagePreview.show(file.document, file.uri);
        imagePreview.setVisibility(View.VISIBLE);
        refresh();
    }

    private void removeCsvPreview() {
        if (csvPreview == null) return;
        body.removeView(csvPreview);
        csvPreview.destroy();
        csvPreview = null;
        csvFile = null;
        csvVersion = -1;
    }

    private void removeImagePreview() {
        if (imagePreview == null) return;
        body.removeView(imagePreview);
        imagePreview.destroy();
        imagePreview = null;
    }

    private void removeHtmlPreview() {
        if (htmlPreview == null) return;
        body.removeView(htmlPreview);
        htmlPreview.destroy();
        htmlPreview = null;
        htmlFile = null;
        htmlUri = null;
    }

    private void reloadHtml() {
        htmlVersion = -1;
        showHtml(start);
    }

    private void removePreview() {
        if (preview != null) {
            body.removeView(preview);
            preview.destroy();
            preview = null;
        }
    }

    private void refresh() {
        long size = file.document.size();
        boolean inCsv = previewing && csv() && csvPreview != null;
        boolean inImage = previewing && image() && imagePreview != null;
        boolean pages = !(previewing && (html() || csv() || image())) && (start != 0 || end < size);
        boolean csvScrub = inCsv && size > 64 * 1024;
        if (busy) {
            status.setText(operation);
        } else if (inImage) {
            String summary = imagePreview.statusSummary();
            status.setText(file.name + (summary.isEmpty() ? "" : "  ·  " + summary) + "  ·  " + size + " bytes");
        } else if (inCsv) {
            String summary = csvPreview.statusSummary();
            status.setText((file.dirty ? "• " : "") + file.name + (summary.isEmpty() ? "" : "  ·  " + summary));
        } else {
            status.setText((file.dirty ? "• " : "") + (currentTab == 0 || !pages ? file.name + "  ·  " : "")
                + (wholeSelection ? "All bytes selected" : pages ? start + "–" + end + " of " + size : size + " bytes")
                + (!readable ? "  ·  Invalid UTF-8 (read only)" : ""));
        }
        boolean showModeBar = toggleablePreview();
        modeBar.setVisibility(showModeBar ? View.VISIBLE : View.GONE);
        modeDivider.setVisibility(showModeBar ? View.VISIBLE : View.GONE);
        if (showModeBar) {
            updatingSwitch = true;
            try {
                previewSwitch.setText(markdown() ? "MD Preview" : html() ? "HTML Preview" : "CSV Preview");
                previewSwitch.setChecked(previewing);
            } finally {
                updatingSwitch = false;
            }
            previewSwitch.setEnabled(!busy && readable);
            int mdTools = markdown() && readable ? View.VISIBLE : View.GONE;
            insertTask.setVisibility(mdTools);
            insertTable.setVisibility(mdTools);
            insertTask.setEnabled(!busy);
            insertTable.setEnabled(!busy);
        }
        previous.setVisibility(pages ? View.VISIBLE : View.GONE);
        next.setVisibility(pages ? View.VISIBLE : View.GONE);
        seek.setVisibility(pages || csvScrub ? View.VISIBLE : View.GONE);
        previous.setEnabled(!busy && start > 0);
        next.setEnabled(!busy && end < size);
        if (csvScrub) {
            seek.setProgress((int)Math.round(10000.0 * csvPreview.scrollFraction()));
        } else {
            seek.setProgress(size == 0 ? 0 : (int)Math.round(10000.0 * start / size));
        }
        editor.setEnabled(!busy && readable && hasSource());
        save.setVisibility(hasSource() ? View.VISIBLE : View.GONE);
        save.setEnabled(!busy && hasSource() && (file.dirty || file.uri == null));
        files.setEnabled(!busy);
        more.setEnabled(!busy);
        seek.setEnabled(!busy);
    }

    private void withCommittedPreview(Runnable action) {
        if (previewing && preview != null) preview.commitEdit(action);
        else action.run();
    }

    private void togglePreview() {
        setPreviewEnabled(!previewing);
    }

    private void setPreviewEnabled(boolean enabled) {
        if (!toggleablePreview() || enabled == previewing) return;
        Runnable apply = () -> {
            if (isDestroyed() || !toggleablePreview() || enabled == previewing) return;
            long offset = caret();
            previewing = enabled;
            if (file.uri != null) navigation.remember(offset, previewing);
            showPage(offset, 0);
        };
        if (previewing && preview != null) preview.commitEdit(apply);
        else apply.run();
    }

    private boolean defaultMarkdownPreview() {
        return getPreferences(MODE_PRIVATE).getBoolean("mdPreviewDefault", true);
    }

    private void setDefaultMarkdownPreview(boolean enabled) {
        getPreferences(MODE_PRIVATE).edit().putBoolean("mdPreviewDefault", enabled).apply();
        if (markdown() && previewing != enabled) setPreviewEnabled(enabled);
        toast(enabled ? "Markdown files will open in Preview." : "Markdown preview disabled by default.");
    }

    private void insertMarkdownSnippet(String kind) {
        if (busy || !markdown() || !readable) return;
        if (previewing && preview != null) {
            preview.insertBlock(kind);
            return;
        }
        Editable text = editor.getText();
        if (text == null) return;
        int pos = Math.max(0, Math.min(editor.getSelectionStart(), text.length()));
        boolean needNewline = pos > 0 && text.charAt(pos - 1) != '\n';
        String snippet;
        int cursorOffset;
        if ("task".equals(kind)) {
            snippet = (needNewline ? "\n" : "") + "- [ ] ";
            cursorOffset = snippet.length();
        } else {
            String prefix = pos == 0 ? "" : (needNewline ? "\n\n" : (pos > 1 && text.charAt(pos - 2) == '\n' ? "" : "\n"));
            snippet = prefix + "| Column 1 | Column 2 |\n| --- | --- |\n| [ ] Task 1 |  |\n";
            cursorOffset = prefix.length() + 2;
        }
        text.insert(pos, snippet);
        editor.requestFocus();
        editor.setSelection(Math.min(text.length(), pos + cursorOffset));
    }

    private void applyPreviewEdit(long pageByteOffset, long eraseBytes, String inserted, boolean coalesce) {
        if (busy || !previewing || !readable || pageByteOffset < 0) return;
        long offset = start + pageByteOffset;
        long size = file.document.size();
        if (offset > size) return;
        long removed = Math.min(Math.max(0, eraseBytes), size - offset);
        byte[] added = inserted.getBytes(UTF_8);
        if (removed == 0 && added.length == 0) return;
        try {
            byte[] erased = removed > 0 && removed <= HISTORY_BYTES
                ? file.document.read(offset, (int)removed) : new byte[0];
            file.document.replace(offset, removed, added);
            ++editVersion;
            record(offset, removed, erased, added, coalesce);
            file.dirty = true;
            end += added.length - removed;
            // Avoid copying a full 128 KiB String on every preview keystroke; re-read lazily only if repainted.
            pageText = null;
            refresh();
        } catch (Exception ex) {
            error(ex);
            showPage(start, 0);
        }
    }

    private void applyText(String updated, int begin, int oldCount, int newCount) {
        if (pageText.equals(updated)) return;
        int a = begin + oldCount, b = begin + newCount;
        if (wholeSelection) {
            begin = 0;
            a = pageText.length();
            b = updated.length();
        } else {
            // Some input methods modify one half of a surrogate pair. Include
            // the unchanged half when calculating the corresponding UTF-8 edit.
            if (begin > 0 && Character.isHighSurrogate(pageText.charAt(begin - 1))) begin--;
            if (a < pageText.length() && Character.isLowSurrogate(pageText.charAt(a))) { a++; b++; }
        }
        long offset = start + pageText.substring(0, begin).getBytes(UTF_8).length;
        byte[] erased = pageText.substring(begin, a).getBytes(UTF_8);
        byte[] added = updated.substring(begin, b).getBytes(UTF_8);
        long removed = erased.length;
        boolean global = wholeSelection;
        if (global) { offset = 0; removed = file.document.size(); }
        try {
            if (global && removed < HISTORY_BYTES) erased = file.document.read(0, (int)removed);
            file.document.replace(offset, removed, added);
            ++editVersion;
            record(offset, removed, erased, added, false);
            file.dirty = true;
            end += added.length - removed;
            pageText = updated;
            wholeSelection = false;
            if (global || end - start > SOURCE_PAGE * 2 || (end <= start && file.document.size() != 0)) {
                long cursor = offset + added.length;
                EditorFile edited = file;
                editor.post(() -> { if (file == edited && !busy && !previewing) showPage(cursor, 0); });
            }
            refresh();
        } catch (Exception ex) { error(ex); showPage(offset, 0); }
    }

    private void record(long offset, long removed, byte[] before, byte[] after, boolean coalesce) {
        redo.clear();
        if (removed + after.length + 64 > HISTORY_BYTES) { undo.clear(); undoBytes = 0; return; }
        if (coalesce && removed == 0 && before.length == 0 && !undo.isEmpty()) {
            Change last = undo.getLast();
            if (last.before.length == 0 && offset == last.offset + last.after.length
                && last.after.length + after.length <= 4096) {
                byte[] merged = Arrays.copyOf(last.after, last.after.length + after.length);
                System.arraycopy(after, 0, merged, last.after.length, after.length);
                undo.removeLast();
                Change combined = new Change(last.offset, last.before, merged);
                undoBytes += after.length;
                undo.add(combined);
                while (undoBytes > HISTORY_BYTES) undoBytes -= undo.removeFirst().cost();
                return;
            }
        }
        Change edit = new Change(offset, before, after);
        while (undoBytes + edit.cost() > HISTORY_BYTES) undoBytes -= undo.removeFirst().cost();
        undo.add(edit);
        undoBytes += edit.cost();
    }

    private void changeHistory(boolean backwards) {
        ArrayDeque<Change> from = backwards ? undo : redo;
        if (from.isEmpty()) return;
        Change edit = from.getLast();
        byte[] remove = backwards ? edit.after : edit.before;
        byte[] insert = backwards ? edit.before : edit.after;
        try {
            file.document.replace(edit.offset, remove.length, insert);
            ++editVersion;
            from.removeLast();
            (backwards ? redo : undo).add(edit);
            undoBytes += backwards ? -edit.cost() : edit.cost();
            file.dirty = true;
            if (!markdown() && !csv()) previewing = false;
            showPage(edit.offset + insert.length, 0);
        } catch (Exception e) { error(e); }
    }

    private class SourceEditor extends EditText {
        SourceEditor() { super(MainActivity.this); }
        @Override public boolean onTextContextMenuItem(int id) {
            if (id == android.R.id.undo || id == android.R.id.redo) {
                changeHistory(id == android.R.id.undo);
                return true;
            }
            if (id == android.R.id.selectAll && (start != 0 || end < file.document.size())) {
                selectAll();
                wholeSelection = true;
                refresh();
                return true;
            }
            if (wholeSelection && (id == android.R.id.copy || id == android.R.id.cut)) {
                long size = file.document.size();
                if (size > 256 * 1024) {
                    toast("This selection exceeds the 256 KiB clipboard limit.");
                    return true;
                }
                android.content.ClipboardManager clipboard = (android.content.ClipboardManager)getSystemService(CLIPBOARD_SERVICE);
                clipboard.setPrimaryClip(ClipData.newPlainText(file.name, new String(file.document.read(0, (int)size), UTF_8)));
                if (id == android.R.id.cut) getText().clear();
                return true;
            }
            return super.onTextContextMenuItem(id);
        }
        @Override protected void onSelectionChanged(int a, int b) {
            super.onSelectionChanged(a, b);
            // An actual caret/selection gesture cancels whole-document selection.
            // TextWatcher still sees it during replacement, before the next input.
            if (wholeSelection && !loading && getText().toString().equals(pageText) &&
                (Math.min(a,b) != 0 || Math.max(a,b) != length())) {
                wholeSelection = false;
                refresh();
            }
        }
    }

    private void menu() {
        PopupMenu menu = new PopupMenu(new ContextThemeWrapper(this,
            theme.dark ? android.R.style.Theme_Material : android.R.style.Theme_Material_Light), more);
        item(menu, "New file…", true, workspace::newFile);
        item(menu, "New untitled document", true, () -> leave(this::newFile));
        if (file.uri != null) {
            item(menu, "Rename file…", true, () -> promptRename(file.uri, file.name));
            String altExt = Workspace.alternateTextExtension(file.name);
            if (altExt != null) {
                String nextName = Workspace.withExtension(file.name, altExt);
                item(menu, "Rename to " + altExt, true, () -> renameFile(file.uri, file.name, nextName));
            }
            item(menu, "Show in folder…", true, () -> workspace.showFolder(file.uri));
            item(menu, "Delete file…", true, () -> deleteFile(file.uri, file.name));
        }
        if (currentTab != 0) {
            item(menu, "Close tab", true, this::closeCurrentTab);
        }
        item(menu, "Open file…", true, this::pickFile);
        item(menu, "Open folder…", true, this::pickFolder);
        if (workspace.hasFolder()) {
            item(menu, "Browse folder", true, this::showFiles);
            item(menu, "Find in folder…", true, () -> { showFiles(); workspace.focusSearch(); });
        }
        if (hasSource()) {
            item(menu, "Save as…", true, () -> save(true, null));
        }
        if (previewing && html()) item(menu, "Reload HTML preview", true, this::reloadHtml);
        if (markdown()) {
            boolean def = defaultMarkdownPreview();
            item(menu, def ? "Disable MD preview by default" : "Enable MD preview by default", true,
                () -> setDefaultMarkdownPreview(!def));
        }
        if (hasSource()) {
            item(menu, "Undo", !undo.isEmpty(), () -> changeHistory(true));
            item(menu, "Redo", !redo.isEmpty(), () -> changeHistory(false));
        }
        item(menu, "Appearance…", true, () -> theme.edit(this, this::paint));
        menu.show();
    }

    private void closeCurrentTab() {
        if (busy || currentTab == 0) return;
        leave(() -> {
            remember();
            long closing = currentTab;
            Navigation.Place next = navigation.adjacentTab(closing);
            navigation.closeTab(closing);
            file.dirty = false;
            if (next == null) {
                resetDocument();
                return;
            }
            runIO("Opening file…", () -> {
                ArrayList<Uri> removed = new ArrayList<>();
                Navigation.Place target = next;
                while (target != null && !isDestroyed()) {
                    try {
                        return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, target.uri()), target), removed);
                    } catch (Exception ex) {
                        if (!isMissingFileError(ex)) throw ex;
                        Navigation.Place fallback = navigation.adjacentTab(target.tab());
                        forgetMissingFile(target.uri());
                        removed.add(target.uri());
                        target = fallback;
                    }
                }
                return new HistoryOutcome(null, removed);
            }, outcome -> {
                for (Uri gone : outcome.removed()) workspace.removeMissingFile(gone);
                if (outcome.opened() == null) {
                    resetDocument();
                    return;
                }
                Navigation.Place target = outcome.opened().place();
                install(outcome.opened().file(), target.offset(), 0, target);
            });
        });
    }

    private void item(PopupMenu menu, String title, boolean enabled, Runnable action) {
        menu.getMenu().add(title).setEnabled(enabled).setOnMenuItemClickListener(i -> { action.run(); return true; });
    }

    private void newFile() {
        remember();
        resetDocument();
    }

    private void resetDocument() {
        file.close();
        file = new EditorFile();
        previewing = false;
        undo.clear(); redo.clear(); undoBytes = 0;
        updateTabs();
        showPage(0, 0);
    }
    void pickFile() {
        if (busy) return;
        startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), OPEN);
    }
    void pickFolder() { startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), FOLDER); }
    void pickLocation(Uri file, Uri hint) {
        locatingFile = file;
        startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
            .putExtra(DocumentsContract.EXTRA_INITIAL_URI,hint), LOCATION);
    }
    void pickNewParent() { if (!busy) startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), NEW_PARENT); }

    private void persist(Uri uri, Intent data) {
        int granted = data.getFlags();
        if ((granted & Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION) == 0 ||
            (granted & Intent.FLAG_GRANT_READ_URI_PERMISSION) == 0) return;
        int flags = (granted & Intent.FLAG_GRANT_WRITE_URI_PERMISSION) == 0
            ? Intent.FLAG_GRANT_READ_URI_PERMISSION
            : Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
        try { getContentResolver().takePersistableUriPermission(uri, flags); }
        catch (SecurityException ignored) { /* Some Open With providers grant only session access. */ }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) {
            if (request == CREATE) afterCreate = null;
            if (request == LOCATION) locatingFile = null;
            return;
        }
        Uri uri = data.getData();
        persist(uri, data);
        if (request == OPEN) requestOpen(uri, -1, 0, null, true, true);
        else if (request == FOLDER) {
            workspace.choose(uri);
            showFiles();
            refreshAssetsAfterGrant();
        }
        else if (request == LOCATION) {
            workspace.choose(uri);
            showFiles();
            refreshAssetsAfterGrant();
            Uri source = locatingFile;
            locatingFile = null;
            if (source != null) workspace.showFolder(source,false);
        }
        else if (request == NEW_PARENT) { workspace.choose(uri); showFiles(); workspace.newAtRoot(uri); }
        else if (request == CREATE) {
            Runnable follow = afterCreate; afterCreate = null;
            write(uri, follow);
        }
    }

    private void leave(Runnable action) {
        withCommittedPreview(() -> {
            if (!file.dirty) { action.run(); return; }
            dialog().setTitle("Save changes to " + file.name + "?")
                .setPositiveButton("Save", (d, w) -> save(false, action))
                .setNegativeButton("Discard", (d, w) -> action.run())
                .setNeutralButton("Cancel", null).show();
        });
    }

    void createFile(Workspace scope, Uri parent, String name) {
        if (busy) return;
        leave(() -> {
            remember();
            runIO("Creating file…", () -> scope.create(parent, name), created -> {
                workspace.created(parent, created.uri());
                // Creating succeeded even if this provider subsequently refuses
                // a read. Refresh the folder before attempting to open it.
                runIO("Opening new file…", () -> EditorFile.open(this, created.uri()), opened -> {
                    setDrawerOpen(false);
                    install(opened, 0, 0, null);
                });
            });
        });
    }

    void promptRename(Uri target, String currentName) {
        if (busy || target == null) return;
        AlertDialog.Builder builder = dialog();
        Context ctx = builder.getContext();
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(8), dp(20), 0);
        EditText input = new EditText(ctx);
        input.setSingleLine();
        input.setText(currentName);
        input.setContentDescription("Rename file name");
        int dot = currentName.lastIndexOf('.');
        input.setSelection(0, dot > 0 ? dot : currentName.length());
        box.addView(input, -1, -2);
        LinearLayout quick = new LinearLayout(ctx);
        quick.setGravity(Gravity.CENTER_VERTICAL);
        TextView hint = new TextView(ctx);
        hint.setText("Extension:");
        hint.setTextColor(theme.muted());
        quick.addView(hint, -2, -2);
        for (String ext : new String[]{".md", ".txt"}) {
            Button b = new Button(ctx, null, android.R.attr.borderlessButtonStyle);
            b.setText(ext);
            b.setAllCaps(false);
            b.setTextColor(theme.accent());
            b.setMinWidth(dp(48)); b.setMinimumWidth(dp(48));
            b.setContentDescription("Set extension " + ext);
            b.setOnClickListener(v -> {
                String val = input.getText().toString();
                if (val.isEmpty()) return;
                String updated = Workspace.withExtension(val, ext);
                input.setText(updated);
                input.setSelection(updated.length());
            });
            quick.addView(b, -2, dp(42));
        }
        box.addView(quick, -1, -2);
        AlertDialog prompt = builder.setTitle("Rename file").setView(box)
            .setPositiveButton("Rename", null).setNegativeButton("Cancel", null).create();
        prompt.setOnShowListener(d -> prompt.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            String nextName = input.getText().toString();
            String issue = Workspace.invalidName(nextName);
            if (issue != null) { input.setError(issue); return; }
            prompt.dismiss();
            renameFile(target, currentName, nextName);
        }));
        prompt.show();
    }

    private void refreshAssetsAfterGrant() {
        if (!previewing) return;
        if (markdown() && preview != null) showPage(start, 0);
        else if (html() && htmlPreview != null) reloadHtml();
    }

    void renameFile(Uri target, String currentName, String newName) {
        if (busy || target == null || newName.equals(currentName)) return;
        boolean active = file.uri != null && Workspace.documentKey(file.uri).equals(Workspace.documentKey(target));
        Runnable perform = () -> {
            if (busy || isDestroyed()) return;
            boolean wasMarkdown = active && markdown(), wasHtml = active && html(),
                wasCsv = active && csv(), wasImage = active && image();
            runIO("Renaming file…", () -> {
                Workspace.Renamed renamed = Workspace.rename(this, target, newName);
                if (active) file.relocate(this, renamed.uri(), renamed.name());
                boolean nextPreview = active
                    ? (ImagePreviewPane.isImage(renamed.name()) || (previewing && isPreviewableName(renamed.name())))
                    : isPreviewableName(renamed.name());
                try { navigation.rename(target, renamed.uri(), renamed.name(), nextPreview); }
                catch (RuntimeException err) { android.util.Log.w("Slate", "Could not update history after rename", err); }
                return renamed;
            }, renamed -> {
                if (active) {
                    if (image()) {
                        previewing = true;
                        showPage(0, 0);
                    } else if (previewing && !previewable()) {
                        previewing = false;
                        showPage(start, 0);
                    } else if (previewing && (wasMarkdown != markdown() || wasHtml != html() || wasCsv != csv() || wasImage != image())) {
                        showPage(start, 0);
                    }
                }
                workspace.renamed(target, renamed.uri(), renamed.name());
                updateTabs();
                refresh();
                toast("Renamed to " + renamed.name());
            });
        };
        if (active) withCommittedPreview(perform);
        else perform.run();
    }

    private static boolean isMarkdownName(String name) {
        String n = name.toLowerCase(Locale.ROOT);
        return n.endsWith(".md") || n.endsWith(".markdown") || n.endsWith(".mdown");
    }

    private static boolean isPreviewableName(String name) {
        return isMarkdownName(name) || HtmlPreviewPane.isHtml(name)
            || CsvPreviewPane.isCsv(name) || ImagePreviewPane.isImage(name);
    }

    void deleteFile(Uri target, String name) {
        if (!busy) runIO("Checking file…", () -> Workspace.prepareDelete(this, target, name), this::confirmDelete);
    }

    private void confirmDelete(Workspace.Deletion confirmed) {
        Uri target = confirmed.uri();
        String name = confirmed.name();
        boolean active = file.uri != null && Workspace.documentKey(file.uri).equals(Workspace.documentKey(target));
        boolean unsaved = active && file.dirty;
        AlertDialog.Builder confirm = dialog().setTitle("Delete “" + name + "”?")
            .setMessage(unsaved ? "This file has unsaved edits. Deleting it discards the edits and removes the file from storage."
                : "The file will be removed from storage.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton(unsaved ? "Delete and discard edits" : "Delete", (d, w) -> {
                remember();
                runIO("Deleting file…", () -> {
                    Workspace.delete(this, confirmed);
                    try { DirectoryIndex.get(this).deleteDocument(target); }
                    catch (RuntimeException error) { android.util.Log.w("Slate","Could not update directory cache",error); }
                    try { navigation.remove(target); return (RuntimeException)null; }
                    catch (RuntimeException cleanupError) { return cleanupError; }
                }, cleanupError -> {
                    // Once the provider deletes the file, release its editable
                    // model even if the local history database could not update.
                    if (active) resetDocument();
                    workspace.deleted(target);
                    if (active) {
                        Navigation.Place nearby = cleanupError == null ? navigation.relative(0) : null;
                        if (nearby != null) followHistory(nearby, -1);
                        else showFiles();
                    } else updateTabs();
                    if (cleanupError == null) toast("Deleted " + name);
                    else error(new IllegalStateException("Deleted " + name + ". Could not update file history.", cleanupError));
                });
            });
        if (unsaved) confirm.setNeutralButton("Save a copy…", (d, w) -> save(true, null));
        confirm.show();
    }

    void openBrowserFile(Uri target, long offset, int select) {
        requestOpen(target, offset, select, null, true, false);
    }

    void requestOpen(Uri target, long offset, int select, Navigation.Place place) {
        requestOpen(target, offset, select, place, false, false);
    }

    private void requestOpen(Uri target, long offset, int select, Navigation.Place place,
                             boolean closeDrawer, boolean individualGrant) {
        requestOpen(target, offset, select, place, closeDrawer, individualGrant, null);
    }

    private void requestOpen(Uri target, long offset, int select, Navigation.Place place,
                             boolean closeDrawer, boolean individualGrant, String fragment) {
        if (busy) return;
        if (target.equals(file.uri)) {
            if (individualGrant) workspace.openedFile(target, file.name);
            if (closeDrawer) setDrawerOpen(false);
            if (fragment != null && !fragment.isEmpty() && markdown()) {
                if (previewing && preview != null) preview.scrollToHeading(fragment);
                else {
                    pendingFragment = fragment;
                    previewing = true;
                    showPage(0, 0);
                }
                return;
            }
            if (offset >= 0) {
                if (select > 0 && hasSource()) previewing = false;
                showPage(offset, select);
            }
            return;
        }
        leave(() -> {
            remember();
            runIO("Opening file…", () -> {
                try {
                    return new HistoryOutcome(new HistoryTarget(EditorFile.open(this, target), place), Collections.emptyList());
                } catch (Exception ex) {
                    if (!isMissingFileError(ex)) throw ex;
                    forgetMissingFile(target);
                    return new HistoryOutcome(null, Collections.singletonList(target));
                }
            }, outcome -> {
                for (Uri gone : outcome.removed()) workspace.removeMissingFile(gone);
                if (outcome.opened() == null) {
                    updateTabs();
                    toast("File could not be found.");
                    pruneMissingTabsOnce();
                    return;
                }
                EditorFile opened = outcome.opened().file();
                if (individualGrant) workspace.openedFile(target, opened.name);
                if (closeDrawer) setDrawerOpen(false);
                pendingFragment = fragment;
                install(opened, offset, select, place);
                pruneMissingTabsOnce();
            });
        });
    }

    private void install(EditorFile opened, long offset, int select, Navigation.Place place) {
        file.close();
        file = opened;
        undo.clear(); redo.clear(); undoBytes = 0;
        boolean defaultPreview = !markdown() || defaultMarkdownPreview();
        previewing = image() || (previewable() && select == 0 && (place != null ? place.preview() : (offset < 0 && defaultPreview)));
        long point = Math.max(0, offset);
        if (place != null && place.visit() != 0) navigation.activate(place.visit());
        else navigation.visit(file.uri, file.name, point, previewing);
        updateTabs();
        showPage(point, select);
    }

    private void save(boolean saveAs, Runnable after) {
        if (!hasSource()) return;
        withCommittedPreview(() -> {
            if (isDestroyed() || !hasSource()) return;
            if (saveAs || file.uri == null) {
                afterCreate = after;
                String mime = html() ? "text/html" : csv() ? "text/csv" : markdown() ? "text/markdown" : "text/plain";
                startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType(mime)
                    .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE, file.uri == null ? "Untitled.txt" : file.name), CREATE);
            } else write(file.uri, after);
        });
    }

    private void write(Uri destination, Runnable after) {
        remember();
        long position = caret();
        boolean newTarget = !destination.equals(file.uri);
        runIO("Saving file…", () -> { file.save(this, destination); return true; }, ignored -> {
            if (newTarget) workspace.openedFile(destination, file.name);
            if (newTarget && previewing) {
                previewing = previewable();
                showPage(position, 0);
            }
            navigation.visit(destination, file.name, position, previewing);
            updateTabs();
            refresh();
            toast("Saved " + file.name);
            if (after != null) after.run();
        });
    }

    private <T> void runIO(String operation, Callable<T> work, Consumer<T> done) {
        this.operation = operation;
        busy = true;
        refresh();
        back.setEnabled(false); forward.setEnabled(false);
        io.execute(() -> {
            try {
                T value = work.call();
                runOnUiThread(() -> {
                    if (isDestroyed()) {
                        if (value instanceof EditorFile abandoned) abandoned.close();
                        if (value instanceof HistoryTarget abandoned) abandoned.file().close();
                        if (value instanceof HistoryOutcome abandoned && abandoned.opened() != null)
                            abandoned.opened().file().close();
                        return;
                    }
                    busy = false;
                    done.accept(value);
                    if (!busy) { refresh(); updateTabs(); }
                });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    if (isDestroyed()) return;
                    busy = false;
                    updateTabs(); refresh(); error(e);
                });
            }
        });
    }

    private void remember() {
        if (!busy && file.uri != null) navigation.remember(caret(), previewing);
    }

    void toast(String message) { Toast.makeText(this, message, Toast.LENGTH_SHORT).show(); }
    void error(Exception error) {
        if (!isDestroyed()) dialog().setTitle("Slate").setMessage(error.getLocalizedMessage())
            .setPositiveButton("Close", null).show();
    }

    @Override public boolean onKeyShortcut(int code, KeyEvent event) {
        if (busy || !event.isCtrlPressed()) return super.onKeyShortcut(code, event);
        switch (code) {
            case KeyEvent.KEYCODE_P -> { showFiles(); workspace.focusSearch(false); }
            case KeyEvent.KEYCODE_F -> { if (!event.isShiftPressed()) return super.onKeyShortcut(code, event); showFiles(); workspace.focusSearch(true); }
            case KeyEvent.KEYCODE_O -> { if (event.isShiftPressed()) pickFolder(); else pickFile(); }
            case KeyEvent.KEYCODE_S -> { if (hasSource()) save(event.isShiftPressed(), null); }
            case KeyEvent.KEYCODE_R -> { if (!previewing || !html()) return super.onKeyShortcut(code, event); reloadHtml(); }
            case KeyEvent.KEYCODE_M -> { if (!event.isShiftPressed() || !toggleablePreview()) return super.onKeyShortcut(code, event); togglePreview(); }
            case KeyEvent.KEYCODE_F4 -> closeCurrentTab();
            case KeyEvent.KEYCODE_COMMA -> theme.edit(this, this::paint);
            case KeyEvent.KEYCODE_C -> {
                if (previewing && csv() && csvPreview != null) csvPreview.copySelectedCell();
                else return super.onKeyShortcut(code, event);
            }
            case KeyEvent.KEYCODE_Z -> { if (hasSource()) changeHistory(!event.isShiftPressed()); }
            case KeyEvent.KEYCODE_N -> leave(this::newFile);
            case KeyEvent.KEYCODE_A -> { if (previewing) return super.onKeyShortcut(code, event); editor.onTextContextMenuItem(android.R.id.selectAll); }
            default -> { return super.onKeyShortcut(code, event); }
        }
        return true;
    }

    @Override public void onBackPressed() {
        if (drawerOpen && !wide) { setDrawerOpen(false); return; }
        if (busy) return;
        if (navigation.relative(currentTab == 0 ? 0 : -1) != null) travel(-1);
        else leave(this::finish);
    }
    @Override protected void onPause() { super.onPause(); remember(); }
    @Override protected void onRestart() {
        super.onRestart();
        workspace.readGrants(true);
        pruneMissingTabs();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putParcelable("locatingFile",locatingFile);
        state.putBoolean("untitled", file.uri == null);
        state.putBoolean("filesDrawer", drawerOpen);
    }
    @Override protected void onDestroy() {
        workspace.close();
        removePreview();
        removeHtmlPreview();
        removeCsvPreview();
        removeImagePreview();
        tabPruner.shutdownNow();
        EditorFile release = file;
        io.execute(() -> {
            try { tabPruner.awaitTermination(500, TimeUnit.MILLISECONDS); }
            catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
            release.close();
            navigation.close();
        });
        io.shutdown();
        super.onDestroy();
    }
}
