// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;

/**
 * Java's half of the headset session (app/jni/xr.c): what it remembers, the pictures of its
 * controls, and its input brought to the main thread. The native half calls the on and draw
 * methods from a thread of its own.
 */
final class XrPresenter {
    /** On the main thread. */
    interface Listener {
        /** A phase of VisionPointer's, on the guest's display. */
        void onPointer(int phase, float u, float v);
        void onWheel(float u, float v, float turn);
        void onHome();
        void onExit();
        /** The session is over: LEFT, NO_HEADSET or FAILED. */
        void onEnded(int why);
    }

    static final int LEFT = 0, NO_HEADSET = 1, FAILED = 2;

    // app/jni/xr.c has the same numbers.
    private static final int HOME = 1, CURVE = 2, SMALLER = 3, MOVE = 4, LARGER = 5, ROOM = 6, RECENTER = 7, EXIT = 8;
    private static final int CURVED = 1, IN_ROOM = 2, CAN_CURVE = 4, CAN_ROOM = 8, IMMERSIVE = 16;
    private static final int WHEEL = VisionPointer.HOVER + 1;
    /** The bar from left to right, in cells of one width. Its handle takes three. */
    private static final int[] CELLS = {HOME, CURVE, SMALLER, MOVE, MOVE, MOVE, LARGER, ROOM, RECENTER, EXIT};
    private static final int CELL = 128, LABEL = 72;
    private static final float DEFAULT_WIDTH = 2.4f;

    /** Its own class, so that only a headset loads the library and OpenXR's loader with it. */
    private static final class Library {
        static final boolean LOADED = load();

        private static boolean load() {
            if (!DisplayLink.LOADED) return false;
            try {
                System.loadLibrary("idroidxr");
                return true;
            } catch (Throwable t) {
                return false;
            }
        }
    }

    /** Whether this device has an OpenXR runtime, as a headset does. */
    static boolean available(Context c) {
        PackageManager pm = c.getPackageManager();
        boolean headset = pm.hasSystemFeature("android.hardware.vr.headtracking")
                || pm.hasSystemFeature("android.software.xr.api.openxr")
                || pm.hasSystemFeature("oculus.hardware.standalone_vr")
                || pm.resolveContentProvider("org.khronos.openxr.runtime_broker", 0) != null
                || pm.resolveContentProvider("org.khronos.openxr.system_runtime_broker", 0) != null;
        return headset && Library.LOADED;
    }

