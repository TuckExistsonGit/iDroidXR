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
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.RandomAccessFile;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

/**
 * VR entry point for visionOS (RealityDevice14,1) on Meta Quest / Android XR headsets.
 * Probes the OpenXR runtime via XrBridge, mounts a PanelView directly so DisplayLink
 * attaches the live GPU surface without bouncing to 2D MainActivity, and boots Kernel.
 */
public final class VisionVrActivity extends Activity {
    private static final String TAG = "iDroid-VR";
    private static final int TIMEOUT_SECONDS = 62; // 1 minute 2 seconds (past 60s passes log)
    private static final int POLL_INTERVAL_MS = 500;
    private static final int TIMEOUT_POLLS = TIMEOUT_SECONDS * 1000 / POLL_INTERVAL_MS;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Gamepad gamepad = new Gamepad(mainHandler);
    private PanelView panel;
    private PanelLink link;
    private TextView statusView;
    private FrameLayout rootLayout;
    private LinearLayout errorOverlay;
    private Kernel.EndListener end;
    private boolean statusHidden;
    private boolean errorShown;
    private int pollCount;
    private volatile long frameBaseline;

    private final Runnable frameWatch = new Runnable() {
        @Override
        public void run() {
            if (isFinishing() || isDestroyed() || statusHidden || errorShown || statusView == null) return;
            long guestFrames = DisplayLink.frames() - frameBaseline;
            if (guestFrames > 0) {
                Log.i(TAG, "first guest DisplayLink frame received (delta=" + guestFrames
                        + ", total=" + DisplayLink.frames() + ", polls=" + pollCount + ")");
                statusHidden = true;
                statusView.setVisibility(View.GONE);
                if (errorOverlay != null) errorOverlay.setVisibility(View.GONE);
                return;
            }
            pollCount++;
            if (pollCount >= TIMEOUT_POLLS) {
                Log.i(TAG, "boot timeout reached after " + TIMEOUT_SECONDS
                        + "s with 0 new guest DisplayLink frames (total=" + DisplayLink.frames() + ")");
                showErrorOverlay();
                return;
            }
            mainHandler.postDelayed(this, POLL_INTERVAL_MS);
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

        rootLayout = new FrameLayout(this);
        rootLayout.setBackgroundColor(Color.BLACK);

        // PanelView registers itself as a SurfaceHolder.Callback in its constructor and
        // manages DisplayLink.surface(...) attach/detach under its own drawLock.
        panel = new PanelView(this);
        panel.setKeepSplashUntilFrame(true);
        link = new PanelLink(panel, this, gamepad);
        panel.setLink(link);
        rootLayout.addView(panel, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        boolean xrAvail = XrBridge.isAvailable();
        boolean xrReady = xrAvail && XrBridge.startProbe(this);
        String xrLine = xrReady ? "OpenXR runtime ready"
                : (xrAvail ? "OpenXR probe failed" : "OpenXR loader unavailable");

        statusView = new TextView(this);
        statusView.setText("visionOS Booting...\n" + xrLine + "\nPlease wait...");
        statusView.setTextColor(0xFFFFFFFF);
        statusView.setTextSize(18f);
        statusView.setGravity(Gravity.CENTER);
        rootLayout.addView(statusView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER));

        frameBaseline = DisplayLink.frames();
        setContentView(rootLayout);
        Log.i(TAG, "VisionVrActivity created for " + Device.current(this).model
                + " (" + xrLine + ", frameBaseline=" + frameBaseline + ")");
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
                Log.i(TAG, "Kernel.boot state=" + state);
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

    private void showErrorOverlay() {
        if (errorShown || rootLayout == null) return;
        errorShown = true;
        if (statusView != null) statusView.setVisibility(View.GONE);

        Context ctx = this;
        File ikernelLog = resolveLogFile(ctx, "ikernel.log");
        String logSnippet = readLastLines(ikernelLog, 20);

        errorOverlay = new LinearLayout(ctx);
        errorOverlay.setOrientation(LinearLayout.VERTICAL);
        errorOverlay.setBackgroundColor(0xEE000000);
        errorOverlay.setGravity(Gravity.CENTER);
        errorOverlay.setPadding(48, 48, 48, 48);

        TextView titleView = new TextView(ctx);
        titleView.setText("visionOS hasnt started, latest log here:\n" + ikernelLog.getAbsolutePath());
        titleView.setTextColor(0xFFFF5555);
        titleView.setTextSize(16f);
        titleView.setGravity(Gravity.CENTER);
        errorOverlay.addView(titleView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));

        ScrollView scroll = new ScrollView(ctx);
        TextView logView = new TextView(ctx);
        logView.setText(logSnippet);
        logView.setTextColor(0xFFCCCCCC);
        logView.setTextSize(12f);
        scroll.addView(logView);
        LinearLayout.LayoutParams scrollParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 400);
        scrollParams.setMargins(0, 24, 0, 24);
        errorOverlay.addView(scroll, scrollParams);

        LinearLayout btnLayout = new LinearLayout(ctx);
        btnLayout.setOrientation(LinearLayout.HORIZONTAL);
        btnLayout.setGravity(Gravity.CENTER);

        Button btnContinue = new Button(ctx);
        btnContinue.setText("Continue");
        btnContinue.setOnClickListener(v -> {
            errorOverlay.setVisibility(View.GONE);
            errorShown = false;
            pollCount = 0;
            mainHandler.removeCallbacks(frameWatch);
            mainHandler.postDelayed(frameWatch, POLL_INTERVAL_MS);
        });

        Button btnGpuLog = new Button(ctx);
        btnGpuLog.setText("View gpu-host.log");
        btnGpuLog.setOnClickListener(v -> {
            File gpuLog = resolveLogFile(ctx, "gpu-host.log");
            String gpuSnippet = readLastLines(gpuLog, 30);
            logView.setText(gpuSnippet);
            titleView.setText("gpu-host.log:\n" + gpuLog.getAbsolutePath());
        });

        Button btnExit = new Button(ctx);
        btnExit.setText("Exit");
        btnExit.setOnClickListener(v -> finishAndRemoveTask());

        LinearLayout.LayoutParams btnParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        btnParams.setMargins(16, 0, 16, 0);

        btnLayout.addView(btnContinue, btnParams);
        btnLayout.addView(btnGpuLog, btnParams);
        btnLayout.addView(btnExit, btnParams);

        errorOverlay.addView(btnLayout, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));

        rootLayout.addView(errorOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
    }

    private File resolveLogFile(Context ctx, String name) {
        File home = Kernel.home(ctx);
        File ext = Kernel.externalLog(ctx, home, name);
        if (ext.exists() && ext.isFile() && ext.canRead()) return ext;
        return new File(home, name);
    }

    private String readLastLines(File file, int maxLines) {
        if (!file.exists() || !file.isFile()) {
            return "(Log file not found: " + file.getAbsolutePath() + ")";
        }
        try (RandomAccessFile raf = new RandomAccessFile(file, "r")) {
            long length = raf.length();
            if (length == 0) return "(Log file is empty)";
            long pos = length - 1;
            int linesFound = 0;
            StringBuilder sb = new StringBuilder();
            while (pos >= 0 && linesFound <= maxLines) {
                raf.seek(pos);
                int c = raf.read();
                if (c == '\n' || pos == 0) {
                    linesFound++;
                }
                pos--;
            }
            if (pos < 0) raf.seek(0);
            byte[] buf = new byte[(int) (length - raf.getFilePointer())];
            raf.readFully(buf);
            return new String(buf, StandardCharsets.UTF_8);
        } catch (IOException e) {
            return "(Error reading log: " + e.getMessage() + ")";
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
}
