// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;

/**
 * Runtime-loaded OpenXR probe/session bridge backed by app/jni/xr.c inside libidroidpanel.so.
 * Safe to call on devices without an OpenXR runtime (returns false without throwing).
 */
final class XrBridge {
    private static final boolean LOADED;

    static {
        boolean ok = false;
        try {
            System.loadLibrary("idroidpanel");
            ok = true;
        } catch (UnsatisfiedLinkError ignored) {
            ok = false;
        }
        LOADED = ok;
    }

    private XrBridge() {}

    static boolean isAvailable() {
        return LOADED && nativeIsAvailable();
    }

    static boolean startProbe(Activity activity) {
        return LOADED && activity != null && nativeStartProbe(activity);
    }

    static void stopProbe() {
        if (LOADED) nativeStopProbe();
    }

    static boolean isSessionActive() {
        return LOADED && nativeIsSessionActive();
    }

    private static native boolean nativeIsAvailable();
    private static native boolean nativeStartProbe(Activity activity);
    private static native void nativeStopProbe();
    private static native boolean nativeIsSessionActive();
}
