// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;

/**
 * Runtime-loaded OpenXR probe, Vulkan quad swapchain, head pose, and XR_EXT_hand_tracking
 * bridge backed by app/jni/xr.c inside libidroidpanel.so.
 * Safe to call on devices without an OpenXR runtime (returns false without throwing).
 */
final class XrBridge {
    static final int HAND_LEFT = 0;
    static final int HAND_RIGHT = 1;
    static final int HAND_JOINT_COUNT = 26;
    static final int HAND_JOINT_FLOATS = 8; /* px, py, pz, qx, qy, qz, qw, radius */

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

    static boolean hasHandTracking() {
        return LOADED && nativeHasHandTracking();
    }

    static boolean hasVulkanEnable() {
        return LOADED && nativeHasVulkanEnable();
    }

    static long getSystemId() {
        return LOADED ? nativeGetSystemId() : 0L;
    }

    /** Returns [px, py, pz, qx, qy, qz, qw] in LOCAL space, or null when unavailable. */
    static float[] getHeadPose() {
        if (!LOADED) return null;
        float[] out = new float[7];
        return nativeGetHeadPose(out) ? out : null;
    }

    /** Returns 26 joints * 8 floats ([px,py,pz,qx,qy,qz,qw,radius]), or null when inactive. */
    static float[] getHandJoints(int hand) {
        if (!LOADED || (hand != HAND_LEFT && hand != HAND_RIGHT)) return null;
        float[] out = new float[HAND_JOINT_COUNT * HAND_JOINT_FLOATS];
        return nativeGetHandJoints(hand, out) ? out : null;
    }

    /** Returns [distanceMeters, strength0to1], or null when thumb/index tips are untracked. */
    static float[] getPinchState(int hand) {
        if (!LOADED || (hand != HAND_LEFT && hand != HAND_RIGHT)) return null;
        float[] out = new float[2];
        return nativeGetPinchState(hand, out) ? out : null;
    }

    /** Returns [width, height, stride, format] of the staged AHardwareBuffer, or null. */
    static int[] getStagedFrameInfo() {
        if (!LOADED) return null;
        int[] out = new int[4];
        return nativeGetStagedFrameInfo(out) ? out : null;
    }

    private static native boolean nativeIsAvailable();
    private static native boolean nativeStartProbe(Activity activity);
    private static native void nativeStopProbe();
    private static native boolean nativeIsSessionActive();
    private static native boolean nativeHasHandTracking();
    private static native boolean nativeHasVulkanEnable();
    private static native long nativeGetSystemId();
    private static native boolean nativeGetHeadPose(float[] outPose);
    private static native boolean nativeGetHandJoints(int hand, float[] outJoints);
    private static native boolean nativeGetPinchState(int hand, float[] outState);
    private static native boolean nativeGetStagedFrameInfo(int[] outInfo);
}
