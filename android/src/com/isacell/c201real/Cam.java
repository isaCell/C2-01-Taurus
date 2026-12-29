package com.isacell.c201real;

import android.content.ContentValues;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.*;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.net.Uri;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.MediaStore;
import android.util.Size;

import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.util.Collections;

/** The Pixel's rear camera, standing in for the C2-01's sensor. Gives upright 3:4 pictures. */
final class Cam {
    interface Sink { void picture(Bitmap b); void failed(String why); }

    private final Context ctx;
    private final Sink sink;
    private final Handler handler;
    private CameraDevice device;
    private CameraCaptureSession session;
    private ImageReader reader;
    private int generation;          // a newer open() or close() makes older callbacks give up
    private int orientation = 90;
    private final Bitmap[] out = new Bitmap[2];   // two, so the one on screen is not being written
    private int next;
    private int[] px;
    private byte[] yb, ub, vb;
    private volatile Bitmap last;

    Cam(Context ctx, Sink sink) {
        this.ctx = ctx;
        this.sink = sink;
        HandlerThread t = new HandlerThread("cam");
        t.start();
        handler = new Handler(t.getLooper());
    }

    /** The CAMERA permission must already be granted. */
    void open() { handler.post(this::doOpen); }

    void close() { handler.post(this::doClose); }

    private void doClose() {
        generation++;
        if (session != null) { session.close(); session = null; }
        if (device != null) { device.close(); device = null; }
        if (reader != null) { reader.close(); reader = null; }
    }

    private void doOpen() {
        if (device != null) return;
        final int gen = ++generation;
        try {
            CameraManager m = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            String id = null;
            for (String c : m.getCameraIdList()) {
                Integer facing = m.getCameraCharacteristics(c).get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) { id = c; break; }
            }
            if (id == null) { sink.failed("No se encontró la cámara trasera"); return; }
            CameraCharacteristics ch = m.getCameraCharacteristics(id);
            Integer o = ch.get(CameraCharacteristics.SENSOR_ORIENTATION);
            if (o != null) orientation = o;
            StreamConfigurationMap map = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Size size = new Size(640, 480);
            for (Size s : map.getOutputSizes(ImageFormat.YUV_420_888))
                if (s.getWidth() * 3 == s.getHeight() * 4 && s.getWidth() <= 1024 && s.getWidth() > size.getWidth()) size = s;
            reader = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 2);
            reader.setOnImageAvailableListener(r -> {
                try (Image img = r.acquireLatestImage()) {
                    if (img != null) convert(img);
                } catch (IllegalStateException ignored) { }
            }, handler);
            m.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice d) {
                    if (gen != generation) { d.close(); return; }
                    device = d;
                    start(gen);
                }
                @Override public void onDisconnected(CameraDevice d) { d.close(); if (gen == generation) doClose(); }
                @Override public void onError(CameraDevice d, int e) {
                    d.close();
                    if (gen == generation) { doClose(); sink.failed("La cámara dio un error (" + e + ")"); }
                }
            }, handler);
        } catch (CameraAccessException | SecurityException | IllegalArgumentException e) {
            sink.failed("No se pudo abrir la cámara: " + e.getMessage());
        }
    }

    private void start(final int gen) {
        try {
            final CaptureRequest.Builder req = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            req.addTarget(reader.getSurface());
            req.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
            device.createCaptureSession(Collections.singletonList(reader.getSurface()), new CameraCaptureSession.StateCallback() {
                @Override public void onConfigured(CameraCaptureSession s) {
                    if (gen != generation) return;
                    session = s;
                    try { s.setRepeatingRequest(req.build(), null, handler); }
                    catch (CameraAccessException | IllegalStateException e) { sink.failed("No se pudo iniciar el visor"); }
                }
                @Override public void onConfigureFailed(CameraCaptureSession s) { sink.failed("No se pudo iniciar el visor"); }
            }, handler);
        } catch (CameraAccessException | IllegalStateException e) {
            sink.failed("No se pudo iniciar el visor: " + e.getMessage());
        }
    }

    private static byte[] plane(Image.Plane p, byte[] into) {
        ByteBuffer b = p.getBuffer();
        if (into == null || into.length < b.remaining()) into = new byte[b.remaining()];
        b.get(into, 0, b.remaining());
        return into;
    }

    /** YUV to RGB, turned upright. */
    private void convert(Image img) {
        int w = img.getWidth(), h = img.getHeight();
        Image.Plane[] p = img.getPlanes();
        yb = plane(p[0], yb);
        ub = plane(p[1], ub);
        vb = plane(p[2], vb);
        int yRow = p[0].getRowStride(), cRow = p[1].getRowStride(), cStep = p[1].getPixelStride();
        boolean turn = orientation == 90 || orientation == 270;
        int ow = turn ? h : w, oh = turn ? w : h;
        if (px == null || px.length != ow * oh) px = new int[ow * oh];
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int c = (y >> 1) * cRow + (x >> 1) * cStep;
                int l = (yb[y * yRow + x] & 255) << 10, u = (ub[c] & 255) - 128, v = (vb[c] & 255) - 128;
                int r = (l + 1436 * v) >> 10, g = (l - 352 * u - 731 * v) >> 10, b = (l + 1815 * u) >> 10;
                r = r < 0 ? 0 : r > 255 ? 255 : r;
                g = g < 0 ? 0 : g > 255 ? 255 : g;
                b = b < 0 ? 0 : b > 255 ? 255 : b;
                int to;
                if (orientation == 90) to = x * ow + (ow - 1 - y);
                else if (orientation == 270) to = (oh - 1 - x) * ow + y;
                else if (orientation == 180) to = (h - 1 - y) * ow + (w - 1 - x);
                else to = y * ow + x;
                px[to] = 0xFF000000 | r << 16 | g << 8 | b;
            }
        }
        if (out[next] == null || out[next].getWidth() != ow || out[next].getHeight() != oh)
            out[next] = Bitmap.createBitmap(ow, oh, Bitmap.Config.ARGB_8888);
        out[next].setPixels(px, 0, ow, 0, 0, ow, oh);
        last = out[next];
        next ^= 1;
        sink.picture(last);
    }

    /** Saves the picture on screen to the Pixel's photos (Pictures/C2-01). */
    void save() {
        handler.post(() -> {
            Bitmap b = last;
            if (b == null) return;
            ContentValues v = new ContentValues();
            v.put(MediaStore.MediaColumns.DISPLAY_NAME, "C2-01_" + System.currentTimeMillis() + ".jpg");
            v.put(MediaStore.MediaColumns.MIME_TYPE, "image/jpeg");
            v.put("relative_path", "Pictures/C2-01");
            try {
                Uri u = ctx.getContentResolver().insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, v);
                try (OutputStream o = ctx.getContentResolver().openOutputStream(u)) {
                    b.compress(Bitmap.CompressFormat.JPEG, 92, o);
                }
                sink.failed("Foto guardada en las Fotos de tu Pixel");
            } catch (Exception e) {
                sink.failed("No se pudo guardar la foto: " + e.getMessage());
            }
        });
    }
}
