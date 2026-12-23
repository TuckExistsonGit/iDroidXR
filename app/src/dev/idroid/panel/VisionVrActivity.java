// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * VR entry point for visionOS (RealityDevice14,1) on Meta Quest / Android XR headsets.
 * Probes the OpenXR runtime via XrBridge, mounts a PanelView directly so DisplayLink
 * attaches the live GPU surface without bouncing to 2D MainActivity, and boots Kernel.
 */
public final class VisionVrActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "iDroid-VR";

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Gamepad gamepad = new Gamepad(mainHandler);
    private PanelView panel;
    private PanelLink link;
    private TextView statusView;
    private Kernel.EndListener end;
    private boolean statusHidden;

    private final Runnable frameWatch = new Runnable() {
        @Override
        public void run() {
            if (isFinishing() || isDestroyed() || statusHidden || statusView == null) return;
            if (DisplayLink.frames() > 0 || (panel != null && panel.showsIos())) {
                statusHidden = true;
                statusView.setVisibility(View.GONE);
                return;
            }
            mainHandler.postDelayed(this, 500);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);
        enterImmersive();

        end = restart -> {
            if (!restart) {
                runOnUiThread(this::finishAndRemoveTask);
                return;
            }
            Kernel.boot(getApplicationContext());
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) recreate();
            });
        };
        Kernel.onEnd = end;

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        // PanelView registers itself as a SurfaceHolder.Callback in its constructor and
        // manages DisplayLink.surface(...) attach/detach under its own drawLock.
        panel = new PanelView(this);
        panel.getHolder().addCallback(this);
        link = new PanelLink(panel, this, gamepad);
        panel.setLink(link);
        root.addView(panel, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        boolean xrAvail = XrBridge.isAvailable();
        boolean xrReady = xrAvail && XrBridge.startProbe(this);
        String xrLine = xrReady ? "OpenXR runtime ready"
                : (xrAvail ? "OpenXR probe failed" : "OpenXR loader unavailable");

        statusView = new TextView(this);
        statusView.setText("visionOS VR Mode\n" + xrLine + "\nWaiting for first frame...");
        statusView.setTextColor(0xCCFFFFFF);
        statusView.setTextSize(16f);
        statusView.setGravity(Gravity.CENTER);
        root.addView(statusView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER));

        setContentView(root);
        Log.i(TAG, "VisionVrActivity created for " + Device.current(this).model + " (" + xrLine + ")");
    }

    @Override
    protected void onStart() {
        super.onStart();
        syncDisplayRefreshRate();

        final Context app = getApplicationContext();
        final PanelLink startLink = link;
        new Thread(() -> {
            if (Kernel.ended()) Kernel.awaitPhantomKill(Kernel.generation(), 1500);
            BootStats previous = Kernel.stats;
            synchronized (Kernel.class) {
                if (Kernel.needsSetup(app)) {
                    runOnUiThread(() -> {
                        if (!isFinishing() && !isDestroyed()) {
                            startActivity(new Intent(this, SetupActivity.class));
                            finish();
                        }
                    });
                    return;
                }
                Kernel.State state = Kernel.boot(app);
                if (state != Kernel.State.RUNNING) {
                    BackgroundService.stop();
                    boolean gpu = state == Kernel.State.FAILED && Kernel.gpuRequired();
                    final String msg = gpu ? "GPU initialization failed" : "Boot failed: " + state;
                    Log.e(TAG, msg);
                    runOnUiThread(() -> {
                        if (statusView != null) {
                            statusHidden = false;
                            statusView.setVisibility(View.VISIBLE);
                            statusView.setText("visionOS VR Mode\n" + msg);
                        }
                        if (panel != null) panel.setStatus(msg, "");
                    });
                    return;
                }
                BackgroundService.start(app);
            }
            BootStats current = Kernel.stats;
            if (panel != null) {
                panel.observe(startLink, current, previous != current);
                panel.clearFailure(Kernel.started());
            }
            startLink.start(PanelLink.socketPath(app));
        }, "vision-boot").start();
    }

    @Override
    protected void onResume() {
        super.onResume();
        enterImmersive();
        syncDisplayRefreshRate();
        if (!statusHidden) {
            mainHandler.removeCallbacks(frameWatch);
            mainHandler.post(frameWatch);
        }
    }

    @Override
    protected void onPause() {
        mainHandler.removeCallbacks(frameWatch);
        super.onPause();
    }

    @Override
    protected void onStop() {
        mainHandler.removeCallbacks(frameWatch);
        if (panel != null) panel.sampleFrames();
        if (link != null) link.stop();
        if (panel != null) {
            link = new PanelLink(panel, this, gamepad);
            panel.setLink(link);
        }
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        mainHandler.removeCallbacks(frameWatch);
        if (Kernel.onEnd == end) Kernel.onEnd = null;
        XrBridge.stopProbe();
        super.onDestroy();
    }

    @SuppressWarnings("deprecation")
    private void syncDisplayRefreshRate() {
        Display d = panel != null ? panel.getDisplay() : null;
        if (d == null && Build.VERSION.SDK_INT >= 30) d = getDisplay();
        if (d == null) {
            WindowManager wm = getWindowManager();
            if (wm != null) d = wm.getDefaultDisplay();
        }
        if (d == null) return;
        Display.Mode mode = d.getMode();
        float modeHz = mode != null ? mode.getRefreshRate() : 0f;
        float liveHz = d.getRefreshRate();
        if (modeHz > 0f || liveHz > 0f) {
            DisplayLink.displayRefreshRate(d.getDisplayId(), modeHz, liveHz, false);
        }
    }

    @SuppressWarnings("deprecation")
    private void enterImmersive() {
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_FULLSCREEN);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        Log.i(TAG, "VR surface attached");
        syncDisplayRefreshRate();
        if (panel != null && holder.getSurface() != null) {
            DisplayLink.surface(panel, holder.getSurface());
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        Log.i(TAG, "VR surface changed: " + width + "x" + height);
        syncDisplayRefreshRate();
        if (panel != null && holder.getSurface() != null) {
            DisplayLink.surface(panel, holder.getSurface());
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Log.i(TAG, "VR surface destroyed");
        if (panel != null) {
            DisplayLink.surface(panel, null);
        }
    }
}