    static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences("xr", Context.MODE_PRIVATE);
    }

    /** What a boot of visionOS is to draw for this headset. Null: one flat picture. */
    static HeadsetView bootView(Context c) {
        SharedPreferences p = prefs(c);
        if (!p.getBoolean(HeadsetView.IMMERSIVE, true) || !available(c)) return null;
        return new HeadsetView(p.getInt(HeadsetView.EYE, HeadsetView.DEFAULT_EYE), p.getFloat(HeadsetView.APART, 0),
                p.getFloat(HeadsetView.ACROSS, 0), p.getFloat(HeadsetView.UPRIGHT, 0));
    }

    private final Context context;
    private final SharedPreferences prefs;
    private final Listener listener;
    private final Handler main = new Handler(Looper.getMainLooper());
    private long handle;

    XrPresenter(Context context, Listener listener) {
        this.context = context;
        this.listener = listener;
        prefs = prefs(context);
    }

    boolean start(Activity activity) {
        if (!Library.LOADED || handle != 0) return false;
        int flags = (prefs.getBoolean("curved", true) ? CURVED : 0) | (prefs.getBoolean("room", true) ? IN_ROOM : 0);
        handle = start(activity, CELLS, (float) LABEL / (LABEL + CELL), flags, prefs.getFloat("width", DEFAULT_WIDTH),
                HeadsetView.page(Kernel.home(context)).getPath());
        return handle != 0;
    }

    void stop() {
        if (handle != 0) stop(handle);
        handle = 0;
    }

    private native long start(Activity activity, int[] cells, float barTop, int flags, float width, String page);

    private native void stop(long handle);

    // ---- called by xr.c, on its thread ----

    private void onPointer(int kind, float u, float v, float turn) {
        main.post(() -> {
            if (handle == 0) return;
            if (kind == WHEEL) listener.onWheel(u, v, turn);
            else listener.onPointer(kind, u, v);
        });
    }

    private void onAction(int action) {
        main.post(() -> {
            if (handle == 0) return;
            if (action == HOME) listener.onHome();
            else if (action == EXIT) listener.onExit();
        });
    }

    private void onState(int flags, float width) {
        SharedPreferences.Editor e = prefs.edit().putFloat("width", width);
        // What this headset cannot do says nothing of what the person wants.
        if ((flags & CAN_CURVE) != 0) e.putBoolean("curved", (flags & CURVED) != 0);
        if ((flags & CAN_ROOM) != 0) e.putBoolean("room", (flags & IN_ROOM) != 0);
        e.apply();
    }

    /** This headset's own view, for the next boot. */
    private void onView(float apart, float across, float upright) {
        prefs.edit().putFloat(HeadsetView.APART, apart).putFloat(HeadsetView.ACROSS, across)
                .putFloat(HeadsetView.UPRIGHT, upright).apply();
    }

    private void onEnded(int why) {
        main.post(() -> listener.onEnded(why));
    }

    private static boolean enabled(int action, int flags) {
        if ((flags & IMMERSIVE) != 0 && (action == SMALLER || action == LARGER)) return false;
        return action == CURVE ? (flags & CAN_CURVE) != 0 : action != ROOM || (flags & CAN_ROOM) != 0;
    }

    private static int label(int action, int flags) {
        switch (action) {
            case HOME: return R.string.vision_home;
            case CURVE: return (flags & CURVED) != 0 ? R.string.vision_xr_flat : R.string.vision_xr_curved;
            case SMALLER: return R.string.vision_xr_smaller;
            case MOVE: return (flags & IMMERSIVE) != 0 ? R.string.vision_xr_move_bar : R.string.vision_xr_move;
            case LARGER: return R.string.vision_xr_larger;
            case ROOM: return (flags & IN_ROOM) != 0 ? R.string.vision_xr_hide_room : R.string.vision_xr_show_room;
            case RECENTER: return (flags & IMMERSIVE) != 0 ? R.string.vision_xr_recenter_all : R.string.vision_xr_recenter;
            default: return R.string.vision_xr_exit;
        }
    }

    /** The bar below the display, with the name of the control pointed at above it. */
    private Bitmap drawBar(int flags, int over) {
        int width = CELL * CELLS.length;
        Bitmap bitmap = Bitmap.createBitmap(width, LABEL + CELL, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bitmap);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(0xd9202329);
        canvas.drawRoundRect(new RectF(2, LABEL + 2, width - 2, LABEL + CELL - 2), 62, 62, paint);
        for (int i = 0; i < CELLS.length; ) {
            int action = CELLS[i], end = i;
            while (end < CELLS.length && CELLS[end] == action) end++;
            float x = CELL * (i + end) / 2f, y = LABEL + CELL / 2f;
            boolean enabled = enabled(action, flags);
            if (action == over && enabled) {
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(0x40ffffff);
                float half = CELL * (end - i) / 2f - 12;
                canvas.drawRoundRect(new RectF(x - half, y - 52, x + half, y + 52), 52, 52, paint);
                drawLabel(canvas, context.getString(label(action, flags)), x, width);
            }
            drawIcon(canvas, paint, action, flags, x, y, enabled ? 0xffffffff : 0x50ffffff);
            i = end;
        }
        return bitmap;
    }

    private static void drawLabel(Canvas canvas, String text, float x, int width) {
        TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        paint.setTextSize(36);
        paint.setTextAlign(Paint.Align.CENTER);
        float half = Math.min(paint.measureText(text) / 2 + 24, width / 2f);
        x = Math.max(half, Math.min(width - half, x));
        paint.setColor(0xd9202329);
        canvas.drawRoundRect(new RectF(x - half, 4, x + half, LABEL - 8), 30, 30, paint);
        paint.setColor(0xffffffff);
        canvas.drawText(text, x, 48, paint);
    }

    // Drawn, not written: a headset's fonts need not have the signs.
    private static void drawIcon(Canvas c, Paint p, int action, int flags, float x, float y, int color) {
        p.setColor(color);
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeWidth(6);
        p.setStrokeCap(Paint.Cap.ROUND);
        switch (action) {
            case HOME:
                c.drawLines(new float[] {x - 26, y, x, y - 24, x, y - 24, x + 26, y, x - 18, y - 4, x - 18, y + 24,
                        x - 18, y + 24, x + 18, y + 24, x + 18, y + 24, x + 18, y - 4}, p);
                break;
            case CURVE:
                // What it becomes.
                if ((flags & CURVED) != 0) c.drawRect(x - 28, y - 16, x + 28, y + 16, p);
                else {
                    c.drawArc(new RectF(x - 40, y - 24, x + 40, y + 0), 20, 140, false, p);
                    c.drawArc(new RectF(x - 40, y + 4, x + 40, y + 28), 20, 140, false, p);
                    c.drawLines(new float[] {x - 37, y - 8, x - 37, y + 20, x + 37, y - 8, x + 37, y + 20}, p);
                }
                break;
            case LARGER:
                c.drawLine(x, y - 22, x, y + 22, p);
                c.drawLine(x - 22, y, x + 22, y, p);
                break;
            case SMALLER:
                c.drawLine(x - 22, y, x + 22, y, p);
                break;
            case MOVE:
                p.setStrokeWidth(14);
                c.drawLine(x - 110, y, x + 110, y, p);
                break;
            case ROOM:
                c.drawOval(new RectF(x - 30, y - 18, x + 30, y + 18), p);
                c.drawCircle(x, y, 7, p);
                if ((flags & IN_ROOM) != 0) c.drawLine(x - 24, y + 24, x + 24, y - 24, p);
                break;
            case RECENTER:
                c.drawCircle(x, y, 16, p);
                c.drawLines(new float[] {x, y - 28, x, y - 16, x, y + 16, x, y + 28,
                        x - 28, y, x - 16, y, x + 16, y, x + 28, y}, p);
                break;
            default:
                c.drawLine(x - 18, y - 18, x + 18, y + 18, p);
                c.drawLine(x - 18, y + 18, x + 18, y - 18, p);
        }
        p.setStyle(Paint.Style.FILL);
    }

    /** What the display shows until the guest's first picture. */
    private Bitmap drawWait() {
        Bitmap bitmap = Bitmap.createBitmap(1920, 1080, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bitmap);
        canvas.drawColor(0xff14161a);
        TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(0xffffffff);
        paint.setTextSize(64);
        StaticLayout title = lines(context.getString(R.string.vision_wait), paint);
        TextPaint small = new TextPaint(paint);
        small.setColor(0xffaab2bf);
        small.setTextSize(40);
        StaticLayout detail = lines(context.getString(R.string.vision_wait_detail), small);
        canvas.translate(260, (1080 - title.getHeight() - 32 - detail.getHeight()) / 2f);
        title.draw(canvas);
        canvas.translate(0, title.getHeight() + 32);
        detail.draw(canvas);
        return bitmap;
    }

    private static StaticLayout lines(String text, TextPaint paint) {
        return StaticLayout.Builder.obtain(text, 0, text.length(), paint, 1400)
                .setAlignment(Layout.Alignment.ALIGN_CENTER).build();
    }
}
