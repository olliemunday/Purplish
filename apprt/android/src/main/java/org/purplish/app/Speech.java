package org.purplish.app;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.media.AudioFormat;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.speech.RecognitionListener;
import android.speech.RecognizerIntent;
import android.speech.SpeechRecognizer;
import android.util.Log;
import android.widget.Toast;

import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Siri's ears: gives what the user said to iOS to this device's speech recognition and the words back (app.h speech_*).
 * iOS has recorded it already, so the recognizer gets the sound through a pipe and never opens the microphone; that
 * needs Android 13. As in the iPhone app the recognizer on the device is used when there is one, else the one that
 * may ask a server, which the user is told once.
 */
final class Speech {
    private static final int RATE = 16000, PIPE = 65536;   // bytes a pipe takes with nobody reading
    private final Context context;
    private final Handler main = new Handler(Looper.getMainLooper());
    private boolean told;   // main thread: that there is no recognizer, once per run of iOS

    private static final class Heard {
        final String text, error;
        final int code;   // SpeechRecognizer.ERROR_*, 0: none

        Heard(String text, String error, int code) {
            this.text = text;
            this.error = error;
            this.code = code;
        }
    }

    static void start(Context c) {
        Thread t = new Thread(new Speech(c)::run, "speech");
        t.setDaemon(true);
        t.start();
    }

    private Speech(Context c) { context = c; }

    private void run() {
        try {
            for (;;) {
                long id = CoreService.nativeSpeechWait();
                if (id == 0) {
                    Thread.sleep(500);
                    continue;
                }
                Heard h;
                try {
                    h = hear(id, CoreService.nativeSpeechPcm(id));
                } catch (IOException | RuntimeException e) {
                    h = new Heard("", "" + e, 0);
                }
                Log.i(CoreService.TAG, "speech: " + (h.text.isEmpty() ? h.error : h.text.length() + " characters"));
                CoreService.nativeSpeechHeard(id, (h.text + "\0").getBytes(StandardCharsets.UTF_8), h.error);
            }
        } catch (InterruptedException e) {
            // the process ends
        }
    }

    private Heard hear(long id, short[] pcm) throws IOException, InterruptedException {
        if (pcm == null || pcm.length == 0) return new Heard("", "no sound", 0);
        if (Build.VERSION.SDK_INT < 33) {
            tell("Siri can hear you on Android 13 and later.");
            return new Heard("", "needs Android 13", 0);
        }
        if (SpeechRecognizer.isOnDeviceRecognitionAvailable(context)) {
            Heard h = ask(id, pcm, true);
            if (h.code != SpeechRecognizer.ERROR_LANGUAGE_NOT_SUPPORTED && h.code != SpeechRecognizer.ERROR_LANGUAGE_UNAVAILABLE) return h;
            Log.i(CoreService.TAG, "speech: no English on this device");
        }
        if (!SpeechRecognizer.isRecognitionAvailable(context)) {
            tell("Siri needs a speech recognition service. This device has none.");
            return new Heard("", "no speech recognition on this device", 0);
        }
        SharedPreferences kept = context.getSharedPreferences("speech", Context.MODE_PRIVATE);
        if (!kept.getBoolean("told", false)) {
            kept.edit().putBoolean("told", true).apply();
            main.post(() -> Toast.makeText(context, "Siri uses this device's speech service, which may send what you say "
                    + "to its maker.", Toast.LENGTH_LONG).show());
        }
        return ask(id, pcm, false);
    }

    private void tell(String what) {
        main.post(() -> {
            if (!told) Toast.makeText(context, what, Toast.LENGTH_LONG).show();
            told = true;
        });
    }

