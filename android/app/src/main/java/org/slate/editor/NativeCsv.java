package org.slate.editor;

final class NativeCsv implements AutoCloseable {
    static { System.loadLibrary("slate_android"); }

    private static native long create(long docHandle);
    private static native void destroy(long handle);
    private static native void cancelIndex(long handle);
    private static native boolean buildIndex(long handle);
    private static native long[] stats(long handle);
    private static native String[] columnNames(long handle);
    private static native boolean[] columnNumeric(long handle);
    private static native String[] sampleWidest(long handle);
    private static native long offsetForRow(long handle, long targetRow);
    private static native long[] locateOffset(long handle, long byteOffset);
    private static native long[] stepRows(long handle, long currentOffset, long currentRow, long delta);
    private static native Object[] readRows(long handle, long byteOffset, int maxRows, long rowHint, int colBegin, int colEnd);
    private static native String extractTsv(long handle, long firstRowOffset, long rowCount,
                                            int colBegin, int colEnd, boolean includeHeader, int maxBytes);

    record Stats(long fileSize, long dataOffset, long indexedRows, long indexedBytes, boolean complete, boolean hasHeader) {}
    record Location(long rowOffset, long dataRow) {}
    record RowWindow(long[] byteStarts, long[] byteNexts, long[] rowNumbers, String[] cells, int colBegin, int colEnd) {
        int rowCount() { return byteStarts.length; }
        int colCount() { return Math.max(0, colEnd - colBegin); }
        String cell(int row, int col) {
            int c = col - colBegin;
            if (row < 0 || row >= byteStarts.length || c < 0 || c >= colEnd - colBegin) return "";
            String v = cells[row * (colEnd - colBegin) + c];
            return v == null ? "" : v;
        }
    }

    private long handle;
    private int activeUsers;
    private boolean closed;

    final String[] columnNames;
    final boolean[] columnNumeric;
    final String[] sampleWidest;

    NativeCsv(NativeDocument document) {
        handle = create(document.nativeHandle());
        columnNames = columnNames(handle);
        columnNumeric = columnNumeric(handle);
        sampleWidest = sampleWidest(handle);
    }

    private synchronized long acquire() {
        if (closed || handle == 0) return 0;
        activeUsers++;
        return handle;
    }

    private synchronized void release() {
        activeUsers--;
        if (closed && activeUsers == 0 && handle != 0) {
            destroy(handle);
            handle = 0;
        }
    }

    boolean buildIndex() {
        long h = acquire();
        if (h == 0) return false;
        try { return buildIndex(h); }
        finally { release(); }
    }

    Stats stats() {
        long h = acquire();
        if (h == 0) return new Stats(0, 0, 0, 0, true, false);
        try {
            long[] s = stats(h);
            return new Stats(s[0], s[1], s[2], s[3], s[4] != 0, s[5] != 0);
        } finally { release(); }
    }

    long offsetForRow(long targetRow) {
        long h = acquire();
        if (h == 0) return 0;
        try { return offsetForRow(h, targetRow); }
        finally { release(); }
    }

    Location locateOffset(long byteOffset) {
        long h = acquire();
        if (h == 0) return new Location(0, -1);
        try {
            long[] loc = locateOffset(h, byteOffset);
            return new Location(loc[0], loc[1]);
        } finally { release(); }
    }

    Location stepRows(long currentOffset, long currentRow, long delta) {
        long h = acquire();
        if (h == 0) return new Location(currentOffset, currentRow);
        try {
            long[] loc = stepRows(h, currentOffset, currentRow, delta);
            return new Location(loc[0], loc[1]);
        } finally { release(); }
    }

    RowWindow readRows(long byteOffset, int maxRows, long rowHint, int colBegin, int colEnd) {
        long h = acquire();
        if (h == 0) return new RowWindow(new long[0], new long[0], new long[0], new String[0], colBegin, colEnd);
        try {
            Object[] raw = readRows(h, byteOffset, maxRows, rowHint, colBegin, colEnd);
            return new RowWindow((long[])raw[0], (long[])raw[1], (long[])raw[2], (String[])raw[3], colBegin, colEnd);
        } finally { release(); }
    }

    String extractTsv(long firstRowOffset, long rowCount, int colBegin, int colEnd, boolean includeHeader, int maxBytes) {
        long h = acquire();
        if (h == 0) return "";
        try { return extractTsv(h, firstRowOffset, rowCount, colBegin, colEnd, includeHeader, maxBytes); }
        finally { release(); }
    }

    @Override public void close() {
        long toDestroy = 0;
        synchronized (this) {
            if (closed) return;
            closed = true;
            if (handle != 0) {
                cancelIndex(handle);
                if (activeUsers == 0) {
                    toDestroy = handle;
                    handle = 0;
                }
            }
        }
        if (toDestroy != 0) destroy(toDestroy);
    }
}
