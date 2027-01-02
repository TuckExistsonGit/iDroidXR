// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/** Run on a JVM with HeadsetView.java, without Android. */
public final class HeadsetViewTest {
    private static void same(Object is, Object want) {
        if (!is.equals(want)) throw new AssertionError(is + " is not " + want);
    }

    private static List<String> options(HeadsetView view) {
        List<String> cmd = new ArrayList<>();
        view.options(new File("/home"), cmd);
        return cmd;
    }

    public static void main(String[] args) {
        // ikernel reads its numbers with a point, whatever the phone's language writes.
        Locale.setDefault(Locale.GERMANY);
        same(options(new HeadsetView(1440, 0.0641f, 1.376f, 1.2f)), Arrays.asList("--panel", "2880x1440@264",
                "--headset", "/home/headset", "--headset-view", "0.0641:1.3760:1.2000"));
        // What a runtime that knows nothing says, and a size of a later version.
        same(options(new HeadsetView(5000, 0, Float.NaN, -1)).get(5), "0.0630:1.2000:1.2000");
        same(new HeadsetView(5000, 0, 0, 0).mode(), "2880x1440");
        same(options(new HeadsetView(1920, 9, 9, .1f)).get(5), "0.0800:1.5000:0.8000");
        for (int eye : HeadsetView.EYES)
            if (2 * eye > 4096) throw new AssertionError("wider than ikernel's panel: " + eye);
        same(HeadsetView.inEye(.25f, 0), .5f);
        same(HeadsetView.inEye(.75f, 1), .5f);
        same(HeadsetView.inEye(.75f, 0), 1f);
        same(HeadsetView.inEye(.25f, 1), 0f);
        System.out.println("HeadsetView: boot options and eyes passed");
    }
}
