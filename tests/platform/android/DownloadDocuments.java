package com.sachk.spool;

import android.database.Cursor;
import android.database.MatrixCursor;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.ProxyFileDescriptorCallback;
import android.os.storage.StorageManager;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsProvider;
import android.system.ErrnoException;
import android.system.OsConstants;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

// Private to the test APK. Each tree exercises a different storage provider.
public final class DownloadDocuments extends DocumentsProvider {
    private final CountDownLatch chapterListings = new CountDownLatch(2);
    private int renameFailures;
    private int evictedFailures;

    @Override public boolean onCreate() { return true; }

    private File file(String id) {
        if (id.contains("/") || id.contains(".."))
            throw new IllegalArgumentException();
        return new File(getContext().getFilesDir(), id);
    }

    @Override public Cursor queryRoots(String[] projection) {
        return new MatrixCursor(new String[] { "root_id" });
    }

    @Override public boolean isChildDocument(String parent, String id) {
        return id.startsWith(parent + ":");
    }

    private MatrixCursor rows(String[] columns) {
        return new MatrixCursor(columns != null ? columns : new String[] { Document.COLUMN_DOCUMENT_ID,
            Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE, Document.COLUMN_FLAGS, Document.COLUMN_SIZE });
    }

    private void add(MatrixCursor rows, String id) {
        boolean folder = !id.contains(":") || file(id).isDirectory();
        if (!folder && !file(id).exists())
            return;
        MatrixCursor.RowBuilder row = rows.newRow();
        row.add(Document.COLUMN_DOCUMENT_ID, id);
        row.add(Document.COLUMN_DISPLAY_NAME, id.substring(id.lastIndexOf(':') + 1));
        row.add(Document.COLUMN_MIME_TYPE, folder ? Document.MIME_TYPE_DIR : "video/mp4");
        row.add(Document.COLUMN_SIZE, file(id).length());
        row.add(Document.COLUMN_FLAGS, folder ? Document.FLAG_DIR_SUPPORTS_CREATE :
            Document.FLAG_SUPPORTS_WRITE | Document.FLAG_SUPPORTS_DELETE |
                (id.startsWith("fixed:") ? 0 : Document.FLAG_SUPPORTS_RENAME));
    }

    @Override public Cursor queryDocument(String id, String[] projection) {
        MatrixCursor rows = rows(projection);
        add(rows, id);
        return rows;
    }

    @Override public Cursor queryChildDocuments(String parent, String[] projection, String sort) {
        MatrixCursor rows = rows(projection);
        for (String id : getContext().getFilesDir().list())
            if (isChildDocument(parent, id) && id.lastIndexOf(':') == parent.length())
                add(rows, id);
        // Both chapters see the same empty folder before either creates its part.
        if (parent.equals("books:Music:Media:Media") && chapterListings.getCount() > 0) {
            chapterListings.countDown();
            try {
                if (!chapterListings.await(10, TimeUnit.SECONDS))
                    throw new IllegalStateException("second chapter did not list the folder");
            } catch (InterruptedException interrupted) {
                throw new IllegalStateException(interrupted);
            }
        }
        return rows;
    }

    @Override public String createDocument(String parent, String mime, String name) throws FileNotFoundException {
        String id = parent + ":" + name;
        try {
            if (Document.MIME_TYPE_DIR.equals(mime) ? file(id).mkdir() : file(id).createNewFile())
                return id;
        } catch (IOException ignored) {}
        throw new FileNotFoundException();
    }

    @Override public String renameDocument(String id, String name) throws FileNotFoundException {
        String renamed = id.substring(0, id.lastIndexOf(':') + 1) + name;
        if (id.startsWith("fixed:") || (id.startsWith("locked:") && renameFailures++ < 4)
                || (id.startsWith("evicted:") && evictedFailures++ < 4)
                || !file(id).renameTo(file(renamed)))
            throw new FileNotFoundException();
        return renamed;
    }

    @Override public void deleteDocument(String id) throws FileNotFoundException {
        if (id.startsWith("denied:") || !file(id).delete())
            throw new FileNotFoundException();
    }

    @Override public ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        if (!file(id).exists())
            throw new FileNotFoundException();
        try {
            if (mode.contains("w") && file(id).length() > 0) {
                if (id.startsWith("pipe:")) {
                    ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
                    pipe[1].close();
                    return pipe[0];
                }
                if (id.startsWith("changed:")) {
                    try (RandomAccessFile changed = new RandomAccessFile(file(id), "rw")) {
                        changed.setLength(changed.length() - 1);
                    }
                }
            }
            if (id.startsWith("full:") && mode.contains("w"))
                return getContext().getSystemService(StorageManager.class).openProxyFileDescriptor(
                    ParcelFileDescriptor.MODE_READ_WRITE, new ProxyFileDescriptorCallback() {
                        @Override public long onGetSize() { return 0; }
                        @Override public int onWrite(long offset, int count, byte[] data) throws ErrnoException {
                            throw new ErrnoException("write", OsConstants.ENOSPC);
                        }
                        @Override public void onRelease() {}
                    }, new Handler(Looper.getMainLooper()));
            // As allowed by ContentResolver, "w" truncates while "rw" preserves the part.
            int flags = ParcelFileDescriptor.parseMode(mode);
            if (mode.equals("w"))
                flags |= ParcelFileDescriptor.MODE_TRUNCATE;
            return ParcelFileDescriptor.open(file(id), flags);
        } catch (IOException e) {
            throw new FileNotFoundException();
        }
    }
}
