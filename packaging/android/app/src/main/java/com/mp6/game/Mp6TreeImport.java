package com.mp6.game;

import static com.mp6.game.Mp6Files.deleteTree;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;

/** One active folder import per process. The worker uses the application's
 * resolver so it never holds a reference to the activity. */
final class Mp6TreeImport {
    // Import state values -- MUST mirror src/content/content_import.h.
    private static final int IMPORT_IDLE = 0;
    private static final int IMPORT_RUNNING = 1;
    private static final int IMPORT_DONE = 2;
    private static final int IMPORT_FAILED = 3;
    private static final int IMPORT_CANCELLED = 4;
    private static final int MAX_FST_ENTRIES = 1 << 16;
    private static final int MAX_FST_BYTES = 8 * 1024 * 1024;
    private static final int BOOT_BYTES = 0x440;
    private static final long MAX_DISC_BYTES = 1459978240L;
    private static final long MAX_WANTED_BYTES = 1610612736L;

    private static volatile int sImportState = IMPORT_IDLE;
    private static volatile long sImportBytesDone = 0;
    private static volatile long sImportBytesTotal = 0;
    private static volatile int sImportFilesDone = 0;
    private static volatile int sImportFilesTotal = 0;
    private static volatile String sImportCurrent = "";
    private static volatile String sImportError = "";
    private static volatile boolean sImportCancel = false;

    private final ContentResolver resolver;

    private Mp6TreeImport(ContentResolver resolver) {
        this.resolver = resolver;
    }

    static synchronized boolean start(ContentResolver resolver, String treeUri, String destRoot) {
        if (sImportState == IMPORT_RUNNING || resolver == null || treeUri == null || treeUri.isEmpty()
                || destRoot == null || destRoot.isEmpty()) return false;
        sImportBytesDone = 0;
        sImportBytesTotal = 0;
        sImportFilesDone = 0;
        sImportFilesTotal = 0;
        sImportCurrent = "";
        sImportError = "";
        sImportCancel = false;
        sImportState = IMPORT_RUNNING;
        try {
            Uri uri = Uri.parse(treeUri);
            Mp6TreeImport worker = new Mp6TreeImport(resolver);
            new Thread(() -> worker.runTreeImport(uri, destRoot), "mp6TreeImport").start();
            return true;
        } catch (RuntimeException e) {
            sImportError = "could not start folder import worker: " + e;
            sImportState = IMPORT_IDLE;
            return false;
        }
    }

    static long[] progress() {
        return new long[] { sImportState, sImportBytesDone, sImportBytesTotal,
                sImportFilesDone, sImportFilesTotal };
    }

    static String currentFile() { return sImportCurrent; }
    static String error() { return sImportError; }
    static void cancel() { sImportCancel = true; }

    private static class DocEntry {
        final String documentId;
        final String name;
        final String mime;
        final long size;
        final boolean sizeKnown;

        DocEntry(String documentId, String name, String mime, long size, boolean sizeKnown) {
            this.documentId = documentId;
            this.name = name;
            this.mime = mime;
            this.size = size;
            this.sizeKnown = sizeKnown;
        }

        boolean isDirectory() {
            return DocumentsContract.Document.MIME_TYPE_DIR.equals(mime);
        }
    }

