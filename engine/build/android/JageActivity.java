// The activity of every JAGE game on Android; jage build keeps a "// @jage <features>" block up to "// @jage end" only when the app has all its features (manual 28, "The Java shell").
package io.jage.shell;
// @jage kiosk
import android.app.ActivityManager;
import android.app.admin.DevicePolicyManager;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.util.Log;
// @jage end
// @jage permission
import android.content.pm.PackageManager;
// @jage end
// @jage ar
import android.graphics.Point;
import android.graphics.Rect;
import android.os.Build;
import android.view.Display;
// @jage end
// @jage kiosk ar
import android.Manifest;
// @jage end

public final class JageActivity extends android.app.NativeActivity {
    private android.widget.TextView jageReader;
    public void jageAnnounce(final String text) {
        runOnUiThread(() -> {
            android.view.accessibility.AccessibilityManager manager =
                    (android.view.accessibility.AccessibilityManager)getSystemService(ACCESSIBILITY_SERVICE);
            if (isFinishing() || isDestroyed() || manager == null || !manager.isEnabled()) return;
            if (jageReader == null) {
                jageReader = new android.widget.TextView(this);
                jageReader.setTextColor(android.graphics.Color.TRANSPARENT);
                jageReader.setImportantForAccessibility(android.view.View.IMPORTANT_FOR_ACCESSIBILITY_YES);
                jageReader.setAccessibilityLiveRegion(android.view.View.ACCESSIBILITY_LIVE_REGION_POLITE);
                addContentView(jageReader, new android.view.ViewGroup.LayoutParams(1, 1));
            }
            jageReader.setText(text);
        });
    }

