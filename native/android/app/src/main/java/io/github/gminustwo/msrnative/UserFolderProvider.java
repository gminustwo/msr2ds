package io.github.gminustwo.msrnative;

import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.graphics.Point;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.webkit.MimeTypeMap;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileReader;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.Locale;

/**
 * The user folder as a place in Android's own file browser and file pickers (#109). The app keeps the player's files
 * (the game file, the native code built on a PC, mods, texture packs, saves, logs) in its folder on the shared storage,
 * {@code Android/data/io.github.gminustwo.msrnative/files/user}, which phones on Android 11 and later keep from other
 * apps' file managers: on a Red Magic 11S Pro nothing could put the game there. Through this provider the system's
 * Files app (and any app's file picker) shows "msr2ds" beside Downloads and the SD card, and files are copied in and out
 * as anywhere else. The launcher's Open in Files button opens it there (MsrActivity.openUserFolder).
 *
 * The folder is the one the game uses (android.c msr_android_root): the place the launcher's Place row chose
 * (user-place.txt in the app's internal storage), else the app's folder on the phone's storage. Document ids are paths.
 */
public class UserFolderProvider extends DocumentsProvider {
    static final String AUTHORITY = "io.github.gminustwo.msrnative.user";
    static final String ROOT_ID = "user";

    private static final String[] ROOT_COLUMNS = {
        Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS, Root.COLUMN_TITLE, Root.COLUMN_SUMMARY, Root.COLUMN_DOCUMENT_ID,
        Root.COLUMN_ICON, Root.COLUMN_AVAILABLE_BYTES, Root.COLUMN_MIME_TYPES
    };
    private static final String[] DOCUMENT_COLUMNS = {
        Document.COLUMN_DOCUMENT_ID, Document.COLUMN_MIME_TYPE, Document.COLUMN_DISPLAY_NAME,
        Document.COLUMN_LAST_MODIFIED, Document.COLUMN_FLAGS, Document.COLUMN_SIZE
    };

    @Override
    public boolean onCreate() {
        return true;
    }

    /** The user folder (made if it is not there yet) */
    private File userFolder() {
        File root = null;
        final File place = new File(getContext().getFilesDir(), "user-place.txt");
        if (place.isFile()) {
            try (BufferedReader r = new BufferedReader(new FileReader(place))) {
                final String line = r.readLine();
                if (line != null && !line.trim().isEmpty()) {
                    final File chosen = new File(line.trim());
                    if (chosen.isDirectory() && chosen.canWrite()) root = chosen;
                }
            } catch (IOException ignored) {
                // the phone's storage, below
            }
        }
        if (root == null) root = getContext().getExternalFilesDir(null);
        if (root == null) root = getContext().getFilesDir();
        final File user = new File(root, "user");
        if (!user.isDirectory()) user.mkdirs();
        return user;
    }

    private String docId(File f) {
        return f.getAbsolutePath();
    }

    /** A document id's file, only inside the user folder */
    private File fileOf(String id) throws FileNotFoundException {
        final File f = new File(id);
        if (!inside(userFolder(), f)) throw new FileNotFoundException("not in the user folder: " + id);
        return f;
    }

    private static boolean inside(File parent, File child) {
        try {
            final String p = parent.getCanonicalPath(), c = child.getCanonicalPath();
            return c.equals(p) || c.startsWith(p + File.separator);
        } catch (IOException e) {
            return false;
        }
    }