    private ArrayList<DocEntry> listChildren(Uri treeUri, String parentDocId) throws IOException {
        if (parentDocId == null) throw new IOException("document provider returned a null document ID");
        ArrayList<DocEntry> out = new ArrayList<>();
        Uri childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentDocId);
        Cursor c = resolver.query(childrenUri, new String[] {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_SIZE }, null, null, null);
        if (c == null) throw new IOException("document provider returned no child listing");
        try {
            while (c.moveToNext()) {
                String documentId = c.getString(0);
                String displayName = c.getString(1);
                String mime = c.getString(2);
                if (documentId == null || displayName == null || mime == null) {
                    throw new IOException("document provider returned an entry with null identity fields");
                }
                long size = c.isNull(3) ? 0 : c.getLong(3);
                boolean sizeKnown = !c.isNull(3) && size >= 0;
                out.add(new DocEntry(documentId, displayName, mime,
                        sizeKnown ? size : 0, sizeKnown));
                if (out.size() > MAX_FST_ENTRIES) {
                    throw new IOException("document provider directory exceeds 65,536 entries");
                }
            }
        } finally {
            c.close();
        }
        return out;
    }

    private static DocEntry findChild(ArrayList<DocEntry> children, String name) throws IOException {
        DocEntry match = null;
        for (DocEntry e : children) {
            if (e.name.equalsIgnoreCase(name)) {
                if (!safeDisplayName(e.name)) {
                    throw new IOException("unsafe document provider display name: " + e.name);
                }
                if (match != null) {
                    throw new IOException("ambiguous case-colliding provider entries: "
                            + match.name + " and " + e.name);
                }
                match = e;
            }
        }
        return match; // unique case drift is tolerated for hand-copied roots
    }

    // The wanted file set -- MUST mirror content_import.cpp's wanted_file().
    private static boolean wantedFile(String rel) {
        if (rel.endsWith("/dummy") || rel.contains("/CVS/")) return false;
        return rel.equals("opening.bnr")
                || rel.equals("sound/MP6_SND.msm")
                || rel.equals("sound/MP6_Str.pdt")
                || rel.equals("data") || rel.startsWith("data/")
                || rel.equals("mess") || rel.startsWith("mess/")
                || rel.equals("mic") || rel.startsWith("mic/")
                || rel.equals("movie") || rel.startsWith("movie/");
    }

    private static boolean safeRelPath(String rel) {
        if (rel == null || rel.isEmpty() || rel.startsWith("/")) return false;
        final String invalid = "<>\"|?*";
        final String[] reserved = {
                "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$"
        };
        String[] parts = rel.split("/", -1);
        for (String part : parts) {
            if (part.isEmpty() || part.equals(".") || part.equals("..")
                    || part.endsWith(".") || part.endsWith(" ")
                    || part.indexOf('\\') >= 0 || part.indexOf(':') >= 0) return false;
            for (int i = 0; i < part.length(); ++i) {
                char ch = part.charAt(i);
                if (ch < 0x20 || ch > 0x7e || invalid.indexOf(ch) >= 0) return false;
            }
            String base = part.split("\\.", 2)[0].toUpperCase(Locale.ROOT);
            for (String name : reserved) if (base.equals(name)) return false;
            if (base.length() == 4 && (base.startsWith("COM") || base.startsWith("LPT"))
                    && base.charAt(3) >= '1' && base.charAt(3) <= '9') return false;
        }
        return true;
    }

    private static boolean safeDisplayName(String name) {
        return name != null && name.indexOf('/') < 0 && safeRelPath(name);
    }

    private static File safeChild(File root, String rel) throws IOException {
        if (!safeRelPath(rel)) throw new IOException("unsafe content path: " + rel);
        File out = new File(root, rel);
        String rootPath = root.getCanonicalPath();
        String outPath = out.getCanonicalPath();
        if (!outPath.startsWith(rootPath + File.separator)) {
            throw new IOException("content path escapes destination: " + rel);
        }
        return out;
    }

    private static class WantedDoc {
        final DocEntry entry;
        final String rel; // files-root-relative
        final long expectedSize;

        WantedDoc(DocEntry entry, String rel, long expectedSize) {
            this.entry = entry;
            this.rel = rel;
            this.expectedSize = expectedSize;
        }
    }

    private void collectWanted(Uri treeUri, String dirDocId, String relPrefix,
            ArrayList<WantedDoc> out, HashSet<String> visitedDirs, int[] nodeCount,
            int depth, ArrayList<DocEntry> entries) throws IOException {
        if (depth >= 256) throw new IOException("document provider tree exceeds 256 directory levels");
        if (!visitedDirs.add(dirDocId)) {
            throw new IOException("document provider tree contains a directory cycle or alias");
        }
        if (entries == null) entries = listChildren(treeUri, dirDocId);
        for (DocEntry e : entries) {
            if (sImportCancel) return;
            if (++nodeCount[0] > MAX_FST_ENTRIES) {
                throw new IOException("document provider tree exceeds 65,536 nodes");
            }
            String rel = relPrefix.isEmpty() ? e.name : relPrefix + "/" + e.name;
            if (!safeDisplayName(e.name) || !safeRelPath(rel) || rel.length() >= 1024) {
                throw new IOException("unsafe document provider display name: " + rel);
            }
            if (e.isDirectory()) {
                // Only descend into trees that can still contain wanted files
                // (skips dll/ entirely).
                if (rel.equals("data") || rel.equals("mess") || rel.equals("mic") || rel.equals("sound")
                        || rel.equals("movie") || rel.startsWith("data/") || rel.startsWith("mess/")
                        || rel.startsWith("mic/") || rel.startsWith("movie/")) {
                    collectWanted(treeUri, e.documentId, rel, out, visitedDirs,
                            nodeCount, depth + 1, null);
                }
            } else if (wantedFile(rel)) {
                out.add(new WantedDoc(e, rel, -1));
            }
        }
    }

    private boolean copyDoc(Uri treeUri, DocEntry src, File dest, String rel, long expectedSize,
            byte[] buf) {
        sImportCurrent = rel;
        File parent = dest.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            sImportError = "could not create " + parent.getAbsolutePath();
            return false;
        }
        Uri docUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, src.documentId);
        boolean success = false;
        long copied = 0;
        int zeroReads = 0;
        try (InputStream in = resolver.openInputStream(docUri);
                OutputStream out = new FileOutputStream(dest)) {
            if (in == null) {
                sImportError = "could not open " + rel;
                return false;
            }
            int got;
            while ((got = in.read(buf)) != -1) {
                if (got == 0) {
                    if (++zeroReads > 8) throw new IOException("source made no progress at " + rel);
                    continue;
                }
                zeroReads = 0;
                if (sImportCancel) {
                    return false;
                }
                if ((expectedSize >= 0 && (copied > expectedSize || got > expectedSize - copied)) ||
                        (expectedSize < 0 && (copied > MAX_WANTED_BYTES ||
                                got > MAX_WANTED_BYTES - copied))) {
                    sImportError = "source exceeds expected length at " + rel;
                    return false;
                }
                out.write(buf, 0, got);
                copied += got;
                sImportBytesDone += got;
            }
            if (sImportCancel) return false;
            out.flush();
            long requiredSize = expectedSize >= 0 ? expectedSize : (src.sizeKnown ? src.size : -1);
            if (requiredSize >= 0 && copied != requiredSize) {
                sImportError = "source length mismatch at " + rel + " (expected " + requiredSize
                        + " bytes, copied " + copied + ")";
                return false;
            }
            success = true;
            return true;
        } catch (Exception e) {
            sImportError = "copy failed at " + rel + ": " + e.getMessage() + " (out of space?)";
            return false;
        } finally {
            if (!success && dest.isFile()) dest.delete();
        }
    }

    private static long be32(byte[] b, int off) {
        return ((long)(b[off] & 0xff) << 24) | ((long)(b[off + 1] & 0xff) << 16)
                | ((long)(b[off + 2] & 0xff) << 8) | (long)(b[off + 3] & 0xff);
    }

    private static class FstFile {
        final String path;
        final long size;

        FstFile(String path, long size) {
            this.path = path;
            this.size = size;
        }
    }

    private static ArrayList<FstFile> validateFst(byte[] fst) throws IOException {
        if (fst == null || fst.length < 12 || be32(fst, 0) != 0x01000000L) {
            throw new IOException("fst.bin is too small or its root is not the canonical directory entry");
        }
        if (fst.length > MAX_FST_BYTES) throw new IOException("fst.bin exceeds 8 MiB");
        if (be32(fst, 4) != 0) throw new IOException("fst.bin root parent index is nonzero");
        long countLong = be32(fst, 8);
        if (countLong <= 0 || countLong > MAX_FST_ENTRIES || countLong * 12L > fst.length) {
            throw new IOException("fst.bin entry count is outside the file");
        }
        int count = (int)countLong;
        int stringsAt = count * 12;
        /* Retail GP6E01 starts its string table with "CVS" and its first
         * child uses name offset 0. The root name is implicit: word0 must be
         * canonical above, but fst[stringsAt] must not be required to be NUL. */
        int[] stackIndex = new int[256];
        int[] stackEnd = new int[256];
        String[] stackPath = new String[256];
        ArrayList<FstFile> files = new ArrayList<>();
        HashSet<String> hostPaths = new HashSet<>();
        int depth = 1;
        stackIndex[0] = 0; stackEnd[0] = count; stackPath[0] = "";
        for (int i = 1; i < count; ++i) {
            while (depth > 0 && i >= stackEnd[depth - 1]) --depth;
            if (depth == 0) throw new IOException("fst.bin entry lies outside the root");
            int off = i * 12;
            long word0 = be32(fst, off);
            long type = word0 >>> 24;
            if (type > 1) throw new IOException("fst.bin entry has invalid type at entry " + i);
            int nameOff = (int)(word0 & 0x00ffffffL);
            int nameAt = stringsAt + nameOff;
            if (nameOff < 0 || nameAt < stringsAt || nameAt >= fst.length) {
                throw new IOException("fst.bin name offset is out of range at entry " + i);
            }
            int nul = nameAt;
            while (nul < fst.length && fst[nul] != 0) ++nul;
            if (nul == fst.length || nul == nameAt) {
                throw new IOException("fst.bin name is empty or unterminated at entry " + i);
            }
            String name = new String(fst, nameAt, nul - nameAt, "ISO-8859-1");
            if (!safeDisplayName(name)) {
                throw new IOException("unsafe fst.bin filename: " + name);
            }
            String full = stackPath[depth - 1].isEmpty() ? name : stackPath[depth - 1] + "/" + name;
            if (!safeRelPath(full)) throw new IOException("unsafe fst.bin path: " + full);
            if (full.length() >= 1024) throw new IOException("fst.bin path is too long at entry " + i);
            if (!hostPaths.add(full.toUpperCase(Locale.ROOT))) {
                throw new IOException("fst.bin contains case-colliding host paths: " + full);
            }
            if (type == 1) {
                long parent = be32(fst, off + 4);
                long end = be32(fst, off + 8);
                if (parent != stackIndex[depth - 1] || end <= i || end > stackEnd[depth - 1]
                        || depth >= stackIndex.length) {
                    throw new IOException("fst.bin directory hierarchy is invalid at entry " + i);
                }
                stackIndex[depth] = i;
                stackEnd[depth] = (int)end;
                stackPath[depth] = full;
                ++depth;
            } else {
                long position = be32(fst, off + 4);
                long fileSize = be32(fst, off + 8);
                if (position + fileSize > MAX_DISC_BYTES) {
                    throw new IOException("fst.bin file exceeds the GameCube disc range at entry " + i);
                }
                files.add(new FstFile(full, fileSize));
            }
        }
        return files;
    }

    private byte[] readDocBytes(Uri treeUri, DocEntry src, int maxBytes) throws IOException {
        Uri uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, src.documentId);
        try (InputStream in = resolver.openInputStream(uri);
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            if (in == null) throw new IOException("could not open " + src.name);
            byte[] buf = new byte[64 * 1024];
            int zeroReads = 0;
            int got;
            while ((got = in.read(buf)) != -1) {
                if (got == 0) {
                    if (++zeroReads > 8) throw new IOException(src.name + " made no read progress");
                    continue;
                }
                zeroReads = 0;
                if (sImportCancel) throw new IOException("folder import cancelled");
                if (out.size() + got > maxBytes) throw new IOException(src.name + " is implausibly large");
                out.write(buf, 0, got);
            }
            byte[] data = out.toByteArray();
            if (src.sizeKnown && data.length != src.size) {
                throw new IOException(src.name + " ended early");
            }
            return data;
        }
    }

    private static byte[] readFileBytes(File file, int maxBytes) throws IOException {
        try (InputStream in = new FileInputStream(file); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[64 * 1024];
            int got;
            while ((got = in.read(buf)) != -1) {
                if (got == 0) continue;
                if (out.size() + got > maxBytes) throw new IOException(file + " is implausibly large");
                out.write(buf, 0, got);
            }
            return out.toByteArray();
        }
    }

    private static void validateDiscRoot(File root) throws IOException {
        byte[] boot = readFileBytes(new File(root, "sys/boot.bin"), BOOT_BYTES);
        if (boot.length != BOOT_BYTES ||
                !new String(boot, 0, 6, "US-ASCII").equals("GP6E01")) {
            throw new IOException("sys/boot.bin must be exactly 0x440 bytes and identify GP6E01");
        }
        ArrayList<FstFile> manifest = validateFst(
                readFileBytes(new File(root, "sys/fst.bin"), MAX_FST_BYTES));
        int found = 0;
        long wantedBytes = 0;
        for (FstFile entry : manifest) {
            if (!wantedFile(entry.path)) continue;
            if (entry.size > MAX_WANTED_BYTES - wantedBytes) {
                throw new IOException("wanted FST manifest exceeds 1.5 GiB");
            }
            wantedBytes += entry.size;
            File file = safeChild(new File(root, "files"), entry.path);
            if (!file.isFile() || file.length() != entry.size) {
                throw new IOException("missing/truncated FST file: " + entry.path
                        + " (expected " + entry.size + " bytes)");
            }
            if (entry.size > 0) {
                if (entry.path.equals("opening.bnr")) found |= 1 << 0;
                if (entry.path.equals("sound/MP6_SND.msm")) found |= 1 << 1;
                if (entry.path.equals("sound/MP6_Str.pdt")) found |= 1 << 2;
                if (entry.path.startsWith("data/")) found |= 1 << 3;
                if (entry.path.startsWith("mess/")) found |= 1 << 4;
                if (entry.path.startsWith("mic/")) found |= 1 << 5;
            }
        }
        if (found != 0x3f) {
            throw new IOException("incomplete FST/runtime tree (need opening.bnr, both sound banks, data, mess, and mic)");
        }
    }

    private static boolean validDiscRoot(File root) {
        if (!root.isDirectory()) return false;
        try {
            validateDiscRoot(root);
            return true;
        } catch (IOException ignored) {
            return false;
        }
    }

    private static boolean replaceViaQuarantine(File candidate, File dest, File quarantine) {
        if (quarantine.exists() && !deleteTree(quarantine)) return false;
        if (!dest.renameTo(quarantine)) return false;
        if (candidate.renameTo(dest)) {
            deleteTree(quarantine);
            return true;
        }
        /* Best-effort rollback. If this rename itself is interrupted/fails,
         * the next recovery recognizes the quarantine and restores it. */
        quarantine.renameTo(dest);
        return false;
    }

    private static void recoverTree(File dest) {
        File incoming = new File(dest.getPath() + ".incoming");
        File previous = new File(dest.getPath() + ".previous");
        File quarantine = new File(dest.getPath() + ".recovery");
        boolean destValid = validDiscRoot(dest);
        boolean previousValid = validDiscRoot(previous);
        boolean incomingValid = new File(incoming, "sys/.mp6-content-complete").isFile()
                && validDiscRoot(incoming);

        if (destValid) {
            deleteTree(previous);
            deleteTree(incoming);
            deleteTree(quarantine);
            return;
        }

        if (dest.exists()) {
            if (previousValid && replaceViaQuarantine(previous, dest, quarantine)) {
                deleteTree(incoming);
                return;
            }
            if (incomingValid && !previousValid &&
                    replaceViaQuarantine(incoming, dest, quarantine)) {
                new File(dest, "sys/.mp6-content-complete").delete();
                deleteTree(previous);
                return;
            }
            /* With no proven replacement, preserve the pre-existing tree and
             * its backup. Only an uncommitted incoming tree is disposable. */
            if (!incomingValid) deleteTree(incoming);
            return;
        }

        /* Finish or roll back a recovery interrupted after dest was moved out
         * of the way but before a validated replacement became active. */
        if (quarantine.exists()) {
            File candidate = previousValid ? previous : (incomingValid ? incoming : null);
            if (candidate != null && candidate.renameTo(dest)) {
                if (candidate == incoming) {
                    new File(dest, "sys/.mp6-content-complete").delete();
                }
                deleteTree(quarantine);
                if (candidate != previous) deleteTree(previous);
                if (candidate != incoming) deleteTree(incoming);
                return;
            }
            quarantine.renameTo(dest);
            return;
        }

        if (previousValid && previous.renameTo(dest)) {
            deleteTree(incoming);
            return;
        }
        if (incomingValid && incoming.renameTo(dest)) {
            new File(dest, "sys/.mp6-content-complete").delete();
            deleteTree(previous);
            return;
        }
        /* Invalid backups are evidence, not bootable content. Preserve them
         * under their sibling names for diagnostics/retry. */
        if (!incomingValid) deleteTree(incoming);
    }

    private static void cleanupFailedIncoming(File incoming, File dest) {
        if (!incoming.exists()) return;
        File previous = new File(dest.getPath() + ".previous");
        File quarantine = new File(dest.getPath() + ".recovery");
        if (validDiscRoot(incoming) && !validDiscRoot(dest)
                && !validDiscRoot(previous) && !validDiscRoot(quarantine)) {
            // Keep the only complete copy available for recovery on the next launch.
            return;
        }
        // The next attempt checks for and removes any leftover staging files.
        deleteTree(incoming);
    }

    private static void publishTree(File incoming, File dest) throws IOException {
        validateDiscRoot(incoming);
        File marker = new File(incoming, "sys/.mp6-content-complete");
        try (FileOutputStream out = new FileOutputStream(marker)) {
            out.write("MP6-CONTENT-1\n".getBytes("US-ASCII"));
            out.getFD().sync();
        }
        File previous = new File(dest.getPath() + ".previous");
        if (!deleteTree(previous)) throw new IOException("could not remove stale content backup");
        boolean hadDest = dest.exists();
        if (hadDest && !dest.renameTo(previous)) throw new IOException("could not preserve existing content");
        if (!incoming.renameTo(dest)) {
            if (hadDest) previous.renameTo(dest);
            throw new IOException("could not publish imported content");
        }
        new File(dest, "sys/.mp6-content-complete").delete();
        deleteTree(previous);
    }

    private static void writeMetadata(File incoming, String path, byte[] bytes) throws IOException {
        sImportCurrent = path;
        File output = safeChild(incoming, path);
        File parent = output.getParentFile();
        if (parent == null || (!parent.isDirectory() && !parent.mkdirs())) {
            throw new IOException("could not create the system directory");
        }
        try (OutputStream stream = new FileOutputStream(output)) {
            stream.write(bytes);
        }
        sImportBytesDone += bytes.length;
        sImportFilesDone++;
    }

    private byte[] readVisuals(Uri tree, ArrayList<DocEntry> files, ArrayList<DocEntry> system) throws IOException {
        DocEntry cached = findChild(system, Mp6DiscVisuals.FILE);
        if (cached != null && !cached.isDirectory()) {
            byte[] bytes = readDocBytes(tree, cached, Mp6DiscVisuals.SIZE);
            if (bytes.length == Mp6DiscVisuals.SIZE) return bytes;
        }
        DocEntry dol = findChild(system, "main.dol");
        DocEntry dll = findChild(files, "dll");
        DocEntry rel = dll != null && dll.isDirectory()
                ? findChild(listChildren(tree, dll.documentId), "bootDll.rel") : null;
        if (dol == null || dol.isDirectory() || rel == null || rel.isDirectory()) {
            throw new IOException("Link the full disc folder with sys/main.dol and files/dll/bootDll.rel.");
        }
        return Mp6DiscVisuals.pack(readDocBytes(tree, dol, 8 * 1024 * 1024),
                                   readDocBytes(tree, rel, 1024 * 1024));
    }

    private void runTreeImport(Uri treeUri, String destRoot) {
        File incoming = new File(destRoot + ".incoming");
        try {
            String rootDocId = DocumentsContract.getTreeDocumentId(treeUri);

            // Locate the disc root: the picked folder itself, GP6E01/ inside
            // it, or a Dolphin-style DATA/ child (content_import.cpp mirror).
            ArrayList<DocEntry> root = listChildren(treeUri, rootDocId);
            DocEntry filesDir = null;
            DocEntry fstBin = null;
            DocEntry bootBin = null;
            ArrayList<DocEntry> systemFiles = null;
            for (String candidate : new String[] { "", "GP6E01", "DATA" }) {
                ArrayList<DocEntry> entries = root;
                if (!candidate.isEmpty()) {
                    DocEntry nested = findChild(root, candidate);
                    if (nested == null || !nested.isDirectory()) continue;
                    entries = listChildren(treeUri, nested.documentId);
                }
                DocEntry sys = findChild(entries, "sys");
                DocEntry files = findChild(entries, "files");
                if (sys == null || !sys.isDirectory() || files == null || !files.isDirectory()) continue;
                systemFiles = listChildren(treeUri, sys.documentId);
                fstBin = findChild(systemFiles, "fst.bin");
                if (fstBin == null) continue;
                bootBin = findChild(systemFiles, "boot.bin");
                filesDir = files;
                break;
            }
            if (filesDir == null) {
                sImportError = "the selected folder doesn't look like an extracted GameCube disc "
                        + "(need sys/fst.bin + files/ inside it, or a GP6E01 folder containing them)";
                sImportState = IMPORT_FAILED;
                return;
            }

            // Game-ID validation from boot.bin (offset 0, 6 bytes). GP6E01 =
            // Mario Party 6 (USA); region siblings get a precise message.
            if (bootBin == null) {
                throw new IOException("the selected folder is missing sys/boot.bin; GP6E01 cannot be verified");
            }
            byte[] bootBytes = readDocBytes(treeUri, bootBin, BOOT_BYTES);
            if (bootBytes.length != BOOT_BYTES) {
                throw new IOException("sys/boot.bin must be exactly 0x440 bytes");
            }
            String gameId = new String(bootBytes, 0, 6, "US-ASCII");
            if (!gameId.equals("GP6E01")) {
                sImportError = gameId.startsWith("GP6")
                        ? "wrong region: this disc is " + gameId
                                + " -- the port needs the USA release (GP6E01)"
                        : "not Mario Party 6: game ID " + gameId
                                + " (need GP6E01, Mario Party 6 USA)";
                sImportState = IMPORT_FAILED;
                return;
            }
            byte[] fstBytes = readDocBytes(treeUri, fstBin, MAX_FST_BYTES);
            ArrayList<FstFile> manifest = validateFst(fstBytes);
            ArrayList<DocEntry> entries = listChildren(treeUri, filesDir.documentId);
            byte[] visuals = readVisuals(treeUri, entries, systemFiles);

            ArrayList<WantedDoc> provided = new ArrayList<>();
            collectWanted(treeUri, filesDir.documentId, "", provided,
                    new HashSet<String>(), new int[] { 0 }, 0, entries);
            if (sImportCancel) {
                sImportState = IMPORT_CANCELLED;
                return;
            }
            if (provided.isEmpty()) {
                sImportError = "no Mario Party 6 files found under files/ in the selected folder";
                sImportState = IMPORT_FAILED;
                return;
            }
            HashMap<String, WantedDoc> byPath = new HashMap<>();
            for (WantedDoc w : provided) {
                if (byPath.put(w.rel, w) != null) {
                    throw new IOException("the provider returned the same path more than once: " + w.rel);
                }
            }
            ArrayList<WantedDoc> wanted = new ArrayList<>();
            int found = 0;
            long wantedBytes = 0;
            for (FstFile fstFile : manifest) {
                if (!wantedFile(fstFile.path)) continue;
                if (fstFile.size > MAX_WANTED_BYTES - wantedBytes) {
                    throw new IOException("wanted FST manifest exceeds 1.5 GiB");
                }
                wantedBytes += fstFile.size;
                WantedDoc source = byPath.remove(fstFile.path);
                if (source == null) throw new IOException("missing file required by fst.bin: " + fstFile.path);
                if (source.entry.sizeKnown && source.entry.size != fstFile.size) {
                    throw new IOException("provider size disagrees with fst.bin for " + fstFile.path
                            + " (expected " + fstFile.size + ", found " + source.entry.size + ")");
                }
                wanted.add(new WantedDoc(source.entry, source.rel, fstFile.size));
                if (fstFile.size > 0) {
                    if (fstFile.path.equals("opening.bnr")) found |= 1 << 0;
                    if (fstFile.path.equals("sound/MP6_SND.msm")) found |= 1 << 1;
                    if (fstFile.path.equals("sound/MP6_Str.pdt")) found |= 1 << 2;
                    if (fstFile.path.startsWith("data/")) found |= 1 << 3;
                    if (fstFile.path.startsWith("mess/")) found |= 1 << 4;
                    if (fstFile.path.startsWith("mic/")) found |= 1 << 5;
                }
            }
            if (!byPath.isEmpty()) {
                throw new IOException("selected folder contains wanted files not present in fst.bin: "
                        + byPath.keySet().iterator().next());
            }
            if (found != 0x3f) {
                throw new IOException("the selected folder is incomplete (need opening.bnr, both sound banks, data, mess, and mic)");
            }

            long total = fstBytes.length + bootBytes.length + visuals.length + wantedBytes;
            sImportBytesTotal = total;
            sImportFilesTotal = wanted.size() + 3;

            File dest = new File(destRoot);
            recoverTree(dest);
            File previous = new File(destRoot + ".previous");
            File quarantine = new File(destRoot + ".recovery");
            if (validDiscRoot(incoming) || validDiscRoot(previous)
                    || validDiscRoot(quarantine)) {
                throw new IOException("could not resolve an existing valid transactional content tree near "
                        + dest);
            }
            if (!deleteTree(incoming) || !incoming.mkdirs()) {
                throw new IOException("could not prepare transactional import directory " + incoming);
            }
            // Files are copied serially. Keep one scratch buffer for the entire installation.
            byte[] buffer = new byte[1024 * 1024];
            for (WantedDoc w : wanted) {
                if (sImportCancel) {
                    cleanupFailedIncoming(incoming, dest);
                    sImportState = IMPORT_CANCELLED;
                    return;
                }
                File output = safeChild(incoming, "files/" + w.rel);
                if (!copyDoc(treeUri, w.entry, output, w.rel, w.expectedSize, buffer)) {
                    cleanupFailedIncoming(incoming, dest);
                    sImportState = sImportCancel ? IMPORT_CANCELLED : IMPORT_FAILED;
                    return;
                }
                sImportFilesDone++;
            }

            // sys/ last, fst.bin very last (the torn-import contract).
            if (sImportCancel) {
                cleanupFailedIncoming(incoming, dest);
                sImportState = IMPORT_CANCELLED;
                return;
            }
            // Publish exactly the metadata we already read and validated, even if
            // the provider changes after the initial scan.
            writeMetadata(incoming, "sys/" + Mp6DiscVisuals.FILE, visuals);
            if (!sImportCancel) writeMetadata(incoming, "sys/boot.bin", bootBytes);
            if (!sImportCancel) writeMetadata(incoming, "sys/fst.bin", fstBytes);
            if (sImportCancel) {
                cleanupFailedIncoming(incoming, dest);
                sImportState = IMPORT_CANCELLED;
                return;
            }
            publishTree(incoming, dest);
            sImportState = IMPORT_DONE;
        } catch (Exception e) {
            cleanupFailedIncoming(incoming, new File(destRoot));
            sImportError = "folder import failed: " + e;
            sImportState = sImportCancel ? IMPORT_CANCELLED : IMPORT_FAILED;
        }
    }
}