    // Called by the native side: an alert with one button; jageMessageBoxOpen answers true until it is dismissed.
    public void jageMessageBox(final String title, final String text) {
        jageBoxOpen = true;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                new android.app.AlertDialog.Builder(JageActivity.this)
                        .setTitle(title)
                        .setMessage(text)
                        .setCancelable(false)
                        .setPositiveButton(android.R.string.ok, null)
                        .setOnDismissListener(new android.content.DialogInterface.OnDismissListener() {
                            @Override
                            public void onDismiss(android.content.DialogInterface dialog) {
                                jageBoxOpen = false;
                            }
                        })
                        .show();
            }
        });
    }
    public boolean jageMessageBoxOpen() {
        return jageBoxOpen;
    }
    private volatile boolean jageBoxOpen;

    // Touch as the device reports it, unbatched and unresampled: a lift keeps its own position (manual 04, "Touch")
    @Override
    public void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (android.os.Build.VERSION.SDK_INT >= 30) getWindow().getDecorView().requestUnbufferedDispatch(android.view.InputDevice.SOURCE_CLASS_POINTER);
    }

    @Override
    protected void onCreate(android.os.Bundle state) {
        super.onCreate(state);
// @jage screen
        // player.keep_screen_on: lit from the first frame; the native side may clear it at run time
        getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
// @jage end
// @jage fullscreen
        // player.android_fullscreen: the game draws into the cutout and under the hidden bars
        if (android.os.Build.VERSION.SDK_INT >= 28) {
            final android.view.WindowManager.LayoutParams attributes = getWindow().getAttributes();
            attributes.layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(attributes);
        }
        jageHideBars();
// @jage end
// @jage fullscreen edges
        // player.android_edge_touches: a touch from the left or right edge reaches the game, not the back gesture
        if (android.os.Build.VERSION.SDK_INT >= 29) {
            getWindow().getDecorView().addOnLayoutChangeListener(new android.view.View.OnLayoutChangeListener() {
                @Override
                public void onLayoutChange(android.view.View view, int left, int top, int right, int bottom, int oldLeft, int oldTop, int oldRight, int oldBottom) {
                    view.setSystemGestureExclusionRects(java.util.Collections.singletonList(new android.graphics.Rect(0, 0, right - left, bottom - top)));
                }
            });
        }
// @jage end
        // The bars and the cutout the window still has reach the native side as the safe area (manual 04, "Full screen on Android")
        getWindow().getDecorView().setOnApplyWindowInsetsListener(new android.view.View.OnApplyWindowInsetsListener() {
            @Override
            public android.view.WindowInsets onApplyWindowInsets(android.view.View view, android.view.WindowInsets insets) {
                jageInsetsFrom(insets);
                return view.onApplyWindowInsets(insets);
            }
        });
        getSystemService(android.hardware.display.DisplayManager.class).registerDisplayListener(jageRotation, null);
        // Back reaches the game as Escape (manual 04, "Back"): from API 33 through this callback, below as the key the native side takes
        if (android.os.Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, new android.window.OnBackInvokedCallback() {
                @Override
                public void onBackInvoked() {
                    if (jageBackReady) jageBack();
                    else onBackPressed();
                }
            });
        }
    }
    // Registered by the native side, which sets jageBackReady; before that a Back takes the platform's default.
    private native void jageBack();
    private volatile boolean jageBackReady;
    // Called by the native side for a Back no consumer took: the platform's default, from API 31 the task moving to the back.
    public void jageBackDefault() {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                onBackPressed();
            }
        });
    }
    // Registered by the native side, which sets jageInsetsReady and calls jageInsetsAgain; pixels: left, top, right, bottom,
    // then the display's rotation (Surface.ROTATION_*) and whether the display is wider than tall.
    private native void jageInsets(int left, int top, int right, int bottom, int rotation, boolean wide);
    private volatile boolean jageInsetsReady;
    private final int[] jageInsetsLast = new int[4];
    // A turn by 180 degrees changes no insets and no configuration: the display's change brings the rotation.
    private final android.hardware.display.DisplayManager.DisplayListener jageRotation = new android.hardware.display.DisplayManager.DisplayListener() {
        @Override
        public void onDisplayAdded(int display) {}
        @Override
        public void onDisplayRemoved(int display) {}
        @Override
        public void onDisplayChanged(int display) {
            jageInsetsSend();
        }
    };
    @Override
    public void onConfigurationChanged(android.content.res.Configuration configuration) {
        super.onConfigurationChanged(configuration);
        jageInsetsSend();
    }
    @Override
    protected void onDestroy() {
        getSystemService(android.hardware.display.DisplayManager.class).unregisterDisplayListener(jageRotation);
        super.onDestroy();
    }
    public void jageInsetsAgain() {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                getWindow().getDecorView().requestApplyInsets();
            }
        });
    }
    @SuppressWarnings("deprecation")
    private void jageInsetsFrom(android.view.WindowInsets insets) {
        int left, top, right, bottom;
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            final android.graphics.Insets i = insets.getInsets(android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            left = i.left;
            top = i.top;
            right = i.right;
            bottom = i.bottom;
        } else {
            left = insets.getSystemWindowInsetLeft();
            top = insets.getSystemWindowInsetTop();
            right = insets.getSystemWindowInsetRight();
            bottom = insets.getSystemWindowInsetBottom();
            if (android.os.Build.VERSION.SDK_INT >= 28 && insets.getDisplayCutout() != null) {
                final android.view.DisplayCutout cutout = insets.getDisplayCutout();
                left = Math.max(left, cutout.getSafeInsetLeft());
                top = Math.max(top, cutout.getSafeInsetTop());
                right = Math.max(right, cutout.getSafeInsetRight());
                bottom = Math.max(bottom, cutout.getSafeInsetBottom());
            }
        }
        jageInsetsLast[0] = left;
        jageInsetsLast[1] = top;
        jageInsetsLast[2] = right;
        jageInsetsLast[3] = bottom;
        jageInsetsSend();
    }
    @SuppressWarnings("deprecation")
    private void jageInsetsSend() {
        final android.view.Display display = getWindow().getDecorView().getDisplay();
        if (!jageInsetsReady || display == null) return;
        final android.util.DisplayMetrics metrics = new android.util.DisplayMetrics();
        display.getRealMetrics(metrics);
        jageInsets(jageInsetsLast[0], jageInsetsLast[1], jageInsetsLast[2], jageInsetsLast[3], display.getRotation(), metrics.widthPixels > metrics.heightPixels);
    }

    @Override
    protected void onResume() {
        super.onResume();
// @jage fullscreen
        jageHideBars();
// @jage end
// @jage kiosk
        jageLockTask();
// @jage end
    }
