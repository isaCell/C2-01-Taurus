package com.isacell.c201real;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.IntentFilter;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.*;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.view.*;
import android.widget.Toast;

import java.io.*;
import java.util.*;
import java.util.concurrent.*;

public class Main extends Activity implements Emu.Screen {
    private static final int PICK = 1, ASK_CAMERA = 2, PICK_FIRMWARE = 3;
    private Cam cam;
    private volatile boolean cameraOn;   // the C2-01's viewfinder is running
    private Emu emu;
    private Phone view;
    private final ExecutorService control = Executors.newSingleThreadExecutor();  // start/stop, never on the UI thread
    private volatile boolean visible;

    private final BroadcastReceiver power = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent i) { emu.battery(i); }
    };

    @Override public void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        view = new Phone(this);
        setContentView(view);
        cam = new Cam(this, new Cam.Sink() {
            @Override public void picture(Bitmap b) { view.picture = b; view.postInvalidate(); }
            @Override public void failed(String why) { runOnUiThread(() -> Toast.makeText(Main.this, why, Toast.LENGTH_SHORT).show()); }
        });
        emu = new Emu(this, this);
        if (emu.hasFirmware()) control.execute(emu::start);
        else askFirmware();
        registerReceiver(power, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
    }

    private void askFirmware() {
        new AlertDialog.Builder(this).setTitle("Falta el firmware")
                .setMessage("Esta app no incluye el firmware de Nokia. Elige a la vez los 3 archivos del C2-01 (RM-721 v11.40):\n\n"
                        + "• rm721__11.40.mcusw\n• rm721__11.40.ppm_…\n• rm721__11.40.image_…\n\n"
                        + "Mantén pulsado el primero para marcar varios.")
                .setCancelable(false)
                .setPositiveButton("Elegir archivos", (d, w) -> startActivityForResult(
                        new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                                .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true), PICK_FIRMWARE))
                .setNegativeButton("Cerrar", (d, w) -> finish()).show();
    }

    private String nameOf(Uri uri) {
        try (Cursor c = getContentResolver().query(uri, null, null, null, null)) {
            if (c != null && c.moveToFirst()) return c.getString(c.getColumnIndexOrThrow(OpenableColumns.DISPLAY_NAME));
        }
        return "";
    }

    private void importFirmware(List<Uri> uris) {
        Uri[] src = new Uri[3];   // mcusw, ppm, image
        for (Uri u : uris) {
            String n = nameOf(u).toLowerCase(Locale.ROOT);
            if (!n.startsWith("rm721") || !n.contains("11.40")) continue;
            if (n.endsWith(".mcusw")) src[0] = u;
            else if (n.contains(".ppm")) src[1] = u;
            else if (n.contains(".image")) src[2] = u;
        }
        if (src[0] == null || src[1] == null || src[2] == null) {
            Toast.makeText(this, "Faltan archivos: hacen falta el .mcusw, el .ppm y el .image de RM-721 v11.40", Toast.LENGTH_LONG).show();
            askFirmware();
            return;
        }
        Toast.makeText(this, "Preparando el firmware…", Toast.LENGTH_LONG).show();
        control.execute(() -> {
            File dir = getFilesDir();
            File[] in = {new File(getCacheDir(), "fw.mcusw"), new File(getCacheDir(), "fw.ppm"), new File(getCacheDir(), "fw.image")};
            File flash = new File(dir, "flash.bin.tmp"), cdrive = new File(dir, "c_drive.img.tmp");
            try {
                for (int i = 0; i < 3; i++)
                    try (InputStream s = getContentResolver().openInputStream(src[i]); OutputStream o = new FileOutputStream(in[i])) {
                        byte[] b = new byte[65536];
                        for (int n; (n = s.read(b)) > 0; ) o.write(b, 0, n);
                    }
                Firmware.flash(in[0], in[1], flash);
                Firmware.cDrive(in[2], cdrive);
                if (!flash.renameTo(new File(dir, "flash.bin")) || !cdrive.renameTo(new File(dir, "c_drive.img")))
                    throw new IOException("no se pudo guardar");
                emu.start();
            } catch (IOException | RuntimeException e) {
                flash.delete();
                cdrive.delete();
                runOnUiThread(() -> {
                    Toast.makeText(this, "No se pudo preparar: " + e.getMessage(), Toast.LENGTH_LONG).show();
                    askFirmware();
                });
            } finally {
                for (File f : in) f.delete();
            }
        });
    }

    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (focus) view.setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
    }

    @Override protected void onResume() { super.onResume(); visible = true; emu.send("r"); if (cameraOn && allowed()) cam.open(); }
    @Override protected void onPause() { super.onPause(); visible = false; view.releaseAll(); emu.send("p"); cam.close(); }
    @Override protected void onDestroy() { unregisterReceiver(power); control.execute(emu::stop); super.onDestroy(); }

    @Override public void frame(int[] argb) { view.setFrame(argb); }
    @Override public void progress(int percent) { view.progress = percent; view.postInvalidate(); }
    @Override public void light(boolean on) { view.lit = on; view.postInvalidate(); }
    @Override public void stopped(String why) {
        runOnUiThread(() -> {
            if (isFinishing()) return;
            new AlertDialog.Builder(this).setTitle("C2-01").setMessage(why)
                    .setPositiveButton("Reiniciar", (d, w) -> restart())
                    .setNeutralButton("Ver registro", (d, w) -> showLog())
                    .setNegativeButton("Cerrar", (d, w) -> finish()).show();
        });
    }

    private boolean allowed() {
        return checkSelfPermission(android.Manifest.permission.CAMERA) == android.content.pm.PackageManager.PERMISSION_GRANTED;
    }

    @Override public void camera(boolean on) {
        runOnUiThread(() -> {
            cameraOn = on;
            view.picture = null;
            view.setLayer(null);
            view.camera = on;
            view.invalidate();
            if (!on) cam.close();
            else if (!allowed()) requestPermissions(new String[]{android.Manifest.permission.CAMERA}, ASK_CAMERA);
            else if (visible) cam.open();
        });
    }

    @Override public void onRequestPermissionsResult(int req, String[] names, int[] results) {
        if (req != ASK_CAMERA) return;
        if (allowed()) { if (cameraOn) cam.open(); }
        else Toast.makeText(this, "Sin permiso de cámara el visor queda negro", Toast.LENGTH_LONG).show();
    }

    @Override public void layer(int[] argb) { view.setLayer(argb); }
    @Override public void capture() { cam.save(); }

    private void restart() {
        view.reset();
        control.execute(() -> { emu.stop(); emu.start(); });
    }

    private void showLog() {
        StringBuilder s = new StringBuilder();
        try (BufferedReader r = new BufferedReader(new FileReader(new File(getFilesDir(), "emu.log")))) {
            ArrayDeque<String> last = new ArrayDeque<>();
            for (String l; (l = r.readLine()) != null; ) { last.add(l); if (last.size() > 40) last.poll(); }
            for (String l : last) s.append(l).append('\n');
        } catch (IOException e) { s.append(e.getMessage()); }
        new AlertDialog.Builder(this).setTitle("Registro").setMessage(s).setPositiveButton("OK", null).show();
    }

    void menu() {
        CharSequence[] items = {"Instalar Java (.jar) u otro archivo", "Reiniciar teléfono", "Ver registro", "Borrar memoria del teléfono"};
        new AlertDialog.Builder(this).setItems(items, (d, i) -> {
            if (i == 0) {
                Intent in = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
                startActivityForResult(in, PICK);
            } else if (i == 1) restart();
            else if (i == 2) showLog();
            else new AlertDialog.Builder(this).setMessage("Se borran archivos, juegos instalados y ajustes del C2-01. ¿Seguro?")
                    .setPositiveButton("Borrar", (x, y) -> {
                        view.reset();
                        control.execute(() -> {
                            emu.stop();
                            for (String n : new String[]{"c_drive.img", "flash.sav", "rtc.txt"}) new File(emu.stateDir(), n).delete();
                            emu.start();
                        });
                    }).setNegativeButton("Cancelar", null).show();
        }).show();
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        if (req == PICK_FIRMWARE) {
            List<Uri> uris = new ArrayList<>();
            if (res == RESULT_OK && data != null) {
                ClipData c = data.getClipData();
                if (c != null) for (int i = 0; i < c.getItemCount(); i++) uris.add(c.getItemAt(i).getUri());
                else if (data.getData() != null) uris.add(data.getData());
            }
            importFirmware(uris);
            return;
        }
        if (req != PICK || res != RESULT_OK || data == null) return;
        Uri uri = data.getData();
        String name = "archivo.jar";
        try (Cursor c = getContentResolver().query(uri, null, null, null, null)) {
            if (c != null && c.moveToFirst()) name = c.getString(c.getColumnIndexOrThrow(OpenableColumns.DISPLAY_NAME));
        }
        final String file = name.replace('/', '_');
        view.reset();
        control.execute(() -> {
            emu.stop();   // the emulator adds what is in its inbox when it starts
            File inbox = new File(emu.stateDir(), "inbox");
            inbox.mkdirs();
            try (InputStream in = getContentResolver().openInputStream(uri); OutputStream o = new FileOutputStream(new File(inbox, file))) {
                byte[] b = new byte[65536];
                for (int n; (n = in.read(b)) > 0; ) o.write(b, 0, n);
                runOnUiThread(() -> Toast.makeText(this, "Instalando " + file + ": el teléfono se reinicia", Toast.LENGTH_LONG).show());
            } catch (IOException e) {
                runOnUiThread(() -> Toast.makeText(this, "No se pudo leer: " + e.getMessage(), Toast.LENGTH_LONG).show());
            }
            emu.start();
        });
    }

    /** The phone: its screen on top, its keypad below. */
    private final class Phone extends View {
        volatile int progress = 0;
        volatile boolean lit = true;
        private boolean drawn;
        private final Bitmap lcd = Bitmap.createBitmap(240, 320, Bitmap.Config.ARGB_8888);
        private final Paint pixel = new Paint(), fill = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Rect screenRect = new Rect();
        private final List<Button> keys = new ArrayList<>();
        private final Map<Integer, Button> pressed = new HashMap<>();

        private final class Button {
            final String code, label, sub;
            final RectF r = new RectF();
            final int color;
            Button(String code, String label, String sub, int color) { this.code = code; this.label = label; this.sub = sub; this.color = color; }
        }

        Phone(Context c) {
            super(c);
            pixel.setFilterBitmap(false);   // sharp pixels
            text.setColor(Color.WHITE);
            text.setTextAlign(Paint.Align.CENTER);
        }

        void setFrame(int[] argb) {
            synchronized (lcd) { lcd.setPixels(argb, 0, 240, 0, 0, 240, 320); }
            drawn = true;
            postInvalidate();
        }

        volatile boolean camera;
        volatile Bitmap picture;
        private boolean layered;
        private final Bitmap overlay = Bitmap.createBitmap(240, 320, Bitmap.Config.ARGB_8888);
        private final Paint smooth = new Paint(Paint.FILTER_BITMAP_FLAG);

        void setLayer(int[] argb) {
            synchronized (overlay) {
                layered = argb != null;
                if (argb != null) overlay.setPixels(argb, 0, 240, 0, 0, 240, 320);
            }
            postInvalidate();
        }

        void reset() {
            progress = 0; drawn = false;
            camera = false; picture = null; layered = false;
            if (cam != null) cam.close();
            postInvalidate();
        }

        private Button add(String code, String label, String sub, int color, float x, float y, float w, float h) {
            Button b = new Button(code, label, sub, color);
            b.r.set(x, y, x + w, y + h);
            keys.add(b);
            return b;
        }

        @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
            keys.clear();
            float top = h * 0.035f;                                   // camera cut-out
            float keypad = h * 0.40f;
            float scale = Math.min(w / 240f, (h - keypad - top) / 320f);
            int iw = (int) (scale + 0.02f);                           // whole multiple when it costs little
            if (iw >= 1 && iw >= scale * 0.9f) scale = iw;
            int sw = (int) (240 * scale), sh = (int) (320 * scale);
            screenRect.set((w - sw) / 2, (int) top, (w - sw) / 2 + sw, (int) top + sh);
            float y = screenRect.bottom + h * 0.008f, rows = h - y - h * 0.012f;
            float row = rows / 7f, col = w / 3f, g = w * 0.008f;
            int dark = 0xFF2A2D33, nav = 0xFF3A3F48;
            add("r0", "—", null, nav, g, y, col - 2 * g, row - g);
            add("r5", "▲", null, nav, col + g, y, col - 2 * g, row - g);
            add("r3", "—", null, nav, 2 * col + g, y, col - 2 * g, row - g);
            add("r1", "◀", null, nav, g, y + row, col - 2 * g, row - g);
            add("r7", "●", null, 0xFF1457B8, col + g, y + row, col - 2 * g, row - g);
            add("r2", "▶", null, nav, 2 * col + g, y + row, col - 2 * g, row - g);
            add("r4", "📞", null, 0xFF1E7A3C, g, y + 2 * row, col - 2 * g, row - g);
            add("r6", "▼", null, nav, col + g, y + 2 * row, col - 2 * g, row - g);
            add("end", "⏻", null, 0xFF9B2A2A, 2 * col + g, y + 2 * row, col - 2 * g, row - g);
            String[][] n = {{"r8", "1", ""}, {"r9", "2", "abc"}, {"r10", "3", "def"}, {"r12", "4", "ghi"}, {"r13", "5", "jkl"},
                    {"r14", "6", "mno"}, {"r16", "7", "pqrs"}, {"r17", "8", "tuv"}, {"r18", "9", "wxyz"}, {"r20", "*", "+"},
                    {"r21", "0", "␣"}, {"r22", "#", ""}};
            for (int i = 0; i < n.length; i++)
                add(n[i][0], n[i][1], n[i][2], dark, (i % 3) * col + g, y + (3 + i / 3) * row, col - 2 * g, row - g);
            add("menu", "⚙", null, 0x66000000, w - w * 0.11f, 0, w * 0.11f, Math.max(top, w * 0.08f));
        }

        @Override protected void onDraw(Canvas c) {
            c.drawColor(0xFF000000);
            if (camera && progress >= 100) {
                Bitmap b = picture;
                if (b != null) c.drawBitmap(b, null, screenRect, smooth);
                synchronized (overlay) {
                    pixel.setAlpha(255);
                    if (layered) c.drawBitmap(overlay, null, screenRect, pixel);
                }
            } else if (drawn && progress >= 100) {
                pixel.setAlpha(lit ? 255 : 60);
                synchronized (lcd) { c.drawBitmap(lcd, null, screenRect, pixel); }
            } else {
                float cx = screenRect.centerX(), cy = screenRect.centerY(), bw = screenRect.width() * 0.6f;
                text.setTextSize(getWidth() * 0.05f);
                c.drawText("Encendiendo el C2-01… " + progress + " %", cx, cy - getWidth() * 0.04f, text);
                fill.setColor(0xFF333333);
                c.drawRect(cx - bw / 2, cy, cx + bw / 2, cy + 14, fill);
                fill.setColor(0xFF2F80FF);
                c.drawRect(cx - bw / 2, cy, cx - bw / 2 + bw * progress / 100f, cy + 14, fill);
            }
            for (Button k : keys) {
                fill.setColor(pressed.containsValue(k) ? 0xFF6C7686 : k.color);
                c.drawRoundRect(k.r, 24, 24, fill);
                float size = k.r.height() * (k.sub == null ? 0.42f : 0.46f);
                text.setTextSize(size);
                float base = k.r.centerY() + size * 0.36f;
                if (k.sub != null && !k.sub.isEmpty()) {
                    c.drawText(k.label, k.r.centerX() - k.r.width() * 0.12f, base, text);
                    text.setTextSize(size * 0.5f);
                    c.drawText(k.sub, k.r.centerX() + k.r.width() * 0.16f, base, text);
                } else c.drawText(k.label, k.r.centerX(), base, text);
            }
        }

        private Button at(float x, float y) {
            for (Button k : keys) if (k.r.contains(x, y)) return k;
            return null;
        }

        private void down(int id, Button k) {
            if (k == null) return;
            performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
            if (k.code.equals("menu")) { menu(); return; }
            pressed.put(id, k);
            emu.send("d " + k.code);
        }

        private void up(int id) {
            Button k = pressed.remove(id);
            if (k != null) emu.send("u " + k.code);
        }

        void releaseAll() {
            for (Integer id : new ArrayList<>(pressed.keySet())) up(id);
            invalidate();
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            int i = e.getActionIndex();
            switch (e.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                case MotionEvent.ACTION_POINTER_DOWN:
                    down(e.getPointerId(i), at(e.getX(i), e.getY(i)));
                    break;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_POINTER_UP:
                    up(e.getPointerId(i));
                    break;
                case MotionEvent.ACTION_CANCEL:
                    releaseAll();
                    break;
            }
            invalidate();
            return true;
        }
    }
}
