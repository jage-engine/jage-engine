// A receiver of the project: the device smoke sends it the test action and reads its line from logcat.
package com.silentfuture.testgame;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

public final class TestReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        Log.i("jage", "java smoke: receiver " + intent.getAction() + " " + JavaSmoke.parts(context) + " " + JavaSmoke.all(true, (byte) -7, 'ä', (short) -300, 70000, 5000000000L, 1.5f, 2.25, "ä𝄞", new int[] {1, 2, 3}, new String[] {"a", "b"}, null));
    }
}
