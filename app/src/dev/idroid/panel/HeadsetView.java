// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * What visionOS is booted to draw for a headset: a square picture for each eye, side by side on
 * one panel, for the head's pose in a file shared with ikernel (kernel/headset_page.h). Chosen at
 * a boot and kept until the next. No Android in it, so a test runs it on any computer.
 */
final class HeadsetView {
    /** The keys in XrPresenter's preferences. */
    static final String IMMERSIVE = "immersive", EYE = "eye_pixels", APART = "eyes_apart",
            ACROSS = "tangent_across", UPRIGHT = "tangent_upright";
    /** An eye's picture is this many pixels across and as many high: ikernel takes a panel up to 4096. */
    static final int[] EYES = {1200, 1440, 1920};
    static final int DEFAULT_EYE = 1440;
    /** Until a headset has said its own: people's average, and about 100 degrees. */
    static final float DEFAULT_APART = 0.063f, DEFAULT_TANGENT = 1.2f;

    /** The one this process booted visionOS with last. Null: one flat picture. */
    static volatile HeadsetView booted;

    final int eye;
    final float apart, across, upright;

    HeadsetView(int eye, float apart, float across, float upright) {
        int nearest = DEFAULT_EYE;
        for (int n : EYES) if (n == eye) nearest = n;
        this.eye = nearest;
        this.apart = within(apart, 0.05f, 0.08f, DEFAULT_APART);
        // Wider than this the middle has too few pixels for what the edge is worth.
        this.across = within(across, 0.8f, 1.5f, DEFAULT_TANGENT);
        this.upright = within(upright, 0.8f, 1.5f, DEFAULT_TANGENT);
    }

    private static float within(float n, float low, float high, float otherwise) {
        return Float.isFinite(n) && n > 0 ? Math.max(low, Math.min(high, n)) : otherwise;
    }

    /** The panel with both, for gpu-host's --mode. */
    String mode() {
        return 2 * eye + "x" + eye;
    }

    void options(File home, List<String> cmd) {
        Collections.addAll(cmd, "--panel", mode() + "@264", "--headset", page(home).getPath(),
                "--headset-view", String.format(Locale.ROOT, "%.4f:%.4f:%.4f", apart, across, upright));
    }

    /** There while visionOS runs, or last ran, with a picture for each eye. */
    static File page(File home) {
        return new File(home, "headset");
    }

    /** Where in one eye's picture a place across the panel is, for the half a touch began in. */
    static float inEye(float x, int half) {
        return Math.max(0, Math.min(1, 2 * x - half));
    }
}
