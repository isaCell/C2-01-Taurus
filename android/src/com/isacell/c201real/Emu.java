package com.isacell.c201real;

import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.BatteryManager;
import android.graphics.Bitmap;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;

import java.io.*;
import java.util.*;
import java.util.concurrent.*;

/** Runs the emulator (a native program shipped as libtaurus.so) and talks to it over its stdin/stdout. */
final class Emu {
    interface Screen {
        void frame(int[] argb);
        void progress(int percent);
        void light(boolean on);
        void stopped(String why);
        void camera(boolean on);
        void layer(int[] argb);      // the phone's menus, transparent where the camera picture goes
        void capture();              // "Capture" was pressed
    }

    private final Context ctx;
    private final Screen screen;
    private final File dir;
    private Process proc;
    private OutputStream cmd;
    private Thread reader;
    private final ExecutorService writer = Executors.newSingleThreadExecutor();
    private final LinkedBlockingQueue<byte[]> sound = new LinkedBlockingQueue<>(40);
    private AudioTrack track;
    private volatile boolean alive;

    Emu(Context ctx, Screen screen) {
        this.ctx = ctx;
        this.screen = screen;
        dir = ctx.getFilesDir();
        startAudio();
    }

    File stateDir() { return new File(dir, "state"); }

    /** Copies the firmware files out of the APK the first time. */
    private File unpack(String name) throws IOException {
        File out = new File(dir, name);
        if (out.exists()) return out;
        File tmp = new File(dir, name + ".tmp");
        try (InputStream in = ctx.getAssets().open(name); OutputStream o = new FileOutputStream(tmp)) {
            byte[] b = new byte[1 << 20];
            for (int n; (n = in.read(b)) > 0; ) o.write(b, 0, n);
        }
        if (!tmp.renameTo(out)) throw new IOException("no se pudo guardar " + name);
        return out;
    }

    /** True when the firmware files are already on the phone, or inside the APK. */
    boolean hasFirmware() {
        try {
            List<String> assets = Arrays.asList(ctx.getAssets().list(""));
            for (String n : new String[]{"flash.bin", "c_drive.img"})
                if (!new File(dir, n).exists() && !assets.contains(n)) return false;
            return true;
        } catch (IOException e) { return false; }
    }

    /** Must not be called on the UI thread (the first start copies 120 MB). */
    synchronized void start() {
        if (proc != null || !hasFirmware()) return;
        try {
            File flash = unpack("flash.bin");
            File cdrive = unpack("c_drive.img");
            String exe = ctx.getApplicationInfo().nativeLibraryDir + "/libtaurus.so";
            ProcessBuilder pb = new ProcessBuilder(exe, "--flash", flash.getPath(), "--pipe", "--state", stateDir().getPath(),
                    "--log", "boot", "--press", "r7@25+0.3", "--press", "r7@45+0.3", "--press", "r7@90+0.3");
            Map<String, String> env = pb.environment();
            env.put("TAURUS_CDRIVE", cdrive.getPath());
            env.put("TAURUS_NOX3", "1");
            env.put("TAURUS_ROUTE7C", "1");
            env.put("TAURUS_HWCH", "");
            env.put("TAURUS_RET", "f055598e=2");
            env.put("TAURUS_GPU2D", "1");
            pb.directory(dir);
            proc = pb.start();
            cmd = proc.getOutputStream();
            log(proc.getErrorStream());
            alive = true;
            final Process p = proc;
            reader = new Thread(() -> read(p), "emu-read");
            reader.start();
            battery(ctx.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED)));
        } catch (IOException e) {
            screen.stopped(e.getMessage());
        }
    }

    /** Keeps the start and the last part of what the emulator prints, so the file cannot grow without end. */
    private void log(InputStream err) {
        new Thread(() -> {
            File f = new File(dir, "emu.log");
            try (BufferedReader r = new BufferedReader(new InputStreamReader(err))) {
                PrintStream o = new PrintStream(new FileOutputStream(f));
                long n = 0;
                for (String l; (l = r.readLine()) != null; ) {
                    if ((n += l.length()) > 500_000) { o.close(); o = new PrintStream(new FileOutputStream(f)); n = 0; }
                    o.println(l);
                    o.flush();
                }
                o.close();
            } catch (IOException ignored) { }
        }, "emu-log").start();
    }

    private void read(Process p) {
        int[] argb = new int[240 * 320];
        try (DataInputStream in = new DataInputStream(new BufferedInputStream(p.getInputStream(), 1 << 16))) {
            byte[] buf = new byte[1 << 19];
            for (;;) {
                int type = in.readUnsignedByte();
                int n = Integer.reverseBytes(in.readInt());
                if (n < 0 || n > buf.length) throw new IOException("mensaje dañado");
                in.readFully(buf, 0, n);
                if (type == 'F' && n == argb.length * 4) {
                    for (int i = 0, j = 0; i < argb.length; i++, j += 4)
                        argb[i] = 0xFF000000 | (buf[j + 2] & 255) << 16 | (buf[j + 1] & 255) << 8 | (buf[j] & 255);
                    screen.frame(argb);
                } else if (type == 'C' && n == 1) {
                    screen.camera(buf[0] != 0);
                } else if (type == 'O' && n == argb.length * 4) {
                    for (int i = 0, j = 0; i < argb.length; i++, j += 4)
                        argb[i] = (buf[j + 3] & 255) << 24 | (buf[j + 2] & 255) << 16 | (buf[j + 1] & 255) << 8 | (buf[j] & 255);
                    screen.layer(argb);
                } else if (type == 'P') {
                    screen.capture();
                } else if (type == 'A') {
                    sound.offer(Arrays.copyOf(buf, n));   // full queue: drop rather than lag behind
                } else if (type == 'S') {
                    screen.progress(buf[0]);
                } else if (type == 'L') {
                    screen.light(buf[0] != 0);
                }
            }
        } catch (IOException e) {
            if (alive) {
                int code = -1;
                try { code = p.waitFor(); } catch (InterruptedException ignored) { }
                screen.stopped("El emulador se detuvo (código " + code + ")");
            }
        }
    }

    /** Passes the Pixel's battery level on to the phone. */
    void battery(Intent i) {
        if (i == null) return;
        int level = i.getIntExtra(BatteryManager.EXTRA_LEVEL, -1), max = i.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        if (level >= 0 && max > 0) send("b " + level * 100 / max);
    }

    void send(String line) {
        writer.execute(() -> {
            OutputStream o = cmd;
            if (o == null) return;
            try { o.write((line + "\n").getBytes("UTF-8")); o.flush(); } catch (IOException ignored) { }
        });
    }

    /** Saves and ends the emulator process. Blocks for a moment. */
    synchronized void stop() {
        if (proc == null) return;
        alive = false;
        try {
            cmd.write("q\n".getBytes("UTF-8"));
            cmd.flush();
            cmd.close();
        } catch (IOException ignored) { }
        try {
            final Process p = proc;
            Thread w = new Thread(() -> { try { p.waitFor(); } catch (InterruptedException ignored) { } });
            w.start();
            w.join(5000);
            if (w.isAlive()) p.destroy();
            reader.join(2000);
        } catch (InterruptedException ignored) { }
        proc = null;
        cmd = null;
    }

    private void startAudio() {
        int min = AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        track = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder().setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(Math.max(min, 48000 * 4 / 10))
                .build();
        track.play();
        Thread t = new Thread(() -> {
            for (;;) {
                try {
                    byte[] b = sound.take();
                    track.write(b, 0, b.length);
                } catch (InterruptedException e) { return; }
            }
        }, "emu-sound");
        t.setDaemon(true);
        t.start();
    }
}
