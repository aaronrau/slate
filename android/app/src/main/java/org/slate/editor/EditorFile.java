package org.slate.editor;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract.Document;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;

import java.io.*;

final class EditorFile implements AutoCloseable {
    final NativeDocument document = new NativeDocument();
    String name = "Untitled";
    Uri uri;
    boolean dirty;
    private File backing;
    private Revision opened;

    private record FileStamp(long device, long inode, long size, long seconds, long nanos) {}
    record Revision(Metadata row, FileStamp file) {
        boolean cannotConfirm(Revision current) { return (file != null && current.file == null) || changed(current); }

        boolean changed(Revision current) {
            // A MediaStore catalog row may be indexed after its bytes are already
            // visible. The opened file and its directory entry are authoritative.
            if (file != null && current.file != null) return !file.equals(current.file);
            return row.changed(current.row);
        }
    }

    private static FileStamp stamp(ParcelFileDescriptor fd) throws IOException {
        try {
            StructStat stat = Os.fstat(fd.getFileDescriptor());
            if (!OsConstants.S_ISREG(stat.st_mode)) return null;
            long nanos = Build.VERSION.SDK_INT >= 27 ? stat.st_mtim.tv_nsec : 0;
            return new FileStamp(stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime, nanos);
        } catch (android.system.ErrnoException e) { throw new IOException(e); }
    }

    static Revision deletionRevision(ContentResolver resolver, Uri uri, Metadata row, boolean inspectFile) {
        if (inspectFile) {
            try (ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "r")) {
                if (fd != null) return new Revision(row, stamp(fd));
            } catch (IOException | SecurityException | UnsupportedOperationException ignored) {
                // Delete permission can be independent of permission to read the bytes.
            }
        }
        return new Revision(row, null);
    }

    private static Revision revision(ContentResolver resolver, Uri uri, boolean inspectFile) throws IOException {
        Metadata row = metadata(resolver, uri);
        if (inspectFile) {
            try (ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "r")) {
                if (fd != null) return new Revision(row, stamp(fd));
            }
        }
        return new Revision(row, null);
    }

    record Metadata(String name, Long size, Long modified) {
        boolean changed(Metadata current) {
            return (size != null && current.size != null && !size.equals(current.size))
                || (modified != null && current.modified != null && !modified.equals(current.modified));
        }
    }

    private static Metadata metadata(ContentResolver resolver, Uri uri) {
        String name = uri.getLastPathSegment();
        Long size = null, modified = null;
        // A content URI supplied by Open With need not implement DocumentsProvider.
        try (Cursor c = resolver.query(uri, null, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int i = c.getColumnIndex(Document.COLUMN_DISPLAY_NAME);
                if (i >= 0 && !c.isNull(i)) name = c.getString(i);
                i = c.getColumnIndex(Document.COLUMN_SIZE);
                if (i >= 0 && !c.isNull(i)) size = c.getLong(i);
                i = c.getColumnIndex(Document.COLUMN_LAST_MODIFIED);
                if (i >= 0 && !c.isNull(i)) modified = c.getLong(i);
            }
        } catch (SecurityException ignored) {
            // Save As can grant write-only access. Such providers may decline a query.
        }
        return new Metadata(name == null ? "Document" : name, size, modified);
    }

    static EditorFile open(Context context, Uri uri) throws IOException {
        EditorFile file = new EditorFile();
        try {
            file.uri = uri;
            ContentResolver resolver = context.getContentResolver();
            Metadata row = metadata(resolver, uri);
            file.name = row.name;
            try (ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "r")) {
                if (fd == null) throw new IOException("Provider could not open this file");
                FileStamp source = stamp(fd);
                file.opened = new Revision(row, source);
                if (source != null) {
                    file.document.open(fd.getFd());
                } else {
                    file.backing = File.createTempFile("slate-stream-", ".tmp", context.getCacheDir());
                    try (InputStream input = new FileInputStream(fd.getFileDescriptor());
                         OutputStream output = new FileOutputStream(file.backing)) {
                        transfer(input, output);
                    }
                    file.document.open(file.backing);
                }
            }
            return file;
        } catch (Exception e) {
            file.close();
            throw e;
        }
    }

    void save(Context context, Uri destination) throws IOException {
        ContentResolver resolver = context.getContentResolver();
        boolean same = destination.equals(uri);
        Revision target = revision(resolver, destination, same && opened != null && opened.file != null);
        if (same && opened != null && opened.changed(target))
            throw new IOException("This file changed in storage. Use Save as to keep your edits.");

        // Rebase the live model onto the complete staged bytes before a provider can
        // truncate the original descriptor. A failed transfer can then be retried.
        if (backing == null) {
            File stage = File.createTempFile("slate-save-", ".tmp", context.getCacheDir());
            try {
                document.save(stage);
                backing = stage;
            } finally {
                if (backing != stage) stage.delete();
            }
        } else {
            document.save(backing);
        }
        if (target.changed(revision(resolver, destination, target.file != null)))
            throw new IOException("The destination changed during save. Try Save as.");

        try (FileInputStream input = new FileInputStream(backing);
             OutputStream output = resolver.openOutputStream(destination, "wt")) {
            if (output == null) throw new IOException("Provider declined the write");
            transfer(input, output);
        } catch (IOException e) {
            if (same) opened = revision(resolver, destination, target.file != null);
            throw new IOException("Save did not finish. Your edited copy is still open. " + e.getMessage(), e);
        }
        opened = new Revision(metadata(resolver, destination), null);
        name = opened.row.name;
        uri = destination;
        dirty = false;
        // Regular providers can become the backing again, releasing staging disk
        // space immediately. A pipe or unavailable read handle keeps the stage.
        try (ParcelFileDescriptor fd = resolver.openFileDescriptor(uri, "r")) {
            FileStamp saved = fd == null ? null : stamp(fd);
            if (saved != null && saved.size == document.size()) {
                document.open(fd.getFd());
                opened = new Revision(opened.row, saved);
                backing.delete();
                backing = null;
            }
        } catch (IOException | SecurityException | IllegalStateException ignored) {
            // The complete staged model remains usable after the successful write.
        }
    }

    void relocate(Context context, Uri newUri, String newName) throws IOException {
        ContentResolver resolver = context.getContentResolver();
        Metadata row = metadata(resolver, newUri);
        FileStamp fileStamp = null;
        try (ParcelFileDescriptor fd = resolver.openFileDescriptor(newUri, "r")) {
            if (fd != null) {
                fileStamp = stamp(fd);
                // Android FUSE can invalidate the previous open descriptor after a rename;
                // rebind the piece tree's backing file descriptor without copying any bytes.
                if (backing == null && fileStamp != null) document.rebind(fd.getFd());
            }
        } catch (SecurityException | UnsupportedOperationException ignored) {}
        uri = newUri;
        name = row.name != null && !row.name.isEmpty() ? row.name : newName;
        opened = new Revision(row, fileStamp);
    }

    private static void transfer(InputStream input, OutputStream output) throws IOException {
        byte[] block = new byte[128 * 1024];
        int count;
        while ((count = input.read(block)) != -1) output.write(block, 0, count);
    }

    @Override public void close() {
        document.close();
        if (backing != null) backing.delete();
    }
}
