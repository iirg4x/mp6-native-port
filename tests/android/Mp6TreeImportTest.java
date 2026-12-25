package com.mp6.game;

import java.io.*;
import java.nio.ByteBuffer;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.*;

import static java.nio.charset.StandardCharsets.US_ASCII;

// In-memory DocumentsProvider. The worker and its transactional storage are real.
final class Uri {
    final String id;
    private Uri(String id) { this.id = id; }
    static Uri parse(String id) { return new Uri(id); }
}

final class DocumentsContract {
    static final class Document {
        static final String MIME_TYPE_DIR = "folder";
        static final String COLUMN_DOCUMENT_ID = "id", COLUMN_DISPLAY_NAME = "name";
        static final String COLUMN_MIME_TYPE = "mime", COLUMN_SIZE = "size";
    }
    static String getTreeDocumentId(Uri root) { return root.id; }
    static Uri buildChildDocumentsUriUsingTree(Uri root, String id) { return Uri.parse(id); }
    static Uri buildDocumentUriUsingTree(Uri root, String id) { return Uri.parse(id); }
}

final class Cursor {
    final List<String[]> rows = new ArrayList<>();
    int index = -1;
    boolean moveToNext() { return ++index < rows.size(); }
    String getString(int field) { return rows.get(index)[field]; }
    boolean isNull(int field) { return getString(field) == null; }
    long getLong(int field) { return Long.parseLong(getString(field)); }
    void close() {}
}

final class ContentResolver {
    final Map<String, byte[]> files = new LinkedHashMap<>();
    final Set<String> queries = new HashSet<>(), opened = new HashSet<>();
    final CountDownLatch copying = new CountDownLatch(1), allowRead = new CountDownLatch(1);
    final String folder;
    boolean pause, shortRead, duplicate;
    byte[] copyBuffer;

    ContentResolver(String folder, int value) throws IOException {
        this.folder = folder;
        byte[] boot = new byte[0x440];
        System.arraycopy("GP6E01".getBytes(US_ASCII), 0, boot, 0, 6);
        files.put(folder + "/sys/boot.bin", boot);
        byte[] dol = new byte[2416640], rel = new byte[94772];
        Arrays.fill(dol, (byte)value);
        Arrays.fill(rel, (byte)(value + 1));
        files.put(folder + "/sys/main.dol", dol);
        files.put(folder + "/files/dll/bootDll.rel", rel);
        // A small, valid FST with all six required classes of file.
        String[] paths = {"", "opening.bnr", "sound", "sound/MP6_SND.msm", "sound/MP6_Str.pdt",
                          "data", "data/item", "mess", "mess/item", "mic", "mic/item",
                          "movie", "movie/dummy"};
        int[] ends = {13, 0, 5, 0, 0, 7, 0, 9, 0, 11, 0, 13, 0};
        ByteBuffer fst = ByteBuffer.allocate(512);
        int initial = paths.length * 12;
        fst.position(initial);
        for (int i = 0; i < paths.length; i++) {
            String name = paths[i].substring(paths[i].lastIndexOf('/') + 1);
            int offset = fst.position() - initial;
            if (i > 0) fst.put(name.getBytes(US_ASCII)).put((byte) 0);
            fst.putInt(i * 12, offset | (ends[i] > 0 ? 0x01000000 : 0));
            fst.putInt(i * 12 + 4, ends[i] > 0 ? 0 : 0x1000 + i);
            fst.putInt(i * 12 + 8, ends[i] > 0 ? ends[i] : 1);
            // A folder import must work when the optional placeholder is absent.
            if (ends[i] == 0 && !paths[i].equals("movie/dummy")) {
                files.put(folder + "/files/" + paths[i], new byte[]{(byte) value});
            }
        }
        files.put(folder + "/sys/fst.bin", Arrays.copyOf(fst.array(), fst.position()));
    }

    Cursor query(Uri uri, String[] columns, String selection, String[] args, String order) {
        if (!queries.add(uri.id)) throw new IllegalStateException("queried twice " + uri.id);
        Cursor cursor = new Cursor();
        String prefix = uri.id + "/";
        Set<String> seen = new HashSet<>();
        for (Map.Entry<String, byte[]> entry : files.entrySet()) {
            if (!entry.getKey().startsWith(prefix)) continue;
            String path = entry.getKey().substring(prefix.length());
            int slash = path.indexOf('/');
            String name = slash < 0 ? path : path.substring(0, slash);
            if (!seen.add(name)) continue;
            String type = slash < 0 ? "file" : DocumentsContract.Document.MIME_TYPE_DIR;
            String size = slash < 0 ? Integer.toString(entry.getValue().length) : null;
            cursor.rows.add(new String[]{prefix + name, name, type, size});
        }
        if (duplicate && uri.id.equals(folder)) {
            cursor.rows.add(new String[]{"different", "SyS", "folder", null});
        }
        return cursor;
    }

