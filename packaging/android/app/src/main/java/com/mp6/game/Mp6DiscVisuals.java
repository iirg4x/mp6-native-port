package com.mp6.game;

import java.io.IOException;

/** The five contiguous spans in include/mp6_disc_art.def, in import order. */
final class Mp6DiscVisuals {
    static final String FILE = "visuals-v1.bin";
    static final int SIZE = 119528;

    private Mp6DiscVisuals() {}

    static byte[] pack(byte[] dol, byte[] rel) throws IOException {
        byte[] output = new byte[SIZE];
        int pos = 0;
        pos = copy(dol, 2202624, 8192, output, pos);
        pos = copy(dol, 2213088, 44992, output, pos);
        pos = copy(dol, 2260359, 2048, output, pos);
        pos = copy(dol, 2292752, 29976, output, pos);
        pos = copy(rel, 36608, 34320, output, pos);
        if (pos != SIZE) throw new IOException("unexpected graphics layout");
        return output;
    }

    private static int copy(byte[] src, int offset, int length, byte[] dest, int pos) throws IOException {
        if (src.length < offset + length) throw new IOException("incomplete graphics in the selected folder");
        int i = offset;
        while (i < offset + length && src[i] == 0) i++;
        if (i == offset + length) throw new IOException("missing graphics in the selected folder");
        System.arraycopy(src, offset, dest, pos, length);
        return pos + length;
    }
}
