// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.os.Bundle;
import android.util.Log;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * VR entry point for visionOS (RealityDevice14,1) on Meta Quest / Android XR headsets.
 * Probes the OpenXR runtime via XrBridge, launches in landscape immersive mode with
 * com.oculus.intent.category.VR, and delegates booting to MainActivity / Kernel.
 */
public final class VisionVrActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "iDroid-VR";
    private SurfaceView surfaceView;
    private TextView statusView;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        enterImmersive();

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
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

        if (getIntent() != null && getIntent().getBooleanExtra("continue_boot", false)) {
            startActivity(new Intent(this, MainActivity.class)
                    .putExtra("continue_boot", true)
                    .putExtra("vr_mode", true)
                    .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP));
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        enterImmersive();
    }

    @Override
    protected void onDestroy() {
        XrBridge.stopProbe();
        super.onDestroy();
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
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        Log.i(TAG, "VR surface changed: " + width + "x" + height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Log.i(TAG, "VR surface destroyed");
    }
}
