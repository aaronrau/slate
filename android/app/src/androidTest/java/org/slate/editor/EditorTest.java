package org.slate.editor;

import android.content.*;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.test.ActivityInstrumentationTestCase2;
import android.view.*;
import android.widget.*;
import android.webkit.WebView;
import java.io.*;
import java.util.Arrays;
import java.util.concurrent.Callable;
import java.util.concurrent.atomic.AtomicReference;
import static java.nio.charset.StandardCharsets.UTF_8;

@SuppressWarnings("deprecation")
public final class EditorTest extends ActivityInstrumentationTestCase2<MainActivity> {
    public EditorTest() { super(MainActivity.class); }

    private <T> T onUi(Callable<T> work) throws Throwable {
        AtomicReference<T> value = new AtomicReference<>();
        runTestOnUiThread(() -> {
            try { value.set(work.call()); } catch (Exception ex) { throw new AssertionError(ex); }
        });
        return value.get();
    }

    private <T extends View> T find(View view, Class<T> type, String label) {
        if (!view.isShown()) return null;
        if (type.isInstance(view) && (label == null || label.contentEquals(
            view.getContentDescription() == null ? "" : view.getContentDescription()))) return type.cast(view);
        if (view instanceof ViewGroup group) for (int i = 0; i < group.getChildCount(); i++) {
            T candidate = find(group.getChildAt(i), type, label);
            if (candidate != null) return candidate;
        }
        return null;
    }

    private <T extends View> T view(Class<T> type, String label) {
        return find(getActivity().getWindow().getDecorView(), type, label);
    }
    private void await(String state, Callable<Boolean> assertion) throws Throwable {
        android.util.Log.i("SlateEditorTest", "Waiting for " + state);
        long deadline = android.os.SystemClock.elapsedRealtime() + 60000;
        while (android.os.SystemClock.elapsedRealtime() < deadline) {
            if (onUi(assertion)) return;
            Thread.sleep(50);
        }
        StringBuilder details = new StringBuilder();
        onUi(() -> {
            View window = getActivity().getWindow().getDecorView();
            details.append(" windowFocus=").append(window.hasWindowFocus())
                .append(" windowVisibility=").append(window.getWindowVisibility());
            describe(window, details);
            return null;
        });
        android.view.accessibility.AccessibilityNodeInfo active =
            getInstrumentation().getUiAutomation().getRootInActiveWindow();
        if (active != null) {
            for (android.view.accessibility.AccessibilityNodeInfo node : active.findAccessibilityNodeInfosByViewId("android:id/message"))
                details.append(" dialog=").append(node.getText());
        }
        fail("Timed out waiting for " + state + "." + details);
    }

    private void describe(View view, StringBuilder details) {
        if (view instanceof EditText editor) details.append(" editorChars=").append(editor.length());
        else if (view instanceof TextView label && label.isShown()) {
            details.append(" [").append(label.getText()).append("]");
        } else if (view instanceof WebView web) {
            details.append(" WebView=").append(web.getUrl());
        }
        if (view instanceof ViewGroup group)
            for (int i = 0; i < group.getChildCount(); i++) describe(group.getChildAt(i), details);
    }

