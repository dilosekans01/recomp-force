package io.github.gminustwo.recompforce;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Locale;

/**
 * The game file and the PC's recomp-android folder, chosen with the system's pickers from anywhere on the phone and copied
 * into the user folder (#20, #4: many phones' file managers don't show Android/data, where they had to be put by hand).
 * Both run on a thread of their own and answer {path, ""}, or {"", why not}.
 */
final class FilePicks {
    static final String CODE_FOLDER = "recomp-android";
    private static final String[] CODE_FILES = {"librf_aot.so", "module.json"};
    private static final String[] GAME_TYPES = {".3ds", ".cci", ".cxi", ".zcci", ".zcxi"};
    private static final long SPARE = 64L << 20;   // left free on the storage

    interface Progress { void at(long done, long total); }

    private FilePicks() {}

    /** The game file at {@code uri} copied into {@code folder} as its name + ".part": the launcher checks it, then names it. */
    static String[] copyGame(ContentResolver resolver, Uri uri, File folder, Progress progress) {
        String name = null;
        long size = -1;
        try (Cursor c = resolver.query(uri, new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                name = c.getString(0);
                size = c.isNull(1) ? -1 : c.getLong(1);
            }
        } catch (RuntimeException e) {
            return failed("That file could not be opened (" + e.getMessage() + ").");
        }
        name = name == null ? "" : new File(name).getName();
        final String lower = name.toLowerCase(Locale.ROOT);
        boolean known = false;
        for (String type : GAME_TYPES) known |= lower.endsWith(type) && lower.length() > type.length();
        if (!known) {
            return failed((name.isEmpty() ? "That file" : name) + " is not a game file: choose a decrypted .3ds, .cci, .cxi or .zcci" +
                          (lower.endsWith(".zip") || lower.endsWith(".7z") || lower.endsWith(".rar") ? " (unpack it first)." : "."));
        }
        final File part = new File(folder, name + ".part");
        final String error = copy(resolver, uri, part, size, 0, size, progress);
        return error.isEmpty() ? new String[] {part.getPath(), ""} : failed(error);
    }

    /** The native code's two files under the chosen folder (it, or one that holds it) copied into {@code folder}. */
    static String[] copyCode(ContentResolver resolver, Uri tree, File folder, Progress progress) {
        final Uri[] files = new Uri[CODE_FILES.length];
        final long[] sizes = new long[CODE_FILES.length];
        try {
            if (!findCode(resolver, tree, DocumentsContract.getTreeDocumentId(tree), files, sizes, 0)) {
                return failed("That folder doesn't have the native code: choose the " + CODE_FOLDER + " folder that Build for Android " +
                              "made on the PC (librf_aot.so and module.json are in it).");
            }
        } catch (RuntimeException e) {
            return failed("That folder could not be read (" + e.getMessage() + ").");
        }
        if (!folder.isDirectory() && !folder.mkdirs()) return failed("Could not make the folder " + folder + ".");
        long total = 0, done = 0;
        for (long s : sizes) total += Math.max(s, 0);
        for (int i = 0; i < files.length; i++) {
            final String error = copy(resolver, files[i], new File(folder, CODE_FILES[i] + ".part"), sizes[i], done, total, progress);
            if (!error.isEmpty()) {
                for (String name : CODE_FILES) new File(folder, name + ".part").delete();
                return failed(error);
            }
            done += Math.max(sizes[i], 0);
        }
        for (String name : CODE_FILES) {   // both whole: in place of the ones there
            if (!new File(folder, name + ".part").renameTo(new File(folder, name))) return failed("Could not put " + name + " in place.");
        }
        return new String[] {folder.getPath(), ""};
    }

    /** The code's files in this folder, else in its recomp-android, rf or user folder (the PC's user/rf/recomp-android). */
    private static boolean findCode(ContentResolver resolver, Uri tree, String id, Uri[] files, long[] sizes, int depth) {
        final String[] inner = {null, null, null};
        int found = 0;
        final Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        try (Cursor c = resolver.query(children, new String[] {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE}, null, null, null)) {
            while (c != null && c.moveToNext()) {
                final String name = c.getString(1);
                if (name == null) continue;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2))) {
                    if (name.equalsIgnoreCase(CODE_FOLDER)) inner[0] = c.getString(0);
                    else if (name.equalsIgnoreCase("rf")) inner[1] = c.getString(0);
                    else if (name.equalsIgnoreCase("user")) inner[2] = c.getString(0);
                    continue;
                }
                for (int i = 0; i < CODE_FILES.length; i++) {
                    if (!name.equals(CODE_FILES[i])) continue;
                    files[i] = DocumentsContract.buildDocumentUriUsingTree(tree, c.getString(0));
                    sizes[i] = c.isNull(3) ? -1 : c.getLong(3);
                    found++;
                }
            }
        }
        if (found == CODE_FILES.length) return true;
        for (String next : inner) {
            if (next != null && depth < 3 && findCode(resolver, tree, next, files, sizes, depth + 1)) return true;
        }
        return false;
    }

    /** "" once {@code to} holds all of {@code uri}, else what went wrong ({@code to} is then gone). */
    private static String copy(ContentResolver resolver, Uri uri, File to, long size, long before, long total, Progress progress) {
        final File folder = to.getParentFile();
        if (folder == null || (!folder.isDirectory() && !folder.mkdirs())) return "Could not make the folder " + folder + ".";
        if (size > 0 && folder.getUsableSpace() < size + SPARE) {
            return "There is not enough free space: " + (size >> 20) + " MB are needed, " + (folder.getUsableSpace() >> 20) + " MB are free.";
        }
        long done = 0;
        try (InputStream in = resolver.openInputStream(uri); FileOutputStream out = new FileOutputStream(to)) {
            if (in == null) throw new IOException("it could not be opened");
            final byte[] buf = new byte[1 << 20];
            long told = 0;
            for (int n; (n = in.read(buf)) > 0; ) {
                out.write(buf, 0, n);
                done += n;
                if (done - told >= 4L << 20) {
                    told = done;
                    progress.at(before + done, total);
                }
            }
            out.getFD().sync();
            if (done == 0) throw new IOException("the file is empty (its copy from the PC may not have finished)");
            if (size > 0 && done != size) throw new IOException("only " + done + " of " + size + " bytes came");
        } catch (IOException | RuntimeException e) {
            to.delete();
            return "The copy failed: " + e.getMessage() + ".";
        }
        return "";
    }

    private static String[] failed(String why) { return new String[] {"", why}; }
}