// @jage fullscreen

    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) jageHideBars();
    }

    // Both bars hidden; a swipe from an edge shows them for a moment.
    @SuppressWarnings("deprecation")
    private void jageHideBars() {
        final android.view.Window window = getWindow();
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false);
            final android.view.WindowInsetsController bars = window.getInsetsController();
            if (bars == null) return;
            bars.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            bars.hide(android.view.WindowInsets.Type.systemBars());
            return;
        }
        window.getDecorView().setSystemUiVisibility(android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | android.view.View.SYSTEM_UI_FLAG_FULLSCREEN | android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }
// @jage end
// @jage kiosk
    private static boolean nonOwnerLogged;

    private void jageLockTask() {
        DevicePolicyManager policy = getSystemService(DevicePolicyManager.class);
        if (!policy.isDeviceOwnerApp(getPackageName())) {
            if (!nonOwnerLogged) {
                Log.i("jage", "Kiosk: app is not device owner; starting normally");
                nonOwnerLogged = true;
            }
            return;
        }
        ComponentName admin = new ComponentName(this, JageDeviceAdminReceiver.class);
// @jage kiosk ar
        // the owner grants the AR camera itself, so no permission dialog meets lock task
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED
                && (Build.VERSION.SDK_INT < Build.VERSION_CODES.S || policy.canAdminGrantSensorsPermissions())) {
            policy.setPermissionGrantState(admin, getPackageName(), Manifest.permission.CAMERA, DevicePolicyManager.PERMISSION_GRANT_STATE_GRANTED);
        }
// @jage end
        policy.setLockTaskPackages(admin, new String[] {getPackageName()});
        IntentFilter home = new IntentFilter(Intent.ACTION_MAIN);
        home.addCategory(Intent.CATEGORY_HOME);
        home.addCategory(Intent.CATEGORY_DEFAULT);
        policy.addPersistentPreferredActivity(admin, home, new ComponentName(this, JageActivity.class));
        ActivityManager activity = getSystemService(ActivityManager.class);
        if (activity.getLockTaskModeState() != ActivityManager.LOCK_TASK_MODE_LOCKED) {
            startLockTask();
        }
    }
// @jage end
// @jage permission

    private static final int PERMISSION_REQUEST = 0x51F0;
    private volatile String jageAsked;
    private volatile int jageAnswer = -1;

    // Called by the native side: 1 granted, 0 refused, -1 asked and not answered; one dialog per activity unless the system cancels it.
    public int jagePermission(String permission) {
        if (checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED) return 1;
        if (permission.equals(jageAsked)) return jageAnswer;
        jageAnswer = -1;
        jageAsked = permission;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                requestPermissions(new String[] {permission}, PERMISSION_REQUEST);
            }
        });
        return -1;
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(code, permissions, results);
        if (code != PERMISSION_REQUEST) return;
        if (results.length == 0) {
            jageAsked = null;
            return;
        }
        jageAnswer = results[0] == PackageManager.PERMISSION_GRANTED ? 1 : 0;
    }
// @jage end
// @jage ar

    // Called by the native side: the display's rotation (Surface.ROTATION_*) and the window's size in pixels.
    @SuppressWarnings("deprecation")
    public int[] jageDisplay() {
        if (Build.VERSION.SDK_INT < 30) {
            final Display display = getWindowManager().getDefaultDisplay();
            final Point size = new Point();
            display.getRealSize(size);
            return new int[] {display.getRotation(), size.x, size.y};
        }
        final Rect bounds = getWindowManager().getCurrentWindowMetrics().getBounds();
        return new int[] {getDisplay().getRotation(), bounds.width(), bounds.height()};
    }
// @jage end
}
