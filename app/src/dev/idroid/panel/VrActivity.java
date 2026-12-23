// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;
import android.view.SurfaceView;
import android.view.WindowManager;

/**
 * Optional VR entry point for Quest/Horizon OS headsets.
 * Probes the OpenXR runtime via XrBridge and keeps a fullscreen SurfaceView ready for the
 * upcoming OpenXR quad/projection swapchain bridge. SettingsActivity remains MAIN/LAUNCHER.
 */
public final class VrActivity extends Activity {
    private static final String TAG = "iDroidXR";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(new SurfaceView(this));

        if (!XrBridge.isAvailable()) {
            Log.i(TAG, "OpenXR loader unavailable; falling back to MainActivity");
            fallbackToMain();
            return;
        }
        if (!XrBridge.startProbe(this)) {
            Log.w(TAG, "OpenXR instance probe failed; falling back to MainActivity");
            fallbackToMain();
        }
    }

    private void fallbackToMain() {
        startActivity(new Intent(this, MainActivity.class)
                .putExtra("continue_boot", true)
                .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP));
        finish();
    }

    @Override
    protected void onDestroy() {
        XrBridge.stopProbe();
        super.onDestroy();
    }
}
