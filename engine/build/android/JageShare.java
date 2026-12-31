// The photo gallery and the share sheet for the native side (manual 04, "Gallery and share sheet"); jage build adds it with player.share.
package io.jage.shell;

import android.app.Activity;
import android.app.Application;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.MediaScannerConnection;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.MediaStore;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayDeque;
import java.util.ArrayList;

public final class JageShare {
    // The outcomes, the numbers of platform::share::Outcome.
    static final int SAVED = 0, SHARED = 1, DISMISSED = 2, DENIED = 3, FAILED = 4;
    // How long after the app is back without a chosen target the sheet counts as dismissed.
    private static final long DISMISS_DELAY_MS = 800;

    private static final ArrayDeque<String> results = new ArrayDeque<>();
    private static BroadcastReceiver chosenReceiver;
    private static long sheetId;
    private static boolean sheetDecided;

    private JageShare() {}

    static synchronized void post(long id, int outcome, String detail) {
        results.add(id + "\t" + outcome + "\t" + (detail == null ? "" : detail.replace('\n', ' ')));
    }

    // Called by the native side at each poll: the oldest "id<TAB>outcome<TAB>detail", null when none.
    public static synchronized String take() {
        return results.poll();
    }

    // Called by the native side: copies the file into the gallery (into the album's folder when album is not empty) on a worker thread and posts SAVED with the item's URI.
    public static void save(final Activity activity, final long id, final String path, final String name, final String mime, final String album, final boolean video) {
        final Context context = activity.getApplicationContext();
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    final String folder = album == null || album.isEmpty() ? null : album;
                    if (Build.VERSION.SDK_INT >= 29) saveScoped(context, id, path, name, mime, folder, video);
                    else saveLegacy(context, id, path, name, mime, folder, video);
                } catch (Exception e) {
                    post(id, FAILED, e.toString());
                }
            }
        }, "jage-gallery").start();
    }

    private static void saveScoped(Context context, long id, String path, String name, String mime, String album, boolean video) throws IOException {
        final ContentResolver resolver = context.getContentResolver();
        final Uri collection = video ? MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
                                     : MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
        final ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
        values.put(MediaStore.MediaColumns.MIME_TYPE, mime);
        final String top = video ? Environment.DIRECTORY_MOVIES : Environment.DIRECTORY_PICTURES;
        values.put(MediaStore.MediaColumns.RELATIVE_PATH, album == null ? top : top + "/" + album);
        values.put(MediaStore.MediaColumns.IS_PENDING, 1);
        final Uri item = resolver.insert(collection, values);
        if (item == null) {
            post(id, FAILED, "MediaStore refused the new item");
            return;
        }
        try (InputStream in = new FileInputStream(path); OutputStream out = resolver.openOutputStream(item)) {
            if (out == null) throw new IOException("MediaStore opened no stream for " + item);
            copy(in, out);
        } catch (IOException e) {
            resolver.delete(item, null, null);
            throw e;
        }
        values.clear();
        values.put(MediaStore.MediaColumns.IS_PENDING, 0);
        resolver.update(item, values, null, null);
        post(id, SAVED, item.toString());
    }

    @SuppressWarnings("deprecation")
    private static void saveLegacy(Context context, final long id, String path, String name, String mime, String album, boolean video) throws IOException {
        final File top = Environment.getExternalStoragePublicDirectory(video ? Environment.DIRECTORY_MOVIES : Environment.DIRECTORY_PICTURES);
        final File folder = album == null ? top : new File(top, album);
        if (!folder.isDirectory() && !folder.mkdirs()) throw new IOException("no folder " + folder);
        final int dot = name.lastIndexOf('.');
        final String stem = dot > 0 ? name.substring(0, dot) : name, extension = dot > 0 ? name.substring(dot) : "";
        File target = new File(folder, name);
        for (int n = 1; target.exists(); ++n) target = new File(folder, stem + " (" + n + ")" + extension);
        try (InputStream in = new FileInputStream(path); OutputStream out = new FileOutputStream(target)) {
            copy(in, out);
        }
        MediaScannerConnection.scanFile(context, new String[] {target.getAbsolutePath()}, new String[] {mime}, new MediaScannerConnection.OnScanCompletedListener() {
            @Override
            public void onScanCompleted(String scanned, Uri uri) {
                post(id, SAVED, uri != null ? uri.toString() : scanned);
            }
        });
    }

    // Called by the native side: copies the files where JageShareProvider serves them, then opens the system's chooser.
    public static void share(final Activity activity, final long id, final String subject, final String text, final String[] paths, final String[] mimes) {
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    final Intent send = sendIntent(activity, id, subject, text, paths, mimes);
                    activity.runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            try {
                                choose(activity, id, send);
                            } catch (Exception e) {
                                post(id, FAILED, e.toString());
                            }
                        }
                    });
                } catch (Exception e) {
                    post(id, FAILED, e.toString());
                }
            }
        }, "jage-share").start();
    }

    private static Intent sendIntent(Activity activity, long id, String subject, String text, String[] paths, String[] mimes) throws IOException {
        final File root = new File(activity.getCacheDir(), JageShareProvider.FOLDER);
        final File folder = new File(root, Long.toString(id));
        removeOld(root);
        if (!folder.isDirectory() && !folder.mkdirs()) throw new IOException("no folder " + folder);
        final ArrayList<Uri> uris = new ArrayList<>();
        String type = null;
        for (int i = 0; i < paths.length; ++i) {
            final File source = new File(paths[i]);
            final File copy = new File(folder, i + "-" + source.getName());
            try (InputStream in = new FileInputStream(source); OutputStream out = new FileOutputStream(copy)) {
                copy(in, out);
            }
            uris.add(JageShareProvider.uri(activity, id, copy.getName()));
            type = type == null ? mimes[i] : commonType(type, mimes[i]);
        }
        final Intent send = new Intent(uris.size() > 1 ? Intent.ACTION_SEND_MULTIPLE : Intent.ACTION_SEND);
        send.setType(type == null ? "text/plain" : type);
        if (!subject.isEmpty()) send.putExtra(Intent.EXTRA_SUBJECT, subject);
        if (!text.isEmpty()) send.putExtra(Intent.EXTRA_TEXT, text);
        if (uris.size() == 1) send.putExtra(Intent.EXTRA_STREAM, uris.get(0));
        else if (uris.size() > 1) send.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
        if (!uris.isEmpty()) {
            final ClipData clip = ClipData.newRawUri("", uris.get(0));
            for (int i = 1; i < uris.size(); ++i) clip.addItem(new ClipData.Item(uris.get(i)));
            send.setClipData(clip);
            send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }
        return send;
    }

    private static String commonType(String a, String b) {
        if (a.equals(b)) return a;
        final int sa = a.indexOf('/'), sb = b.indexOf('/');
        if (sa > 0 && sa == sb && a.regionMatches(0, b, 0, sa)) return a.substring(0, sa) + "/*";
        return "*/*";
    }

    // The files of earlier sheets: the targets read them while their sheet is open, so they go when the next one opens.
    private static void removeOld(File root) {
        final File[] old = root.listFiles();
        if (old == null) return;
        for (File folder : old) {
            final File[] files = folder.listFiles();
            if (files != null) for (File f : files) f.delete();
            folder.delete();
        }
    }

    // Main thread: the chooser reports the target the user picked through a broadcast to this app; coming back without one is a dismissal.
    @SuppressWarnings("deprecation")
    private static void choose(final Activity activity, final long id, Intent send) {
        final String action = activity.getPackageName() + ".JAGE_SHARE_CHOSEN";
        if (chosenReceiver == null) {
            chosenReceiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context context, Intent intent) {
                    final ComponentName target = intent.getParcelableExtra(Intent.EXTRA_CHOSEN_COMPONENT);
                    decide(intent.getLongExtra("jage.id", 0), SHARED, target != null ? target.flattenToShortString() : "");
                }
            };
            final IntentFilter filter = new IntentFilter(action);
            if (Build.VERSION.SDK_INT >= 33) activity.getApplicationContext().registerReceiver(chosenReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
            else activity.getApplicationContext().registerReceiver(chosenReceiver, filter);
        }
        final Intent chosen = new Intent(action).setPackage(activity.getPackageName()).putExtra("jage.id", id);
        final int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
        final PendingIntent callback = PendingIntent.getBroadcast(activity, (int) id, chosen, flags);
        synchronized (JageShare.class) {
            sheetId = id;
            sheetDecided = false;
        }
        watchReturn(activity, id);
        activity.startActivity(Intent.createChooser(send, null, callback.getIntentSender()));
    }

    private static synchronized void decide(long id, int outcome, String detail) {
        if (id != sheetId || sheetDecided) return;
        sheetDecided = true;
        post(id, outcome, detail);
    }

    // The activity's next pause and resume: back without a chosen target after DISMISS_DELAY_MS reads as DISMISSED.
    private static void watchReturn(final Activity activity, final long id) {
        final Application app = activity.getApplication();
        final Handler main = new Handler(Looper.getMainLooper());
        app.registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            private boolean paused;

            @Override
            public void onActivityPaused(Activity a) {
                if (a == activity) paused = true;
            }

            @Override
            public void onActivityResumed(Activity a) {
                if (!paused) return;
                app.unregisterActivityLifecycleCallbacks(this);
                main.postDelayed(new Runnable() {
                    @Override
                    public void run() {
                        decide(id, DISMISSED, "");
                    }
                }, DISMISS_DELAY_MS);
            }

            @Override
            public void onActivityCreated(Activity a, Bundle state) {}

            @Override
            public void onActivityStarted(Activity a) {}

            @Override
            public void onActivityStopped(Activity a) {}

            @Override
            public void onActivitySaveInstanceState(Activity a, Bundle state) {}

            @Override
            public void onActivityDestroyed(Activity a) {}
        });
    }

    private static void copy(InputStream in, OutputStream out) throws IOException {
        final byte[] buffer = new byte[1 << 16];
        for (int n; (n = in.read(buffer)) > 0;) out.write(buffer, 0, n);
    }
}