    private Uri create(String ext, byte[] data) throws IOException {
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        ContentValues metadata = new ContentValues();
        metadata.put(MediaStore.MediaColumns.DISPLAY_NAME, "Slate test " + System.nanoTime() + ext);
        String mime = switch (ext) {
            case ".md" -> "text/markdown";
            case ".html" -> "text/html";
            case ".csv" -> "text/csv";
            case ".png" -> "image/png";
            case ".jpg", ".jpeg" -> "image/jpeg";
            default -> "text/plain";
        };
        metadata.put(MediaStore.MediaColumns.MIME_TYPE, mime);
        metadata.put(MediaStore.MediaColumns.RELATIVE_PATH, "Download/");
        metadata.put(MediaStore.MediaColumns.IS_PENDING, 1);
        Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, metadata);
        assertNotNull(uri);
        try (OutputStream stream = resolver.openOutputStream(uri, "wt")) { stream.write(data); }
        metadata.clear();
        metadata.put(MediaStore.MediaColumns.IS_PENDING, 0);
        assertEquals(1, resolver.update(uri, metadata, null, null));
        return uri;
    }

    public void testConcurrentProviderWriteIsPreserved() throws Exception {
        if (Build.VERSION.SDK_INT < 29) return;
        Context context = getInstrumentation().getTargetContext();
        ContentResolver resolver = context.getContentResolver();
        Uri uri = create(".txt", "original".getBytes(UTF_8));
        try (EditorFile editor = EditorFile.open(context, uri)) {
            editor.document.replace(0, 8, "edited".getBytes(UTF_8));
            try (OutputStream output = resolver.openOutputStream(uri, "wt")) {
                output.write("another writer".getBytes(UTF_8));
            }
            try {
                editor.save(context, uri);
                fail("Saving after an external write must report a conflict");
            } catch (IOException expected) {
                assertTrue(expected.getMessage().contains("changed in storage"));
            }
            try (java.io.DataInputStream input = new java.io.DataInputStream(resolver.openInputStream(uri))) {
                byte[] bytes = new byte[14];
                input.readFully(bytes);
                assertEquals("another writer", new String(bytes, UTF_8));
                assertEquals(-1, input.read());
            }
        } finally { resolver.delete(uri, null, null); }
    }

    public void testUnboundedHistoryBranchAndPersistedPosition() {
        Context context = getInstrumentation().getTargetContext();
        String dbName = "test-navigation-" + System.nanoTime();
        Uri a = Uri.parse("content://test/a"), b = Uri.parse("content://test/b"), c = Uri.parse("content://test/c");
        try {
            try (Navigation history = new Navigation(context, dbName)) {
                android.database.sqlite.SQLiteDatabase db = history.getWritableDatabase();
                db.beginTransaction();
                try {
                    for (int i = 0; i < 4096; i++) {
                        Uri target = (i % 2 == 0) ? a : b;
                        history.visit(target, target.getLastPathSegment(), ((long)i << 32), i % 2 == 1);
                    }
                    db.setTransactionSuccessful();
                } finally { db.endTransaction(); }
                assertEquals(2, history.tabCount());
                assertEquals(4096L, history.relative(0).visit());
                history.activate(history.relative(-1).visit());
                history.activate(history.relative(-1).visit());
                history.visit(c, "C", 756L, true);
                assertEquals(3, history.tabCount());
                assertNull(history.relative(1));
                assertEquals(4095L, history.relative(0).visit());
                history.unavailable(history.relative(-1).tab());
                assertEquals(a, history.relative(-1).uri());
            }
            try (Navigation restored = new Navigation(context, dbName)) {
                assertEquals(c, restored.relative(0).uri());
                assertTrue(restored.relative(0).preview());
                assertEquals(756L, restored.relative(0).offset());
                assertEquals(b, restored.relative(-1).uri());
                assertEquals((4093L << 32), restored.relative(-1).offset());
                restored.remove(c);
                assertEquals(b, restored.relative(0).uri());
                assertNull(restored.relative(1));
                restored.remove(a);
                assertEquals(1, restored.tabCount());
                assertEquals(b, restored.tabAt(0).uri());
                assertEquals(0, restored.indexOf(restored.relative(0).tab()));
            }
            try (Navigation again = new Navigation(context, dbName)) {
                assertEquals(b, again.relative(0).uri());
                assertEquals((4093L << 32), again.relative(0).offset());
            }
        } finally { context.deleteDatabase(dbName); }
    }

    public void testMigratingNavigationAndRemovingAlternateGrants() {
        Context context = getInstrumentation().getTargetContext();
        String name = "navigation-v1-" + System.nanoTime();
        Uri loose = Uri.parse("content://provider/document/a%2Fb"),
            tree = Uri.parse("content://provider/tree/a/document/a%2Fb"),
            kept = Uri.parse("content://provider/document/c");
        try {
            try (android.database.sqlite.SQLiteDatabase old = context.openOrCreateDatabase(name, Context.MODE_PRIVATE, null)) {
                old.execSQL("CREATE TABLE tabs(id INTEGER PRIMARY KEY, uri TEXT NOT NULL UNIQUE, name TEXT NOT NULL, offset INTEGER NOT NULL, preview INTEGER NOT NULL)");
                old.execSQL("CREATE TABLE visits(id INTEGER PRIMARY KEY, tab INTEGER NOT NULL, offset INTEGER NOT NULL, preview INTEGER NOT NULL)");
                old.execSQL("CREATE TABLE position(visit INTEGER NOT NULL)");
                old.execSQL("INSERT INTO position VALUES(3)");
                int tab = 0;
                for (Uri uri : new Uri[]{loose, kept, tree}) {
                    tab++;
                    old.execSQL("INSERT INTO tabs VALUES(?,?,?,?,0)", new Object[]{tab, uri.toString(), "File " + tab, tab * 20});
                    old.execSQL("INSERT INTO visits VALUES(?,?,?,0)", new Object[]{tab, tab, tab * 20});
                }
                old.setVersion(1);
            }
            try (Navigation migrated = new Navigation(context, name)) {
                assertEquals(tree, migrated.relative(0).uri());
                assertEquals(3, migrated.tabCount());
                migrated.remove(tree);
                assertEquals(1, migrated.tabCount());
                assertEquals(kept, migrated.tabAt(0).uri());
                assertEquals(40L, migrated.relative(0).offset());
                assertNull(migrated.relative(1));
                assertNull(migrated.relative(-1));
            }
        } finally { context.deleteDatabase(name); }
    }

    public void testNativeSparseDescriptorAndUtf8Edits() throws Exception {
        Context context = getInstrumentation().getTargetContext();
        File input = File.createTempFile("slate-test", ".txt", context.getCacheDir());
        File output = File.createTempFile("slate-out", ".txt", context.getCacheDir());
        long far = 5L << 30;
        try (NativeDocument doc = new NativeDocument()) {
            try (RandomAccessFile data = new RandomAccessFile(input, "rw")) {
                data.seek(far);
                data.write("🌱\r\nfin".getBytes(UTF_8));
            }
            try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(input, ParcelFileDescriptor.MODE_READ_ONLY)) {
                doc.open(fd.getFd());
            }
            assertEquals(far + 9, doc.size());
            assertEquals(far + 4, doc.boundary(far + 1));
            assertEquals(far + 6, doc.boundary(far + 5));
            doc.replace(far + 6, 3, "end".getBytes(UTF_8));
            assertEquals("🌱\r\nend", new String(doc.read(far, 10), UTF_8));
            doc.replace(0, far, new byte[0]);
            doc.save(output);
            assertEquals(9L, output.length());
            try (NativeDocument reopened = new NativeDocument()) {
                reopened.open(output);
                assertEquals("🌱\r\nend", new String(reopened.read(0, 9), UTF_8));
            }
        } finally { input.delete(); output.delete(); }
    }

    public void testEditSaveBrowseHistoryAndOfflineMarkdown() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        byte[] text = new byte[44000];
        Arrays.fill(text, (byte)'a');
        Uri a = create(".txt", text), b = create(".md",
            ("# Diagram\n\n| A | B |\n|---|---|\n| 1 | 2 |\n\n"
                + "```mermaid\nflowchart LR\nA-->B\n```\n").getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_EDIT, a));
            MainActivity activity = getActivity();
            await("opening first source page", () -> view(Button.class, "More options").isEnabled() && view(EditText.class, null) != null && view(EditText.class, null).length() == 32768);
            onUi(() -> { activity.requestOpen(a, 43500, 0, null); return null; });
            await("loading final source page", () -> view(EditText.class, null) != null && view(EditText.class, null).length() == 44000 - 32768);
            onUi(() -> {
                EditText edit = view(EditText.class, null);
                edit.getText().insert(43500 - 32768, "🚲");
                view(Button.class, "Save file").performClick();
                return null;
            });
            await("provider save completion", () -> view(Button.class, "More options").isEnabled() && !view(Button.class, "Save file").isEnabled());
            try (InputStream stream = resolver.openInputStream(a)) {
                ByteArrayOutputStream bytes = new ByteArrayOutputStream();
                byte[] block = new byte[8192]; int n;
                while ((n = stream.read(block)) >= 0) bytes.write(block, 0, n);
                assertEquals(44004, bytes.size());
                assertEquals("🚲", new String(bytes.toByteArray(), 43500, 4, UTF_8));
            }
            onUi(() -> { activity.requestOpen(b, -1, 0, null); return null; });
            await("showing Markdown preview", () -> view(WebView.class, null) != null);
            AtomicReference<String> dom = new AtomicReference<>("");
            await("rendering table cells and Mermaid SVG", () -> {
                WebView web = view(WebView.class, null);
                web.evaluateJavascript("[document.readyState, typeof window.slatePreview, !!document.querySelector('table td'), " +
                    "!!document.querySelector('.diagram svg'), document.querySelector('.diagram details')?.textContent?.slice(0,100)]",
                    value -> {
                        if (!value.equals(dom.getAndSet(value)))
                            android.util.Log.i("SlateEditorTest", "Preview renderer " + value);
                    });
                return dom.get().startsWith("[\"complete\",\"object\",true,true");
            });
            onUi(() -> view(Button.class, "Previous file").performClick());
            await("returning to the edited source page", () -> view(EditText.class, null) != null && view(EditText.class, null).getText().toString().contains("🚲"));
            onUi(() -> view(Button.class, "Next file").performClick());
            await("restoring the preview via Forward", () -> view(WebView.class, null) != null);
        } finally {
            resolver.delete(a, null, null);
            resolver.delete(b, null, null);
        }
    }

    public void testOfflineHtmlPreviewAndUnsavedEdits() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        String text = "<!doctype html><meta charset=utf-8><title>Saved page</title>" +
            "<script>document.title='Script ran'</script><h1>Local HTML</h1>";
        Uri uri = create(".html", text.getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, uri));
            getActivity();
            await("rendering saved HTML with scripts disabled", () -> {
                HtmlPreviewPane web = view(HtmlPreviewPane.class, null);
                return web != null && !web.getSettings().getJavaScriptEnabled() && "Saved page".equals(web.getTitle());
            });
            HtmlPreviewPane original = onUi(() -> view(HtmlPreviewPane.class, null));
            onUi(() -> view(Button.class, "Switch preview").performClick());
            await("switching to editable HTML source", () -> view(EditText.class, null) != null &&
                view(EditText.class, null).getText().toString().equals(text));
            onUi(() -> view(Button.class, "Switch preview").performClick());
            await("reusing the unchanged HTML preview", () -> view(HtmlPreviewPane.class, null) == original &&
                "Saved page".equals(original.getTitle()));
            onUi(() -> view(Button.class, "Switch preview").performClick());
            onUi(() -> {
                EditText editor = view(EditText.class, null);
                int offset = text.indexOf("Saved page");
                editor.getText().replace(offset, offset + "Saved page".length(), "Unsaved page");
                view(Button.class, "Switch preview").performClick();
                return null;
            });
            await("rendering unsaved HTML edits", () -> view(HtmlPreviewPane.class, null) == original &&
                "Unsaved page".equals(original.getTitle()));
            try (InputStream input = resolver.openInputStream(uri); ByteArrayOutputStream bytes = new ByteArrayOutputStream()) {
                byte[] block = new byte[8192]; int n;
                while ((n = input.read(block)) >= 0) bytes.write(block, 0, n);
                assertEquals(text, new String(bytes.toByteArray(), UTF_8));
            }
        } finally { resolver.delete(uri, null, null); }
    }

    public void testMermaidNativeZoomAndTouchPan() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        Uri uri = create(".md", ("# Diagram\n\n```mermaid\nsequenceDiagram\n" +
            "Alice->>Bob: A message with an intentionally wide caption for mobile preview\n" +
            "Bob-->>Alice: Received\n```\n").getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, uri));
            getActivity();
            await("opening Markdown", () -> view(PreviewPane.class, null) != null);
            PreviewPane web = onUi(() -> view(PreviewPane.class, null));
            AtomicReference<String> state = new AtomicReference<>("");
            await("sequence diagram opens at 100%", () -> {
                web.evaluateJavascript("document.querySelector('.diagram-view.direct-pan')?.dataset.scale", state::set);
                return "\"1\"".equals(state.get());
            });
            onUi(() -> { web.evaluateJavascript("document.querySelector('[data-zoom=in]').click()", null); return null; });
            await("zooming the vector diagram", () -> {
                web.evaluateJavascript("document.querySelector('.diagram-view').dataset.scale", state::set);
                return "\"1.25\"".equals(state.get());
            });
            onUi(() -> {
                web.evaluateJavascript("document.querySelector('.diagram-view').scrollIntoView(); null", null);
                return null;
            });
            Thread.sleep(200);
            state.set("");
            await("locating the diagram on screen", () -> {
                web.evaluateJavascript("(()=>{const r=document.querySelector('.diagram-view').getBoundingClientRect();" +
                    "return [r.left+r.width/2,r.top+r.height/3,innerWidth,document.querySelector('.diagram-view > svg').style.transform]})()", state::set);
                return state.get().startsWith("[");
            });
            org.json.JSONArray point = new org.json.JSONArray(state.get());
            int[] location = new int[2];
            float density = onUi(() -> { web.getLocationOnScreen(location); return web.getWidth() / (float) point.getDouble(2); });
            float x = location[0] + (float)point.getDouble(0) * density;
            float y = location[1] + (float)point.getDouble(1) * density;
            long start = android.os.SystemClock.uptimeMillis();
            sendTouch(start, MotionEvent.ACTION_DOWN, x, y);
            for (int step = 1; step <= 4; step++) {
                Thread.sleep(35);
                sendTouch(start, MotionEvent.ACTION_MOVE, x + 6 * density * step, y + 9 * density * step);
            }
            sendTouch(start, MotionEvent.ACTION_UP, x + 24 * density, y + 36 * density);
            String original = point.getString(3);
            state.set("");
            await("moving the diagram with a downward touch drag", () -> {
                web.evaluateJavascript("document.querySelector('.diagram-view > svg').style.transform", state::set);
                return state.get().contains("translate(") && !org.json.JSONObject.quote(original).equals(state.get());
            });
            onUi(() -> { web.evaluateJavascript("document.querySelector('[data-zoom=reset]').click()", null); return null; });
            await("resetting diagram position and zoom", () -> {
                web.evaluateJavascript("[document.querySelector('.diagram-view').dataset.scale," +
                    "document.querySelector('.diagram-view > svg').style.transform]", state::set);
                return "[\"1\",\"translate(0px, 0px)\"]".equals(state.get());
            });
            start = android.os.SystemClock.uptimeMillis();
            sendTouch(start, MotionEvent.ACTION_DOWN, x - 18 * density, y);
            sendPinch(start, MotionEvent.ACTION_POINTER_DOWN | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), x, y, 18 * density);
            for (int step = 1; step <= 4; step++) {
                Thread.sleep(35);
                sendPinch(start, MotionEvent.ACTION_MOVE, x, y, (18 + step * 4) * density);
            }
            sendPinch(start, MotionEvent.ACTION_POINTER_UP | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), x, y, 34 * density);
            sendTouch(start, MotionEvent.ACTION_UP, x - 34 * density, y);
            state.set("");
            await("zooming the diagram with a two-finger pinch", () -> {
                web.evaluateJavascript("Number(document.querySelector('.diagram-view').dataset.scale)", state::set);
                try { return Double.parseDouble(state.get()) > 1.25; }
                catch (NumberFormatException ignored) { return false; }
            });
        } finally { resolver.delete(uri, null, null); }
    }

    public void testMarkdownChecklistToggleAndInlinePreviewEdit() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        String initial = "# Slate Ideas\n\n- [ ] First task\n- [x] Second task\n\nOriginal paragraph.\n";
        Uri uri = create(".md", initial.getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, uri));
            getActivity();
            await("opening Markdown preview", () -> view(PreviewPane.class, null) != null);
            PreviewPane web = onUi(() -> view(PreviewPane.class, null));
            AtomicReference<String> probe = new AtomicReference<>("");
            await("rendering enabled task checkboxes", () -> {
                web.evaluateJavascript(
                    "(()=>{const b=document.querySelectorAll('.task-box');" +
                    "return b.length===2&&!b[0].disabled&&!b[0].checked&&b[1].checked})()", probe::set);
                return "true".equals(probe.get());
            });
            // Toggle first checkbox checked and second checkbox unchecked directly in Preview.
            onUi(() -> {
                web.evaluateJavascript(
                    "(()=>{const b=document.querySelectorAll('.task-box');b[0].click();b[1].click();})()", null);
                return null;
            });
            await("checkbox toggles mark file dirty", () -> view(Button.class, "Save file").isEnabled());
            // Click paragraph to activate inline block editor, edit text and add a new checklist item.
            onUi(() -> {
                web.evaluateJavascript(
                    "(()=>{const p=document.querySelector('p[data-src]');p.click();" +
                    "const ta=document.querySelector('.inline-editor');if(!ta)return 'missing';" +
                    "ta.value='Edited **preview** line.\\n\\n- [ ] Added item';" +
                    "ta.dispatchEvent(new Event('input',{bubbles:true}));" +
                    "window.slatePreview.commit();return 'ok'})()", probe::set);
                return null;
            });
            await("inline preview edit renders bold and new checkbox", () -> {
                web.evaluateJavascript(
                    "(()=>{const b=document.querySelectorAll('.task-box');" +
                    "const s=document.querySelector('strong');" +
                    "return b.length===3&&!b[2].checked&&s?.textContent==='preview'})()", probe::set);
                return "true".equals(probe.get());
            });
            // Toggle the newly added checklist item and save to disk!
            onUi(() -> {
                web.evaluateJavascript("document.querySelectorAll('.task-box')[2].click()", null);
                return null;
            });
            Thread.sleep(200);
            onUi(() -> { view(Button.class, "Save file").performClick(); return null; });
            await("saving preview edits to storage", () ->
                view(Button.class, "More options").isEnabled() && !view(Button.class, "Save file").isEnabled());
            String expected = "# Slate Ideas\n\n- [x] First task\n- [ ] Second task\n\nEdited **preview** line.\n\n- [x] Added item\n";
            try (InputStream input = resolver.openInputStream(uri); ByteArrayOutputStream bytes = new ByteArrayOutputStream()) {
                byte[] block = new byte[4096]; int n;
                while ((n = input.read(block)) >= 0) bytes.write(block, 0, n);
                assertEquals(expected, new String(bytes.toByteArray(), UTF_8));
            }
            // Switching to Source must show the exact same updated Markdown.
            onUi(() -> { view(Button.class, "Switch preview").performClick(); return null; });
            await("Source reflects preview edits", () ->
                view(EditText.class, null) != null && expected.equals(view(EditText.class, null).getText().toString()));
        } finally { resolver.delete(uri, null, null); }
    }

    public void testMarkdownTableCheckboxesFullTableEditAndPreviewToggle() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        String initial = "# Plan\n\n- [ ] Outside item\n\n| Task | Status |\n| --- | --- |\n| [ ] Ship Android | [x] Ready |\n| `[ ]` literal | [ ] Verify |\n";
        Uri uri = create(".md", initial.getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, uri));
            getActivity();
            await("opening Markdown preview with list and table checkboxes", () -> view(PreviewPane.class, null) != null);
            PreviewPane web = onUi(() -> view(PreviewPane.class, null));
            AtomicReference<String> probe = new AtomicReference<>("");
            await("rendering 4 interactive checkboxes (1 list + 3 table, ignoring code span)", () -> {
                web.evaluateJavascript(
                    "(()=>{const b=document.querySelectorAll('.task-box');" +
                    "return [b.length,b[0]?.checked,b[1]?.checked,b[2]?.checked,b[3]?.checked].join(',')})()", probe::set);
                return "\"4,false,false,true,false\"".equals(probe.get());
            });
            // Toggle list checkbox + first and third table checkboxes.
            onUi(() -> {
                web.evaluateJavascript(
                    "(()=>{const b=document.querySelectorAll('.task-box');b[0].click();b[1].click();b[3].click();})()", null);
                return null;
            });
            await("toggles mark document dirty", () -> view(Button.class, "Save file").isEnabled());
            // Tap a table cell, add a row and column via the table toolbar, edit the new cell, and finish.
            onUi(() -> {
                web.evaluateJavascript(
                    "(()=>{const td=document.querySelector('tbody tr td');td.click();" +
                    "document.querySelector('[data-table-action=\"add-row\"]').click();" +
                    "const ta=document.querySelector('.cell-editor');ta.value='[ ] Added row';" +
                    "ta.dispatchEvent(new Event('input',{bubbles:true}));" +
                    "document.querySelector('[data-table-action=\"add-col\"]').click();" +
                    "document.querySelector('[data-table-action=\"done\"]').click();})()", null);
                return null;
            });
            await("table shows added row, column, and checkbox", () -> {
                web.evaluateJavascript(
                    "(()=>{return [document.querySelectorAll('thead th').length," +
                    "document.querySelectorAll('tbody tr').length," +
                    "document.querySelectorAll('.task-box').length].join(',')})()", probe::set);
                return "\"3,3,5\"".equals(probe.get());
            });
            // Disable MD Preview via the dedicated Switch and verify raw Markdown text is editable.
            onUi(() -> view(Button.class, "Switch preview").performClick());
            await("disabling MD Preview shows updated raw Markdown text", () -> {
                EditText ed = view(EditText.class, null);
                if (ed == null) return false;
                String s = ed.getText().toString();
                return s.contains("- [x] Outside item")
                    && s.contains("| [x] Ship Android | [x] Ready |")
                    && s.contains("| [ ] Added row |")
                    && s.contains("| `[ ]` literal | [x] Verify |");
            });
        } finally { resolver.delete(uri, null, null); }
    }

    public void testMediaStoreRenameAndSaveDirect() throws Exception {
        if (Build.VERSION.SDK_INT < 29) return;
        Context context = getInstrumentation().getTargetContext();
        ContentResolver resolver = context.getContentResolver();
        Uri uri = create(".txt", "- [ ] Draft\n".getBytes(UTF_8));
        try (EditorFile editor = EditorFile.open(context, uri)) {
            editor.document.replace(editor.document.size(), 0, "- [x] Unsaved item\n".getBytes(UTF_8));
            editor.dirty = true;
            String mdName = Workspace.withExtension(editor.name, ".md");
            Workspace.Renamed r1 = Workspace.rename(context, uri, mdName);
            editor.relocate(context, r1.uri(), r1.name());
            String txtName = Workspace.withExtension(r1.name(), ".txt");
            Workspace.Renamed r2 = Workspace.rename(context, r1.uri(), txtName);
            editor.relocate(context, r2.uri(), r2.name());
            editor.save(context, r2.uri());
            try (InputStream input = resolver.openInputStream(r2.uri()); ByteArrayOutputStream bytes = new ByteArrayOutputStream()) {
                byte[] block = new byte[4096]; int n;
                while ((n = input.read(block)) >= 0) bytes.write(block, 0, n);
                assertEquals("- [ ] Draft\n- [x] Unsaved item\n", new String(bytes.toByteArray(), UTF_8));
            }
        } finally { resolver.delete(uri, null, null); }
    }

    public void testRenameExtensionBetweenTxtAndMdPreservesEdits() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        Uri uri = create(".txt", "- [ ] Draft\n".getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_EDIT, uri));
            MainActivity activity = getActivity();
            await("opening txt file in Source", () ->
                view(EditText.class, null) != null && "- [ ] Draft\n".equals(view(EditText.class, null).getText().toString()));
            assertNull(onUi(() -> view(Button.class, "Switch preview")));
            // Make an unsaved edit before renaming .txt -> .md.
            onUi(() -> {
                EditText ed = view(EditText.class, null);
                ed.getText().append("- [x] Unsaved item\n");
                return null;
            });
            String currentName = onUi(() -> {
                try (android.database.Cursor c = resolver.query(uri,
                        new String[]{MediaStore.MediaColumns.DISPLAY_NAME}, null, null, null)) {
                    return c != null && c.moveToFirst() ? c.getString(0) : "test.txt";
                }
            });
            String mdName = Workspace.withExtension(currentName, ".md");
            onUi(() -> { activity.renameFile(uri, currentName, mdName); return null; });
            await("Preview button appears after renaming .txt to .md", () ->
                view(Button.class, "Switch preview") != null && view(Button.class, "Save file").isEnabled());
            // Switch into Preview and confirm unsaved Markdown checklist renders.
            onUi(() -> { view(Button.class, "Switch preview").performClick(); return null; });
            await("Markdown preview opens for renamed file", () -> view(PreviewPane.class, null) != null);
            PreviewPane web = onUi(() -> view(PreviewPane.class, null));
            AtomicReference<String> count = new AtomicReference<>("");
            await("unsaved checklist items render in preview", () -> {
                web.evaluateJavascript("document.querySelectorAll('.task-box').length", count::set);
                return "2".equals(count.get());
            });
            // Rename back .md -> .txt while in Preview: must return to Source keeping unsaved edits!
            String txtName = Workspace.withExtension(mdName, ".txt");
            onUi(() -> { activity.renameFile(uri, mdName, txtName); return null; });
            await("renaming .md to .txt returns to Source with edits intact", () ->
                view(PreviewPane.class, null) == null && view(Button.class, "Switch preview") == null &&
                view(EditText.class, null) != null &&
                "- [ ] Draft\n- [x] Unsaved item\n".equals(view(EditText.class, null).getText().toString()));
            // Save and verify persisted bytes.
            onUi(() -> { view(Button.class, "Save file").performClick(); return null; });
            await("saving renamed file", () ->
                view(Button.class, "More options").isEnabled() && !view(Button.class, "Save file").isEnabled());
            try (InputStream input = resolver.openInputStream(uri); ByteArrayOutputStream bytes = new ByteArrayOutputStream()) {
                byte[] block = new byte[4096]; int n;
                while ((n = input.read(block)) >= 0) bytes.write(block, 0, n);
                assertEquals("- [ ] Draft\n- [x] Unsaved item\n", new String(bytes.toByteArray(), UTF_8));
            }
        } finally { resolver.delete(uri, null, null); }
    }

    public void testMissingTabsAreClosedOutWithoutErrorDialog() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        Uri valid = create(".txt", "still here".getBytes(UTF_8));
        Uri gone = create(".txt", "will vanish".getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, valid));
            MainActivity activity = getActivity();
            await("opening valid file", () -> view(EditText.class, null) != null
                && "still here".equals(view(EditText.class, null).getText().toString()));
            onUi(() -> { activity.requestOpen(gone, -1, 0, null); return null; });
            await("opening second file", () -> view(EditText.class, null) != null
                && "will vanish".equals(view(EditText.class, null).getText().toString()));
            // Delete the second file behind Slate's back and switch back to valid, then tap the missing tab.
            onUi(() -> view(Button.class, "Previous file").performClick());
            await("returned to valid file", () -> view(EditText.class, null) != null
                && "still here".equals(view(EditText.class, null).getText().toString()));
            resolver.delete(gone, null, null);
            onUi(() -> view(Button.class, "Next file").performClick());
            // Forward to the missing file must close out the dead tab without popping an error dialog.
            await("missing file tab removed cleanly", () -> {
                Gallery tabStrip = view(Gallery.class, null);
                return view(Button.class, "More options").isEnabled()
                    && tabStrip != null && tabStrip.getCount() == 1
                    && "still here".equals(view(EditText.class, null).getText().toString());
            });
            assertNull(getInstrumentation().getUiAutomation().getRootInActiveWindow() == null ? null
                : getInstrumentation().getUiAutomation().getRootInActiveWindow()
                    .findAccessibilityNodeInfosByViewId("android:id/message").stream().findFirst().orElse(null));
        } finally {
            resolver.delete(valid, null, null);
            try { resolver.delete(gone, null, null); } catch (RuntimeException ignored) {}
        }
    }

    public void testCloseTabSelectsAdjacentAndPreservesHistory() {
        Context context = getInstrumentation().getTargetContext();
        String dbName = "test-close-tab-" + System.nanoTime();
        Uri a = Uri.parse("content://test/a"), b = Uri.parse("content://test/b"), c = Uri.parse("content://test/c");
        try (Navigation nav = new Navigation(context, dbName)) {
            nav.visit(a, "a.txt", 0, false);
            long tabA = nav.relative(0).tab();
            nav.visit(b, "b.md", 10, true);
            long tabB = nav.relative(0).tab();
            nav.visit(c, "c.csv", 20, true);
            long tabC = nav.relative(0).tab();
            assertEquals(3, nav.tabCount());
            assertEquals(b, nav.adjacentTab(tabC).uri());
            nav.closeTab(tabB);
            assertEquals(2, nav.tabCount());
            assertEquals(a, nav.tabAt(0).uri());
            assertEquals(c, nav.tabAt(1).uri());
            assertEquals(c, nav.adjacentTab(tabA).uri());
            nav.closeTab(tabA);
            assertEquals(1, nav.tabCount());
            assertNull(nav.adjacentTab(tabC));
            nav.closeTab(tabC);
            assertEquals(0, nav.tabCount());
            // Re-visiting restores a tab into tab_order.
            nav.visit(a, "a.txt", 5, false);
            assertEquals(1, nav.tabCount());
            assertEquals(a, nav.tabAt(0).uri());
        } finally { context.deleteDatabase(dbName); }
    }

    public void testStandaloneImagePreviewPngAlphaJpegExifAndZoom() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        // Build a 120x80 transparent PNG in memory.
        android.graphics.Bitmap bmp = android.graphics.Bitmap.createBitmap(120, 80, android.graphics.Bitmap.Config.ARGB_8888);
        bmp.eraseColor(0x80336699);
        ByteArrayOutputStream pngOut = new ByteArrayOutputStream();
        assertTrue(bmp.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, pngOut));
        bmp.recycle();

        // Build a 160x90 JPEG with EXIF Orientation 6 (90 deg CW -> displayed as 90x160).
        android.graphics.Bitmap jbmp = android.graphics.Bitmap.createBitmap(160, 90, android.graphics.Bitmap.Config.ARGB_8888);
        jbmp.eraseColor(0xff228844);
        File tmpJpg = File.createTempFile("slate-exif-", ".jpg", getInstrumentation().getTargetContext().getCacheDir());
        byte[] jpgBytes;
        try {
            try (FileOutputStream fos = new FileOutputStream(tmpJpg)) {
                assertTrue(jbmp.compress(android.graphics.Bitmap.CompressFormat.JPEG, 90, fos));
            }
            android.media.ExifInterface exif = new android.media.ExifInterface(tmpJpg.getAbsolutePath());
            exif.setAttribute(android.media.ExifInterface.TAG_ORIENTATION,
                Integer.toString(android.media.ExifInterface.ORIENTATION_ROTATE_90));
            exif.saveAttributes();
            jpgBytes = java.nio.file.Files.readAllBytes(tmpJpg.toPath());
        } finally {
            jbmp.recycle();
            tmpJpg.delete();
        }

        Uri pngUri = create(".png", pngOut.toByteArray());
        Uri jpgUri = create(".jpg", jpgBytes);
        Uri badUri = create(".png", "not-a-valid-png".getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, pngUri));
            MainActivity activity = getActivity();
            await("rendering PNG in ImagePreviewPane", () -> {
                ImagePreviewPane pane = view(ImagePreviewPane.class, null);
                return pane != null && pane.isReady();
            });
            assertNull(onUi(() -> view(EditText.class, null)));
            assertNull(onUi(() -> view(Button.class, "Switch preview")));
            assertNull(onUi(() -> view(Button.class, "Save file")));
            ImagePreviewPane pane = onUi(() -> view(ImagePreviewPane.class, null));
            assertEquals(120, onUi(pane::imageWidth).intValue());
            assertEquals(80, onUi(pane::imageHeight).intValue());
            assertTrue(onUi(pane::hasAlpha));
            assertEquals(1.0, onUi(pane::zoomLevel), 0.01);

            onUi(() -> view(Button.class, "Zoom in").performClick());
            assertTrue(onUi(pane::zoomLevel) > 1.2);
            onUi(() -> view(Button.class, "Actual size").performClick());
            assertEquals(1.0, onUi(pane::zoomLevel), 0.01);
            onUi(() -> view(Button.class, "Fit image").performClick());
            assertTrue(onUi(pane::zoomLevel) > 1.0);

            // Switch to EXIF-rotated JPEG and verify display dimensions are transposed (90x160).
            onUi(() -> { activity.requestOpen(jpgUri, -1, 0, null); return null; });
            await("rendering EXIF-rotated JPEG", () -> {
                ImagePreviewPane p = view(ImagePreviewPane.class, null);
                return p != null && p.isReady() && p.imageWidth() == 90 && p.imageHeight() == 160;
            });
            assertFalse(onUi(() -> view(ImagePreviewPane.class, null).hasAlpha()));

            // Corrupt image shows error gracefully without crashing.
            onUi(() -> { activity.requestOpen(badUri, -1, 0, null); return null; });
            await("reporting corrupt image error", () -> {
                ImagePreviewPane p = view(ImagePreviewPane.class, null);
                return p != null && p.errorMessage() != null && !p.errorMessage().isEmpty();
            });
        } finally {
            resolver.delete(pngUri, null, null);
            resolver.delete(jpgUri, null, null);
            resolver.delete(badUri, null, null);
        }
    }

    public void testCsvPreviewIndexSelectCopyAndUnsavedEdit() throws Throwable {
        if (Build.VERSION.SDK_INT < 29) return;
        StringBuilder sb = new StringBuilder("Item,Price,Notes\n");
        sb.append("\"Bike, Road\",$1299.50,\"Fast 🚲\nMultiline\"\n");
        for (int i = 2; i <= 1500; i++) {
            sb.append("Item ").append(i).append(',').append(i * 10).append(".25,Note ").append(i).append('\n');
        }
        Uri csvUri = create(".csv", sb.toString().getBytes(UTF_8));
        ContentResolver resolver = getInstrumentation().getTargetContext().getContentResolver();
        try {
            setActivityIntent(new Intent(Intent.ACTION_VIEW, csvUri));
            getActivity();
            await("opening CSV in CsvPreviewPane and finishing index", () -> {
                CsvPreviewPane pane = view(CsvPreviewPane.class, null);
                return pane != null && pane.isComplete() && pane.indexedRows() == 1500;
            });
            CsvPreviewPane pane = onUi(() -> view(CsvPreviewPane.class, null));
            assertEquals(3, onUi(pane::columnCount).intValue());
            assertEquals("Item", onUi(() -> pane.columnName(0)));
            assertEquals("Price", onUi(() -> pane.columnName(1)));
            assertTrue(onUi(() -> pane.isNumericColumn(1)));
            assertFalse(onUi(() -> pane.isNumericColumn(0)));

            // Select the first data row's quoted multiline emoji cell and copy to clipboard.
            onUi(() -> {
                pane.scrollToRow(0);
                pane.selectCell(pane.currentByteOffset(), 0, 2);
                return null;
            });
            assertEquals("Fast 🚲\nMultiline", onUi(pane::selectedCellText));
            onUi(() -> view(Button.class, "Copy selected cell").performClick());
            String clip = onUi(() -> {
                android.content.ClipboardManager cb = (android.content.ClipboardManager)
                    getActivity().getSystemService(Context.CLIPBOARD_SERVICE);
                return cb != null && cb.hasPrimaryClip() ? cb.getPrimaryClip().getItemAt(0).getText().toString() : "";
            });
            assertEquals("Fast 🚲\nMultiline", clip);

            // Scroll deep into the CSV and verify virtualization works.
            onUi(() -> { pane.scrollToRow(1200); pane.selectCell(pane.currentByteOffset(), 1200, 0); return null; });
            assertEquals("Item 1201", onUi(pane::selectedCellText));

            // Switch to Source, make an unsaved edit on row 1, switch back to Preview and confirm live update.
            onUi(() -> { pane.scrollToRow(0); view(Button.class, "Switch preview").performClick(); return null; });
            await("switching CSV to editable Source", () -> view(EditText.class, null) != null
                && view(EditText.class, null).getText().toString().startsWith("Item,Price,Notes"));
            onUi(() -> {
                EditText ed = view(EditText.class, null);
                int pos = ed.getText().toString().indexOf("$1299.50");
                assertTrue(pos >= 0);
                ed.getText().replace(pos, pos + "$1299.50".length(), "$1499.00");
                view(Button.class, "Switch preview").performClick();
                return null;
            });
            await("CSV preview reflects unsaved Source edit", () -> {
                CsvPreviewPane p = view(CsvPreviewPane.class, null);
                if (p == null || !p.isComplete()) return false;
                p.scrollToRow(0);
                p.selectCell(p.currentByteOffset(), 0, 1);
                return "$1499.00".equals(p.selectedCellText());
            });
        } finally {
            resolver.delete(csvUri, null, null);
        }
    }

    private void sendTouch(long down, int action, float x, float y) {
        MotionEvent touch = MotionEvent.obtain(down, android.os.SystemClock.uptimeMillis(), action, x, y, 0);
        touch.setSource(InputDevice.SOURCE_TOUCHSCREEN);
        try { getInstrumentation().sendPointerSync(touch); }
        finally { touch.recycle(); }
    }

    private void sendPinch(long down, int action, float x, float y, float radius) {
        MotionEvent.PointerProperties[] properties = new MotionEvent.PointerProperties[2];
        MotionEvent.PointerCoords[] coordinates = new MotionEvent.PointerCoords[2];
        for (int i = 0; i < 2; i++) {
            properties[i] = new MotionEvent.PointerProperties();
            properties[i].id = i;
            properties[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coordinates[i] = new MotionEvent.PointerCoords();
            coordinates[i].x = x + (i == 0 ? -radius : radius);
            coordinates[i].y = y;
            coordinates[i].pressure = 1;
            coordinates[i].size = 1;
        }
        MotionEvent touch = MotionEvent.obtain(down, android.os.SystemClock.uptimeMillis(), action, 2,
            properties, coordinates, 0, 0, 1, 1, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
        try { getInstrumentation().sendPointerSync(touch); }
        finally { touch.recycle(); }
    }
}
