package com.isacell.c201real;

import java.io.*;
import java.util.*;

/**
 * Turns the three original Nokia files (rm721__11.40.mcusw, .ppm_*, .image_*) into the flash.bin and
 * c_drive.img the emulator reads. Same steps as Taurus' tools/mcusw.py (extract, merge) and tools/cnt_image.py.
 */
final class Firmware {
    private static final class Block {
        long data, addr; int len; String variant;   // variant: null for plain blocks
    }

    private static int u32(byte[] b, int o) {
        return (b[o] & 255) << 24 | (b[o + 1] & 255) << 16 | (b[o + 2] & 255) << 8 | (b[o + 3] & 255);
    }

    private static List<Block> blocks(RandomAccessFile f) throws IOException {
        byte[] head = new byte[5];
        f.readFully(head);
        if ((head[0] & 255) != 0xB2) throw new IOException("no es un archivo de firmware BB5");
        long o = 5 + u32(head, 1);
        List<Block> out = new ArrayList<>();
        byte[] h = new byte[4], sub = new byte[255];
        while (o < f.length()) {
            f.seek(o);
            f.readFully(h);
            if (h[1] != 1) throw new IOException("archivo dañado o de un formato distinto");
            int n = h[3] & 255;
            f.readFully(sub, 0, n);
            Block b = new Block();
            int at = 6;
            if (n >= 45) {
                b.variant = "" + u32(sub, 0);
                at = 37;
            } else if ((h[2] & 255) == 0x30 && n == 21) {
                at = 13;                                    // content image
            }
            b.len = u32(sub, at);
            b.addr = u32(sub, at + 4) & 0xFFFFFFFFL;
            b.data = o + 5 + n;
            if (b.len < 0 || b.data + b.len > f.length() || b.addr + b.len > 512L << 20) throw new IOException("archivo dañado");
            out.add(b);
            o = b.data + b.len;
        }
        if (out.isEmpty()) throw new IOException("archivo vacío");
        return out;
    }

    private static void copy(RandomAccessFile in, RandomAccessFile out, Block b, byte[] buf) throws IOException {
        in.seek(b.data);
        out.seek(b.addr);
        for (int left = b.len; left > 0; ) {
            int n = Math.min(left, buf.length);
            in.readFully(buf, 0, n);
            out.write(buf, 0, n);
            left -= n;
        }
    }

    private static void fill(RandomAccessFile out, long from, long to, int value, byte[] buf) throws IOException {
        Arrays.fill(buf, (byte) value);
        out.seek(from);
        for (long left = to - from; left > 0; ) {
            int n = (int) Math.min(left, buf.length);
            out.write(buf, 0, n);
            left -= n;
        }
    }

    static void flash(File mcusw, File ppm, File out) throws IOException {
        byte[] buf = new byte[1 << 16];
        try (RandomAccessFile m = new RandomAccessFile(mcusw, "r"); RandomAccessFile p = new RandomAccessFile(ppm, "r");
             RandomAccessFile o = new RandomAccessFile(out, "rw")) {
            o.setLength(0);
            List<Block> all = blocks(m), use = new ArrayList<>();
            String keep = null;
            for (Block b : all) {
                if (keep == null) keep = b.variant;
                if (b.variant == null || b.variant.equals(keep)) use.add(b);
            }
            long size = 0;
            for (Block b : use) size = Math.max(size, b.addr + b.len);
            fill(o, 0, size, 0xFF, buf);
            for (Block b : use) copy(m, o, b, buf);
            List<Block> pack = blocks(p);                 // language pack: text, fonts, themes
            long end = size;
            for (Block b : pack) end = Math.max(end, b.addr + b.len);
            if (end > size) fill(o, size, end, 0xFF, buf);
            for (Block b : pack) copy(p, o, b, buf);
        }
    }

    static void cDrive(File image, File out) throws IOException {
        byte[] buf = new byte[1 << 16];
        try (RandomAccessFile m = new RandomAccessFile(image, "r"); RandomAccessFile o = new RandomAccessFile(out, "rw")) {
            o.setLength(0);
            List<Block> all = blocks(m);
            byte[] boot = new byte[36];
            m.seek(all.get(0).data);
            m.readFully(boot);
            long total = ((boot[32] & 255) | (boot[33] & 255) << 8 | (boot[34] & 255) << 16 | (long) (boot[35] & 255) << 24)
                    * ((boot[11] & 255) | (boot[12] & 255) << 8);
            for (Block b : all) total = Math.max(total, b.addr + b.len);
            if (total > 512L << 20) throw new IOException("imagen de contenido no reconocida");
            o.setLength(total);                             // unwritten parts read as zero
            for (Block b : all) copy(m, o, b, buf);
        }
    }
}