    InputStream openInputStream(Uri uri) throws IOException {
        if (!opened.add(uri.id)) throw new IOException("opened twice " + uri.id);
        byte[] data = files.get(uri.id);
        if (uri.id.contains("/sys/") || uri.id.contains("/dll/")) return new ByteArrayInputStream(data);
        if (shortRead && uri.id.endsWith("mic/item")) return new ByteArrayInputStream(new byte[0]);
        return new ByteArrayInputStream(data) {
            @Override public int read(byte[] buffer) throws IOException {
                if (copyBuffer == null) copyBuffer = buffer;
                if (copyBuffer != buffer) throw new IOException("new buffer for each file");
                copying.countDown();
                if (pause) {
                    try {
                        if (!allowRead.await(10, TimeUnit.SECONDS)) throw new IOException("test timeout");
                    } catch (InterruptedException e) {
                        throw new IOException(e);
                    }
                }
                return super.read(buffer);
            }
        };
    }
}

public final class Mp6TreeImportTest {
    static final int RUNNING = 1, DONE = 2, FAILED = 3, CANCELLED = 4;

    static void finish(int state, Path destination) throws Exception {
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10);
        while (Mp6TreeImport.progress()[0] == RUNNING && System.nanoTime() < deadline) Thread.sleep(1);
        long[] status = Mp6TreeImport.progress();
        assert status[0] == state : Arrays.toString(status) + " " + Mp6TreeImport.error();
        assert !Files.exists(Paths.get(destination + ".incoming"));
        assert !Files.exists(Paths.get(destination + ".previous"));
        if (state == DONE) {
            assert status[1] == status[2] && status[3] == 9 && status[4] == 9;
            assert Mp6TreeImport.error().isEmpty();
            assert Mp6TreeImport.currentFile().equals("sys/fst.bin");
        }
    }

    static void checkInstalled(Path destination, int value) throws Exception {
        for (String path : new String[]{"opening.bnr", "sound/MP6_SND.msm", "sound/MP6_Str.pdt",
                                         "data/item", "mess/item", "mic/item"}) {
            assert Arrays.equals(new byte[]{(byte) value}, Files.readAllBytes(destination.resolve("files/" + path)));
        }
        byte[] visuals = Files.readAllBytes(destination.resolve("sys/" + Mp6DiscVisuals.FILE));
        assert visuals.length == 119528 && visuals[85207] == value && visuals[85208] == value + 1;
        assert !Files.exists(destination.resolve("sys/main.dol"));
        assert !Files.exists(destination.resolve("files/dll/bootDll.rel"));
        assert !Files.exists(destination.resolve("sys/.mp6-content-complete"));
    }

    public static void main(String[] args) throws Exception {
        Path dest = Paths.get(args[0]);
        ContentResolver first = new ContentResolver("root/GP6E01", 42);
        assert Mp6TreeImport.start(first, "root", dest.toString());
        finish(DONE, dest);
        checkInstalled(dest, 42);
        assert first.opened.equals(first.files.keySet());
        assert Arrays.equals(first.files.get("root/GP6E01/sys/fst.bin"), Files.readAllBytes(dest.resolve("sys/fst.bin")));

        ContentResolver stalled = new ContentResolver("root", 77);
        stalled.pause = true;
        assert Mp6TreeImport.start(stalled, "root", dest.toString());
        try {
            assert stalled.copying.await(10, TimeUnit.SECONDS);
            assert !Mp6TreeImport.start(first, "root", dest.toString());
            Mp6TreeImport.cancel();
        } finally {
            stalled.allowRead.countDown();
        }
        finish(CANCELLED, dest);
        checkInstalled(dest, 42);

        ContentResolver torn = new ContentResolver("root/DATA", 77);
        torn.shortRead = true;
        assert Mp6TreeImport.start(torn, "root", dest.toString());
        finish(FAILED, dest);
        assert Mp6TreeImport.error().contains("length mismatch") : Mp6TreeImport.error();
        checkInstalled(dest, 42);

        ContentResolver ambiguous = new ContentResolver("root", 77);
        ambiguous.duplicate = true;
        assert Mp6TreeImport.start(ambiguous, "root", dest.toString());
        finish(FAILED, dest);
        assert Mp6TreeImport.error().contains("case-colliding");
        checkInstalled(dest, 42);

        ContentResolver partial = new ContentResolver("root", 55);
        partial.files.put("root/sys/main.dol", new byte[32]);
        assert Mp6TreeImport.start(partial, "root", dest.toString());
        finish(FAILED, dest);
        checkInstalled(dest, 42);

        ContentResolver empty = new ContentResolver("root", 55);
        empty.files.put("root/sys/main.dol", new byte[2416640]);
        assert Mp6TreeImport.start(empty, "root", dest.toString());
        finish(FAILED, dest);
        checkInstalled(dest, 42);

        ContentResolver replacement = new ContentResolver("root", 99);
        assert Mp6TreeImport.start(replacement, "root", dest.toString());
        finish(DONE, dest);
        checkInstalled(dest, 99);
    }
}