    private static String mimeOf(File f) {
        if (f.isDirectory()) return Document.MIME_TYPE_DIR;
        final String name = f.getName();
        final int dot = name.lastIndexOf('.');
        if (dot >= 0) {
            final String ext = name.substring(dot + 1).toLowerCase(Locale.ROOT);
            final String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null) return mime;
        }
        return "application/octet-stream";
    }

    private void addRow(MatrixCursor c, File f) {
        int flags = 0;
        if (f.isDirectory()) {
            if (f.canWrite()) flags |= Document.FLAG_DIR_SUPPORTS_CREATE;
        } else if (f.canWrite()) {
            flags |= Document.FLAG_SUPPORTS_WRITE;
        }
        final File parent = f.getParentFile();
        if (parent != null && parent.canWrite() && !f.equals(userFolder())) {
            flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        }
        final String name = f.equals(userFolder()) ? "msr2ds user folder" : f.getName();
        c.newRow()
            .add(Document.COLUMN_DOCUMENT_ID, docId(f))
            .add(Document.COLUMN_MIME_TYPE, mimeOf(f))
            .add(Document.COLUMN_DISPLAY_NAME, name)
            .add(Document.COLUMN_LAST_MODIFIED, f.lastModified())
            .add(Document.COLUMN_FLAGS, flags)
            .add(Document.COLUMN_SIZE, f.isDirectory() ? null : f.length());
    }

    @Override
    public Cursor queryRoots(String[] projection) {
        final MatrixCursor c = new MatrixCursor(projection != null ? projection : ROOT_COLUMNS);
        final File user = userFolder();
        c.newRow()
            .add(Root.COLUMN_ROOT_ID, ROOT_ID)
            .add(Root.COLUMN_FLAGS, Root.FLAG_SUPPORTS_CREATE | Root.FLAG_SUPPORTS_IS_CHILD | Root.FLAG_LOCAL_ONLY
                                    | Root.FLAG_SUPPORTS_SEARCH)
            .add(Root.COLUMN_TITLE, "msr2ds")
            .add(Root.COLUMN_SUMMARY, "Game file, native code, mods, saves, logs")
            .add(Root.COLUMN_DOCUMENT_ID, docId(user))
            .add(Root.COLUMN_ICON, R.mipmap.ic_launcher)
            .add(Root.COLUMN_AVAILABLE_BYTES, user.getFreeSpace())
            .add(Root.COLUMN_MIME_TYPES, "*/*");
        return c;
    }

    @Override
    public Cursor queryDocument(String documentId, String[] projection) throws FileNotFoundException {
        final MatrixCursor c = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        final File f = fileOf(documentId);
        if (!f.exists()) throw new FileNotFoundException(documentId);
        addRow(c, f);
        return c;
    }

    @Override
    public Cursor queryChildDocuments(String parentDocumentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        final MatrixCursor c = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        final File parent = fileOf(parentDocumentId);
        final File[] children = parent.listFiles();
        if (children != null) {
            for (File f : children) addRow(c, f);
        }
        return c;
    }

    @Override
    public Cursor querySearchDocuments(String rootId, String query, String[] projection) throws FileNotFoundException {
        final MatrixCursor c = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        final String q = query.toLowerCase(Locale.ROOT);
        final ArrayDeque<File> todo = new ArrayDeque<>();
        todo.add(userFolder());
        int found = 0;
        while (!todo.isEmpty() && found < 100) {
            final File[] children = todo.poll().listFiles();
            if (children == null) continue;
            for (File f : children) {
                if (f.isDirectory()) todo.add(f);
                if (f.getName().toLowerCase(Locale.ROOT).contains(q)) {
                    addRow(c, f);
                    found++;
                }
            }
        }
        return c;
    }

    @Override
    public boolean isChildDocument(String parentDocumentId, String documentId) {
        return inside(new File(parentDocumentId), new File(documentId));
    }

    @Override
    public String getDocumentType(String documentId) throws FileNotFoundException {
        return mimeOf(fileOf(documentId));
    }

    @Override
    public ParcelFileDescriptor openDocument(String documentId, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        return ParcelFileDescriptor.open(fileOf(documentId), ParcelFileDescriptor.parseMode(mode));
    }

    @Override
    public AssetFileDescriptor openDocumentThumbnail(String documentId, Point sizeHint, CancellationSignal signal)
            throws FileNotFoundException {
        throw new FileNotFoundException("no thumbnails");
    }

    @Override
    public String createDocument(String parentDocumentId, String mimeType, String displayName)
            throws FileNotFoundException {
        final File parent = fileOf(parentDocumentId);
        File f = new File(parent, displayName);
        for (int n = 2; f.exists(); n++) {   // (a name that is taken: "name (2).ext", as the system's own providers do)
            final int dot = displayName.lastIndexOf('.');
            f = new File(parent, dot > 0 ? displayName.substring(0, dot) + " (" + n + ")" + displayName.substring(dot)
                                         : displayName + " (" + n + ")");
        }
        try {
            final boolean made = Document.MIME_TYPE_DIR.equals(mimeType) ? f.mkdirs() : f.createNewFile();
            if (!made) throw new FileNotFoundException("could not make " + f);
        } catch (IOException e) {
            throw new FileNotFoundException("could not make " + f + ": " + e.getMessage());
        }
        return docId(f);
    }

    @Override
    public void deleteDocument(String documentId) throws FileNotFoundException {
        final File f = fileOf(documentId);
        if (f.equals(userFolder())) throw new FileNotFoundException("the user folder itself");
        if (!deleteAll(f)) throw new FileNotFoundException("could not delete " + f);
    }

    private static boolean deleteAll(File f) {
        final File[] children = f.isDirectory() ? f.listFiles() : null;
        if (children != null) {
            for (File c : children) {
                if (!deleteAll(c)) return false;
            }
        }
        return f.delete();
    }

    @Override
    public String renameDocument(String documentId, String displayName) throws FileNotFoundException {
        final File f = fileOf(documentId);
        final File to = new File(f.getParentFile(), displayName);
        if (to.exists() || !f.renameTo(to)) throw new FileNotFoundException("could not rename " + f + " to " + displayName);
        return docId(to);
    }
}
