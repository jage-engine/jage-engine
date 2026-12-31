// A project class of the test game: one method with every argument type, an exception, a listener and a field (manual 28, "A project's own Java").
package com.silentfuture.testgame;

import java.util.Arrays;

public final class JavaSmoke {
    public interface Listener {
        void onValue(int v, String s);
        int answer(int q);
    }

    public static int counter = 3;

    private JavaSmoke() {}

    public static String all(boolean z, byte b, char c, short s, int i, long j, float f, double d, String text, int[] ints, String[] strings, Object o) {
        return z + "," + b + "," + c + "," + s + "," + i + "," + j + "," + f + "," + d + "," + text + "," + Arrays.toString(ints) + "," + Arrays.toString(strings) + "," + o;
    }

    public static void fail(String message) {
        throw new IllegalStateException(message);
    }

    public static int fire(Listener l, int n) {
        l.onValue(n, "ä𝄞");
        return l.answer(n / 2);
    }

    // the library jar and the app's resources reach the project's classes; the app's package is this one, so R needs no import
    public static String parts(android.content.Context context) {
        return com.silentfuture.testlib.TestLibrary.name() + " " + context.getString(R.string.testgame_name) + " " + com.silentfuture.testlib.Bulk33.m1999();
    }
}
