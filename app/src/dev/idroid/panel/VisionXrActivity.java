// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.WindowManager;
import android.widget.Toast;

import java.nio.ByteBuffer;

/**
 * visionOS in a headset (docs/visionos.md): the guest that already runs, on a display in the
 * room, with controllers and hands for its gaze and pinch. MainActivity boots it and opens
 * this, which has a panel link of its own; the pictures come by the display link (XrPresenter).
 */
public final class VisionXrActivity extends Activity implements PanelLink.Listener, XrPresenter.Listener {
    // Android XR's, which its OpenXR asks for before it gives a hand. Quest's own is granted at install.
    private static final String HAND_TRACKING = "android.permission.HAND_TRACKING";
    private static final String META_2D_AFTER_HOME = "extra_launch_in_home_pending_intent";

    private final Handler main = new Handler(Looper.getMainLooper());
    private XrPresenter presenter;
    private Gamepad gamepad;
    private PanelLink link;
    private boolean started, leaving;

    private final VisionPointer.Output touches = new VisionPointer.Output() {
        @Override public void send(int phase, float x, float y) {
            PanelLink target = link;
            if (target != null) target.touch(SystemClock.uptimeMillis() * 1_000_000L, 0, phase, x, y, false);
        }
        @Override public void after(long ms, Runnable action) {
            main.postDelayed(action, ms);
        }
    };
    private VisionPointer pointer = new VisionPointer(touches);

    private final InputManager.InputDeviceListener devices = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int id) { devicesChanged(); }
        @Override public void onInputDeviceRemoved(int id) { devicesChanged(); }
        @Override public void onInputDeviceChanged(int id) { devicesChanged(); }
    };

    /** Opens it over the panel, as a task of its own: a headset keeps one and the other apart. */
    static void open(Context c) {
        c.startActivity(new Intent(c, VisionXrActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(AppLanguage.wrap(base));
    }

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        gamepad = new Gamepad(main);
        presenter = new XrPresenter(this, this);
        // Opened by the headset itself, from its list of recent apps: the panel boots the guest.
        if (Device.current(this) != Device.VISION || !XrPresenter.available(this)) {
            leave();
            return;
        }
        Context app = getApplicationContext();
        new Thread(() -> {
            boolean running = Kernel.running(app);
            main.post(() -> {
                if (leaving || isDestroyed()) return;
                if (running) begin();
                else leave();
            });
        }, "xr-guest").start();
    }

    private void begin() {
        if (asksForHands()) requestPermissions(new String[] {HAND_TRACKING}, 1);
        else present();
    }

    private boolean asksForHands() {
        try {
            getPackageManager().getPermissionInfo(HAND_TRACKING, 0);
        } catch (PackageManager.NameNotFoundException e) {
            return false;  // not Android XR
        }
        return checkSelfPermission(HAND_TRACKING) != PackageManager.PERMISSION_GRANTED;
    }

    @Override
    public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        // Without hands there are still controllers.
        present();
    }

    private void present() {
        if (leaving || isDestroyed() || started) return;
        if (HeadsetView.page(Kernel.home(this)).exists()) pointer = new VisionPointer(touches, false);
        started = presenter.start(this);
        if (!started) onEnded(XrPresenter.FAILED);
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (leaving) return;
        link = new PanelLink(this, this, gamepad);
        getSystemService(InputManager.class).registerInputDeviceListener(devices, main);
        devicesChanged();
        link.start(PanelLink.socketPath(this));
    }

    @Override
    protected void onResume() {
        super.onResume();
        inputFocus(true);
    }

    @Override
    protected void onPause() {
        inputFocus(false);
        pointer.cancel();
        super.onPause();
    }

    @Override
    protected void onStop() {
        pointer.cancel();
        if (link != null) {
            getSystemService(InputManager.class).unregisterInputDeviceListener(devices);
            link.stop();
            link = null;
        }
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        leaving = true;
        presenter.stop();
        super.onDestroy();
    }

    private void devicesChanged() {
        if (link == null) return;
        link.keyboard.devicesChanged();
        gamepad.devicesChanged();
    }

    private void inputFocus(boolean focused) {
        if (link != null) link.keyboard.focus(focused);
        gamepad.focus(focused);
    }

    // ---- a keyboard or a game controller paired with the headset ----

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (link != null && (gamepad.key(e) || link.keyboard.key(e))) return true;
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (e.getAction() == KeyEvent.ACTION_UP && !e.isCanceled()) onHome();
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        return (link != null && gamepad.motion(e)) || super.dispatchGenericMotionEvent(e);
    }

    // ---- the headset ----

    @Override
    public void onPointer(int phase, float u, float v) {
        switch (phase) {
            case VisionPointer.DOWN: pointer.down(u, v); break;
            case VisionPointer.MOVE: pointer.move(u, v); break;
            case VisionPointer.UP: pointer.up(u, v); break;
            case VisionPointer.CANCEL: pointer.cancel(); break;
            case VisionPointer.HOVER: pointer.hover(u, v); break;
            default: break;
        }
    }

    @Override
    public void onWheel(float u, float v, float turn) {
        pointer.wheel(u, v, turn);
    }

    @Override
    public void onHome() {
        pointer.cancel();
        if (link != null)
            link.keyPair(PanelLink.PAGE_CONSUMER, PanelLink.USAGE_HOME, true, PanelLink.USAGE_HOME, false);
    }

    @Override
    public void onExit() {
        presenter.stop();  // onEnded comes once the session is over
    }

    @Override
    public void onEnded(int why) {
        if (leaving) return;
        if (why != XrPresenter.LEFT)
            Toast.makeText(getApplicationContext(), why == XrPresenter.NO_HEADSET
                    ? R.string.vision_xr_none : R.string.vision_xr_failed, Toast.LENGTH_LONG).show();
        leave();
    }

    /** Back to the panel. */
    private void leave() {
        if (leaving) return;
        leaving = true;
        Intent panel = new Intent(this, MainActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        if (getPackageManager().hasSystemFeature("oculus.hardware.standalone_vr")) {
            // Horizon OS opens a 2D window from an immersive app only by way of its home.
            PendingIntent then = PendingIntent.getActivity(this, 0, panel,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            startActivity(new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_HOME)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).putExtra(META_2D_AFTER_HOME, then));
        } else {
            startActivity(panel);
        }
        finish();
    }

    // ---- the panel link (its own threads) ----

    @Override
    public boolean onFrame(int width, int height, ByteBuffer pixels) {
        return false;  // visionOS draws on the GPU, whose pictures the display link brings
    }

    @Override
    public void onPower(PanelLink source, boolean on, int hz) {}

    @Override
    public void onBrightness(PanelLink source, int percent) {}

    @Override
    public void onConnection(PanelLink source, int connection) {
        main.post(() -> {
            if (source != link) return;
            pointer.cancel();
            if (connection != 0) source.beginInput(connection);
            else if (Kernel.ended()) onExit();  // shut down or crashed: the panel says which
        });
    }
}
