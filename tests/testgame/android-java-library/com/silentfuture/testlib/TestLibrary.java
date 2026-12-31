// The class jar of the test game's project Java (tools/ci/check_apk.py builds it, with classes enough for a second dex file).
package com.silentfuture.testlib;

public final class TestLibrary {
    private TestLibrary() {}

    public static String name() {
        return "testlib";
    }
}
