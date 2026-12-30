package org.purplish.app;

import android.content.Intent;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.speech.RecognitionService;
import android.speech.RecognizerIntent;
import android.speech.SpeechRecognizer;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;

/**
 * Debug builds: a speech recognition service for Speech.java on an emulator, which has none. It keeps the sound it got in
 * files/log/speech.pcm and "understands" the text of files/speech.txt; "microphone" there makes it one that does not
 * take the sound, "slow <text>" one that needs 5 s to begin. To use it: adb shell settings put secure voice_recognition_service org.purplish.app/.TestSpeechService
 */
public class TestSpeechService extends RecognitionService {
    @Override
    protected void onStartListening(Intent intent, Callback callback) {
        ParcelFileDescriptor from = intent.getParcelableExtra(RecognizerIntent.EXTRA_AUDIO_SOURCE, ParcelFileDescriptor.class);
        new Thread(() -> {
            try {
                File say = new File(getFilesDir(), "speech.txt");
                String text = say.isFile() ? new String(Files.readAllBytes(say.toPath()), StandardCharsets.UTF_8).trim() : "";
                if (text.startsWith("slow ")) {
                    Thread.sleep(5000);
                    text = text.substring(5);
                }
                callback.readyForSpeech(new Bundle());
                if (from == null || text.equals("microphone")) return;
                try (InputStream in = new ParcelFileDescriptor.AutoCloseInputStream(from);
                     OutputStream out = new FileOutputStream(new File(getFilesDir(), "log/speech.pcm"))) {
                    Guest.copy(in, out);
                }
                if (text.isEmpty()) {
                    callback.error(SpeechRecognizer.ERROR_NO_MATCH);
                    return;
                }
                Bundle b = new Bundle();
                b.putStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION, new ArrayList<>(List.of(text)));
                callback.results(b);
            } catch (Exception e) {
                try {
                    callback.error(SpeechRecognizer.ERROR_CLIENT);
                } catch (RemoteException gone) {
                    // nobody asks any more
                }
            }
        }, "test speech").start();
    }

    @Override protected void onStopListening(Callback callback) {}
    @Override protected void onCancel(Callback callback) {}
}
