// The device's vibrator for the native side (manual 04, "Device haptics"); jage build adds it and the VIBRATE permission with player.haptics.
package io.jage.shell;

import android.app.Activity;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.provider.Settings;

public final class JageHaptics {
    // The kinds and styles, the numbers of platform::haptics::Kind, Impact and Notification.
    static final int IMPACT = 0, SELECTION = 1, NOTIFICATION = 2, VIBRATE = 3;
    static final int LIGHT = 0, MEDIUM = 1, HEAVY = 2;
    static final int SUCCESS = 0, WARNING = 1, ERROR = 2;
    // state's bits
    static final int HAS_VIBRATOR = 1, FEEDBACK_OFF = 2;

    private static Context context;
    private static Vibrator vibrator;
    private static Handler handler;

    private JageHaptics() {}

    // Called by the native side before each effect: HAS_VIBRATOR, and FEEDBACK_OFF while the system's touch-feedback setting is off.
    @SuppressWarnings("deprecation")
    public static synchronized int state(final Activity activity) {
        if (context == null) {
            context = activity.getApplicationContext();
            if (Build.VERSION.SDK_INT >= 31) {
                final VibratorManager manager = (VibratorManager) context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                vibrator = manager == null ? null : manager.getDefaultVibrator();
            } else {
                vibrator = (Vibrator) context.getSystemService(Context.VIBRATOR_SERVICE);
            }
            final HandlerThread thread = new HandlerThread("jage-haptics");
            thread.start();
            handler = new Handler(thread.getLooper());
        }
        if (vibrator == null || !vibrator.hasVibrator()) return 0;
        final boolean on = Settings.System.getInt(context.getContentResolver(), Settings.System.HAPTIC_FEEDBACK_ENABLED, 1) != 0;
        return HAS_VIBRATOR | (on ? 0 : FEEDBACK_OFF);
    }

    // Called by the native side: the effect on the haptics thread, so the frame never waits for the vibrator service.
    public static void play(final int kind, final int style, final int ms) {
        final Handler h;
        final Vibrator v;
        synchronized (JageHaptics.class) {
            h = handler;
            v = vibrator;
        }
        if (h == null || v == null) return;
        h.post(new Runnable() {
            @Override
            public void run() {
                try {
                    drive(v, kind, style, ms);
                } catch (RuntimeException e) {
                    android.util.Log.w("jage", "JageHaptics: " + e);
                }
            }
        });
    }

    @SuppressWarnings("deprecation")
    private static void drive(final Vibrator v, final int kind, final int style, final int ms) {
        final long[] pattern = pattern(kind, style);
        if (Build.VERSION.SDK_INT < 26) {
            if (kind == VIBRATE) v.vibrate(ms);
            else if (pattern != null) v.vibrate(pattern, -1);
            else v.vibrate(oneShotMs(kind, style));
            return;
        }
        final VibrationEffect effect;
        if (kind == VIBRATE) {
            effect = VibrationEffect.createOneShot(ms, VibrationEffect.DEFAULT_AMPLITUDE);
        } else if (Build.VERSION.SDK_INT >= 29 && predefined(kind, style) >= 0) {
            effect = VibrationEffect.createPredefined(predefined(kind, style));
        } else if (pattern != null) {
            effect = VibrationEffect.createWaveform(pattern, -1);
        } else {
            effect = VibrationEffect.createOneShot(oneShotMs(kind, style), v.hasAmplitudeControl() ? amplitude(kind, style) : VibrationEffect.DEFAULT_AMPLITUDE);
        }
        if (Build.VERSION.SDK_INT >= 33 && kind != VIBRATE) v.vibrate(effect, VibrationAttributes.createForUsage(VibrationAttributes.USAGE_TOUCH));
        else v.vibrate(effect);
    }

    // Android 10 and newer: the device's own tuned clicks; -1 where none fits.
    private static int predefined(final int kind, final int style) {
        if (kind == SELECTION) return VibrationEffect.EFFECT_TICK;
        if (kind == IMPACT) return style == LIGHT ? VibrationEffect.EFFECT_TICK : style == HEAVY ? VibrationEffect.EFFECT_HEAVY_CLICK : VibrationEffect.EFFECT_CLICK;
        if (kind == NOTIFICATION && style == SUCCESS) return VibrationEffect.EFFECT_DOUBLE_CLICK;
        if (kind == NOTIFICATION && style == WARNING) return VibrationEffect.EFFECT_HEAVY_CLICK;
        return -1;
    }

    // Off and on times in milliseconds for the effects made of several pulses; null for one pulse.
    private static long[] pattern(final int kind, final int style) {
        if (kind != NOTIFICATION) return null;
        if (style == SUCCESS) return new long[] {0, 20, 60, 20};
        if (style == ERROR) return new long[] {0, 40, 60, 40, 60, 40};
        return null;
    }

    private static long oneShotMs(final int kind, final int style) {
        if (kind == SELECTION) return 8;
        if (kind == NOTIFICATION) return 40;
        return style == LIGHT ? 10 : style == HEAVY ? 30 : 20;
    }

    private static int amplitude(final int kind, final int style) {
        if (kind == SELECTION) return 60;
        if (kind == NOTIFICATION) return 255;
        return style == LIGHT ? 80 : style == HEAVY ? 255 : 150;
    }
}
