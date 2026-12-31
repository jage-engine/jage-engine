// A second activity of the project beside the shell's: it logs its start and ends.
package com.silentfuture.testgame;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;

public final class TestHome extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        Log.i("jage", "java smoke: activity " + getClass().getName() + " " + JavaSmoke.parts(this));
        finish();
    }
}
