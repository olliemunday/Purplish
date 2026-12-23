// UNBUILT: written without an Android SDK; never compiled.
package org.purplish.rulecheck;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.widget.ScrollView;
import android.widget.TextView;

/** Runs rulecheck.c in filesDir at launch, shows its lines and logs each with tag "rulecheck". */
public class MainActivity extends Activity {
    private static final String TAG = "rulecheck";

    static {
        System.loadLibrary("rulecheck");
    }

    // The checks change the working directory and signal handlers: one run per process.
    private static boolean started;

    private TextView text;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        text = new TextView(this);
        text.setTextSize(10);
        text.setTextIsSelectable(true);
        text.setPadding(16, 16, 16, 16);
        ScrollView scroll = new ScrollView(this);
        scroll.setFitsSystemWindows(true);
        scroll.addView(text);
        setContentView(scroll);
        if (started) {
            text.setText("Already ran in this process. Force-stop the app to run again; see logcat -s rulecheck.");
            return;
        }
        started = true;
        final String dir = getFilesDir().getAbsolutePath();
        final int threads = getIntent().getIntExtra("threads", 1000);
        new Thread(() -> nativeRun(dir, threads), "rulecheck").start();
    }

    /** Called from native code, on the thread that runs nativeRun. */
    @SuppressWarnings("unused")
    private void onLine(String line) {
        Log.i(TAG, line);
        runOnUiThread(() -> text.append(line + "\n"));
    }

    private native int nativeRun(String dir, int threads);
}