    /** One try. On the speech thread; the recognizer lives on the main thread, and the pipe is filled by a third. */
    private Heard ask(long id, short[] pcm, boolean here) throws IOException, InterruptedException {
        // Quiet after the last word, so that the recognizer sees its end; and more than the pipe holds by itself, so
        // that the count below shows whether anybody read it.
        int samples = Math.max(pcm.length + RATE, PIPE);
        ByteBuffer sound = ByteBuffer.allocate(samples * 2).order(ByteOrder.LITTLE_ENDIAN);
        sound.asShortBuffer().put(pcm);
        ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
        AtomicInteger sent = new AtomicInteger();
        Thread writer = new Thread(() -> {
            try (OutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(pipe[1])) {
                for (int at = 0; at < sound.capacity(); at += 4096) {
                    int n = Math.min(4096, sound.capacity() - at);
                    out.write(sound.array(), at, n);
                    sent.addAndGet(n);
                }
            } catch (IOException e) {
                // the recognizer has heard enough
            }
        }, "speech pipe");

        CountDownLatch done = new CountDownLatch(1);
        AtomicReference<Heard> heard = new AtomicReference<>();
        AtomicLong ready = new AtomicLong();   // when it began to listen
        AtomicReference<String> partly = new AtomicReference<>("");
        AtomicReference<SpeechRecognizer> made = new AtomicReference<>();
        AtomicBoolean over = new AtomicBoolean();   // main thread
        main.post(() -> {
            if (over.get()) return;
            try {
                SpeechRecognizer r = here ? SpeechRecognizer.createOnDeviceSpeechRecognizer(context)
                        : SpeechRecognizer.createSpeechRecognizer(context);
                made.set(r);
                r.setRecognitionListener(new Listener() {
                    @Override public void onReadyForSpeech(Bundle b) { ready.compareAndSet(0, System.nanoTime()); }
                    @Override public void onResults(Bundle b) { end(new Heard(first(b), "nothing understood", 0)); }
                    @Override public void onPartialResults(Bundle b) { if (!first(b).isEmpty()) partly.set(first(b)); }
                    @Override public void onError(int code) { end(new Heard(partly.get(), "error " + code, code)); }
                    private void end(Heard h) {
                        heard.compareAndSet(null, h);
                        done.countDown();
                    }
                });
                r.startListening(new Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH)
                        .putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
                        .putExtra(RecognizerIntent.EXTRA_LANGUAGE, "en-US")
                        .putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, context.getPackageName())
                        .putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
                        .putExtra(RecognizerIntent.EXTRA_AUDIO_SOURCE, pipe[0])
                        .putExtra(RecognizerIntent.EXTRA_AUDIO_SOURCE_CHANNEL_COUNT, 1)
                        .putExtra(RecognizerIntent.EXTRA_AUDIO_SOURCE_ENCODING, AudioFormat.ENCODING_PCM_16BIT)
                        .putExtra(RecognizerIntent.EXTRA_AUDIO_SOURCE_SAMPLING_RATE, RATE));
            } catch (RuntimeException e) {
                heard.compareAndSet(null, new Heard("", "" + e, 0));
                done.countDown();
            }
        });
        writer.start();
        try {
            // One that does not know the pipe would listen to the microphone instead: not that. It may take its time
            // to begin, though: the first use loads a model.
            long start = System.nanoTime();
            while (!done.await(100, TimeUnit.MILLISECONDS)) {
                if (!CoreService.nativeSpeechWanted(id)) return new Heard("", "too late", 0);
                long now = System.nanoTime(), since = ready.get();
                if (sent.get() <= PIPE && (since != 0 ? now - since > 3_000_000_000L : now - start > 10_000_000_000L)) break;
            }
            Heard h = heard.get();
            if (h != null && h.code != 0 && h.text.isEmpty()) return h;
            if (sent.get() <= PIPE) return new Heard("", "the speech recognition here only listens to the microphone", 0);
            return h;
        } finally {
            main.post(() -> {
                over.set(true);
                SpeechRecognizer r = made.get();
                if (r != null) r.destroy();   // ends a recognition that still runs
                try {
                    pipe[0].close();
                } catch (IOException e) {
                    Log.w(CoreService.TAG, "speech: " + e);
                }
            });
        }
    }

    private static String first(Bundle b) {
        ArrayList<String> all = b == null ? null : b.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION);
        return all == null || all.isEmpty() || all.get(0) == null ? "" : all.get(0);
    }

    private abstract static class Listener implements RecognitionListener {
        @Override public void onBeginningOfSpeech() {}
        @Override public void onRmsChanged(float db) {}
        @Override public void onBufferReceived(byte[] b) {}
        @Override public void onEndOfSpeech() {}
        @Override public void onEvent(int type, Bundle b) {}
    }
}
