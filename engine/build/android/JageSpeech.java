// System text-to-speech for the native side (manual 04, "Text to speech"); jage build adds it with player.speech, the speech thread calls it through platform::java.
package io.jage.shell;

import android.content.Context;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.speech.tts.TextToSpeech;
import android.speech.tts.UtteranceProgressListener;
import android.speech.tts.Voice;
import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.Set;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

public final class JageSpeech extends UtteranceProgressListener implements TextToSpeech.OnInitListener {
    // The entry kinds, the numbers of speech_internal.hpp's AndroidKind.
    static final long READY = 1, INIT_FAILED = 2, START = 3, RANGE = 4, DONE = 5, STOPPED = 6, ERROR = 7, CLOSED = 8;

    private final LinkedBlockingQueue<long[]> entries = new LinkedBlockingQueue<>();
    private final HashMap<String, Voice> voices = new HashMap<>();
    private final File warmFile;
    private TextToSpeech tts;
    private boolean closed;

    // The service binds on the main looper with the application context, so a recreated activity keeps it.
    public JageSpeech(Context context) {
        final Context app = context.getApplicationContext();
        warmFile = new File(app.getCacheDir(), "jage-speech-warm.wav");
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                synchronized (JageSpeech.this) {
                    if (closed) return;
                    tts = new TextToSpeech(app, JageSpeech.this);
                    tts.setOnUtteranceProgressListener(JageSpeech.this);
                }
            }
        });
    }

    @Override
    public void onInit(int status) {
        put(status == TextToSpeech.SUCCESS ? READY : INIT_FAILED, 0, status, 0);
    }

    // One line per installed voice, the default first, then by name: name, BCP 47 language, quality, 1 when it needs the network.
    public synchronized String voices() {
        voices.clear();
        if (tts == null) return "";
        final Voice first = tts.getDefaultVoice();
        final Set<Voice> all = tts.getVoices();
        final ArrayList<Voice> rest = new ArrayList<>();
        if (all != null) {
            for (Voice v : all) {
                if (first == null || !v.getName().equals(first.getName())) rest.add(v);
            }
        }
        Collections.sort(rest, new Comparator<Voice>() {
            @Override
            public int compare(Voice a, Voice b) {
                return a.getName().compareTo(b.getName());
            }
        });
        if (first != null) rest.add(0, first);
        final StringBuilder out = new StringBuilder();
        for (Voice v : rest) {
            final Set<String> features = v.getFeatures();
            if (features != null && features.contains(TextToSpeech.Engine.KEY_FEATURE_NOT_INSTALLED)) continue;
            voices.put(v.getName(), v);
            out.append(v.getName()).append('\t').append(v.getLocale().toLanguageTag()).append('\t').append(v.getQuality()).append('\t')
                    .append(v.isNetworkConnectionRequired() ? '1' : '0').append('\n');
        }
        return out.toString();
    }

    // Speaks the text from UTF-16 index `from` as the system utterance `key`: 0 queued, -1 refused, -2 no installed voice of that name.
    public synchronized int start(long key, String text, int from, String voice, float rate, float pitch, float volume) {
        if (tts == null) return -1;
        if (voice.isEmpty()) {
            final Voice d = tts.getDefaultVoice();
            if (d != null) tts.setVoice(d);
        } else {
            final Voice v = voices.get(voice);
            if (v == null || tts.setVoice(v) != TextToSpeech.SUCCESS) return -2;
        }
        tts.setSpeechRate(rate);
        tts.setPitch(pitch);
        final Bundle params = new Bundle();
        params.putFloat(TextToSpeech.Engine.KEY_PARAM_VOLUME, volume);
        final String rest = text.substring(Math.max(0, Math.min(from, text.length())));
        return tts.speak(rest, TextToSpeech.QUEUE_FLUSH, params, Long.toString(key)) == TextToSpeech.SUCCESS ? 0 : -1;
    }

    // Synthesises one word of the voice into a file nobody reads, so its first utterance starts at once; its end comes as entries of `key`.
    public synchronized int warm(long key, String voice) {
        if (tts == null || warmFile == null) return -1;
        final Voice v = voice.isEmpty() ? tts.getDefaultVoice() : voices.get(voice);
        if (v != null) tts.setVoice(v);
        return tts.synthesizeToFile("a", new Bundle(), warmFile, Long.toString(key)) == TextToSpeech.SUCCESS ? 0 : -1;
    }

    public synchronized void stop() {
        if (tts != null) tts.stop();
    }

    // Ends the service; next() then answers CLOSED, so the native waiter returns.
    public void close() {
        synchronized (this) {
            closed = true;
            if (tts != null) tts.shutdown();
            tts = null;
            voices.clear();
        }
        put(CLOSED, 0, 0, 0);
    }

    // The next listener entry (kind, key, a, b), waiting up to `waitMs`; null when none came or the waiting thread is interrupted.
    public long[] next(long waitMs) {
        try {
            return entries.poll(waitMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            return null;
        }
    }

    @Override
    public void onStart(String id) {
        put(START, key(id), 0, 0);
    }

    @Override
    public void onRangeStart(String id, int start, int end, int frame) {
        put(RANGE, key(id), start, end);
    }

    @Override
    public void onDone(String id) {
        put(DONE, key(id), 0, 0);
    }

    @Override
    public void onStop(String id, boolean interrupted) {
        put(STOPPED, key(id), interrupted ? 1 : 0, 0);
    }

    @Override
    public void onError(String id, int code) {
        put(ERROR, key(id), code, 0);
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onError(String id) {
        put(ERROR, key(id), TextToSpeech.ERROR, 0);
    }

    private static long key(String id) {
        try {
            return Long.parseLong(id);
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private void put(long kind, long key, long a, long b) {
        entries.offer(new long[] {kind, key, a, b});
    }
}
