// Serves the files of an open share sheet to the target the user picks (manual 04, "Gallery and share sheet"); only below the cache's share folder.
package io.jage.shell;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import java.io.File;
import java.io.FileNotFoundException;
import java.util.List;

public final class JageShareProvider extends ContentProvider {
    static final String FOLDER = "jage-share";

    static String authority(Context context) {
        return context.getPackageName() + ".jageshare";
    }

    static Uri uri(Context context, long id, String name) {
        return new Uri.Builder().scheme("content").authority(authority(context)).appendPath(Long.toString(id)).appendPath(name).build();
    }

    // content://<package>.jageshare/<id>/<name>, nothing else: no separator, no dot name, no other folder.
    private File file(Uri uri) throws FileNotFoundException {
        final List<String> parts = uri.getPathSegments();
        if (parts.size() != 2) throw new FileNotFoundException(uri.toString());
        for (String p : parts) {
            if (p.isEmpty() || p.equals(".") || p.equals("..") || p.indexOf('/') >= 0 || p.indexOf('\\') >= 0) throw new FileNotFoundException(uri.toString());
        }
        final File f = new File(new File(new File(getContext().getCacheDir(), FOLDER), parts.get(0)), parts.get(1));
        if (!f.isFile()) throw new FileNotFoundException(uri.toString());
        return f;
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException("read only: " + uri);
        return ParcelFileDescriptor.open(file(uri), ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        final File f;
        try {
            f = file(uri);
        } catch (FileNotFoundException e) {
            return null;
        }
        final String[] columns = projection != null ? projection : new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};
        final Object[] row = new Object[columns.length];
        final String name = f.getName().substring(f.getName().indexOf('-') + 1);
        for (int i = 0; i < columns.length; ++i) {
            if (OpenableColumns.DISPLAY_NAME.equals(columns[i])) row[i] = name;
            else if (OpenableColumns.SIZE.equals(columns[i])) row[i] = f.length();
        }
        final MatrixCursor cursor = new MatrixCursor(columns, 1);
        cursor.addRow(row);
        return cursor;
    }

    @Override
    public String getType(Uri uri) {
        final String name = uri.getLastPathSegment();
        final int dot = name == null ? -1 : name.lastIndexOf('.');
        if (dot < 0) return "application/octet-stream";
        final String ext = name.substring(dot + 1).toLowerCase(java.util.Locale.ROOT);
        final String mime = android.webkit.MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
        return mime != null ? mime : "application/octet-stream";
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }
}
