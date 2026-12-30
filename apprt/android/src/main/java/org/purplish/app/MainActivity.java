package org.purplish.app;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.Log;
import android.view.Gravity;
import android.view.Surface;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.List;

/**
 * The test screen until the app's UI comes: it reaches the core through ICore alone, shows its screen, and says whether
 * it runs and how it ended.
 *
 * Intent extras (debuggable builds only), besides the ones CoreService takes:
 *   start (boolean)   start the core with these extras ("args" alone also does); "api" is on unless it says not
 *   stop (boolean)    shut it down
 *   view (boolean)    false: give the core no Surface
 *   do                "force", "status", "button:N" or "install:FILE" ("@files@" is files/)
 *   tool              a job of the package tool (ToolService)
 */
public class MainActivity extends Activity implements FrameView.Core {
    private static final int TOOL_POLL_MS = 700;

    private final Handler main = new Handler(Looper.getMainLooper());
    private TextView status, toolView;
    private long toolSince;   // when a job of the package tool was started (0: none is watched)
    private FrameView screen;
    private boolean bound, visible, lost, view = true;
    private ICore core;
    private Bundle toStart;   // a start that waits for the binder
    private String toDo;      // a "do" that waits for it
    private boolean toStop;
    private int saidStarted, runPid;   // the process last said to run, and the one of the run being watched
    private String said = "", sawState = "";

    private final ICoreListener listener = new ICoreListener.Stub() {
        @Override
        public void changed(String s) {
            main.post(() -> update(s));
        }
    };

    private final ServiceConnection connection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder service) {
            core = ICore.Stub.asInterface(service);
            lost = false;
            connected();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            // Android makes the service anew by itself, but puts it off more and more (30 minutes seen) when its
            // process has died a few times. A new bind from an app in front does it at once.
            core = null;
            lost = true;
            // The Surface still counts the dead process as the one drawing into it, and refuses the next one
            // ("already connected"): drop it, and connected() has a new one made.
            screen.setVisibility(View.GONE);
            if (visible) rebind();
        }

        @Override
        public void onBindingDied(ComponentName name) {
            onServiceDisconnected(name);
        }
    };

    private final Runnable polling = new Runnable() {
        @Override
        public void run() {
            pollTool();
            main.postDelayed(this, TOOL_POLL_MS);
        }
    };

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        LinearLayout all = new LinearLayout(this);
        all.setOrientation(LinearLayout.VERTICAL);
        // Android 15 draws every app edge to edge: keep clear of the bars and the cutout.
        all.setOnApplyWindowInsetsListener((v, insets) -> {
            Insets i = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(i.left, i.top, i.right, i.bottom);
            return WindowInsets.CONSUMED;
        });
        status = new TextView(this);
        status.setTypeface(Typeface.MONOSPACE);
        status.setTextSize(11);
        status.setPadding(16, 16, 16, 16);
        status.setMaxLines(8);
        all.addView(status);
        LinearLayout buttons = new LinearLayout(this);
        button(buttons, "Start", v -> start(new Bundle()));
        button(buttons, "Stop", v -> stop());
        button(buttons, "Home", v -> press(0));
        button(buttons, "Power", v -> press(1));
        all.addView(buttons);
        toolView = new TextView(this);
        toolView.setTypeface(Typeface.MONOSPACE);
        toolView.setTextSize(11);
        toolView.setPadding(16, 0, 16, 0);
        toolView.setVisibility(View.GONE);
        all.addView(toolView);
        screen = new FrameView(this, this);
        FrameLayout around = new FrameLayout(this);
        around.addView(screen, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        all.addView(around, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(all);
        if (saved == null) handle(getIntent());
        // Asked after the start: nothing waits for the answer, and a refusal only hides the notification.
        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[] {Manifest.permission.POST_NOTIFICATIONS}, 0);
    }

    private void button(LinearLayout row, String text, View.OnClickListener on) {
        Button b = new Button(this);
        b.setText(text);
        b.setOnClickListener(on);
        row.addView(b);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handle(intent);
    }

    private void handle(Intent intent) {
        if ((getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) == 0) return;
        Bundle e = intent.getExtras();
        // Opened again from the recent apps list, Android hands over the old intent: don't boot again.
        if (e == null || (intent.getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0) return;
        view = e.getBoolean("view", true);
        screen.setVisibility(view ? View.VISIBLE : View.INVISIBLE);
        String[] tool = e.getStringArray("tool");
        if (tool != null) startTool(tool);
        if (e.getBoolean("stop")) stop();
        else if (e.getBoolean("start") || e.containsKey("args")) {
            Bundle options = new Bundle(e);
            if (!options.containsKey("api")) options.putBoolean("api", true);   // the tests talk to the core
            start(options);
        }
        if (e.containsKey("do")) {
            toDo = e.getString("do");
            command();
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        visible = true;
        if (lost) rebind();
        else bind();
        setActive(true);
        main.post(polling);
    }

    @Override
    protected void onStop() {
        visible = false;
        setActive(false);
        main.removeCallbacks(polling);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        unbind();
        super.onDestroy();
    }

    private void bind() {
        // Kept while stopped: Android takes the Surface after onStop, and the core has to be told.
        if (!bound) bound = bindService(new Intent(this, CoreService.class), connection,
                CoreService.BIND_FLAGS);
    }

    private void unbind() {
        if (bound) unbindService(connection);
        bound = false;
        core = null;
    }

    private void rebind() {
        unbind();
        bind();
    }

    private void connected() {
        try {
            core.listen(listener);
            Surface s = screen.getHolder().getSurface();
            if (view && s.isValid()) core.setSurface(s);
            screen.setVisibility(view ? View.VISIBLE : View.INVISIBLE);   // surfaceChanged follows a new one
            core.setActive(visible);
            Bundle options = toStart;
            toStart = null;
            if (options != null) start(options);
            if (toStop) stop();
            command();
            update(core.status());
        } catch (RemoteException ignored) {   // connects again
        }
    }

    @Override
    public void surface(Surface s) {
        if (core == null || s != null && !view) return;
        long from = SystemClock.uptimeMillis();
        try {
            core.setSurface(s);   // returns when the core has let go of the old one
            Log.i(CoreService.TAG, "activity: surface " + (s == null ? "taken away" : "given") + " in "
                    + (SystemClock.uptimeMillis() - from) + " ms");
        } catch (RemoteException ignored) {
        }
    }

    @Override
    public void touches(long[] ids, int[] phases, int[] xy) {
        if (core == null) return;
        try {
            core.touches(ids, phases, xy);
        } catch (RemoteException ignored) {
        }
    }

    private void setActive(boolean active) {
        if (core == null) return;
        try {
            core.setActive(active);
        } catch (RemoteException ignored) {
        }
    }

    private void press(int button) {
        if (core == null) return;
        try {
            core.button(button, true);
        } catch (RemoteException ignored) {
        }
        main.postDelayed(() -> {
            if (core == null) return;
            try {
                core.button(button, false);
            } catch (RemoteException ignored) {
            }
        }, 100);
    }

    private void start(Bundle options) {
        toStop = false;
        if (core == null) {
            toStart = options;
            rebind();
            return;
        }
        try {
            if (!core.start(options)) {
                JSONObject s = new JSONObject(core.status());
                say("running already, pid " + s.optInt("pid") + " (stop it first)");
                return;
            }
            runPid = new JSONObject(core.status()).optInt("pid");
            saidStarted = 0;
            say("starting");
        } catch (RemoteException e) {
            toStart = options;
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private void stop() {
        if (core == null) {
            toStop = true;
            rebind();
            return;
        }
        toStop = false;
        try {
            JSONObject s = new JSONObject(core.status());
            if (!s.optBoolean("running")) {
                say("not running");
                return;
            }
            say("stopping pid " + s.optInt("pid"));
            if (!core.shutDown(false)) core.shutDown(true);
        } catch (RemoteException ignored) {
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** Extra "do": what the tests ask of the binder. */
    private void command() {
        if (core == null || toDo == null) return;
        String what = toDo;
        toDo = null;
        try {
            if (what.equals("force")) {
                Log.i(CoreService.TAG, "activity: forced shut down: " + core.shutDown(true));
            } else if (what.equals("status")) {
                JSONObject s = new JSONObject(core.status());
                s.remove("log");   // and an exit that may name a file
                if (s.optString("exit").startsWith("cannot start")) s.put("exit", "cannot start");
                Log.i(CoreService.TAG, "activity: binder status " + s);
            } else if (what.startsWith("button:")) {
                press(Integer.parseInt(what.substring(7)));
            } else if (what.startsWith("install:")) {
                File f = new File(what.substring(8).replace("@files@", getFilesDir().getPath()));
                try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(f, ParcelFileDescriptor.MODE_READ_ONLY)) {
                    String why = core.installApp(fd, f.getName());
                    Log.i(CoreService.TAG, "activity: install: " + (why == null ? "queued" : why));
                } catch (IOException e) {
                    Log.i(CoreService.TAG, "activity: install: no such file");
                }
            }
        } catch (RemoteException ignored) {
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private void update(String json) {
        JSONObject s;
        try {
            s = new JSONObject(json);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        int pid = s.optInt("pid");
        boolean running = s.optBoolean("running");
        String exit = s.optString("exit"), phase = s.optString("phase");
        screen.guest(s.optInt("width"), s.optInt("height"));
        if (runPid != 0 && pid != runPid && !exit.isEmpty()) {
            runPid = 0;
            say((s.optBoolean("exitAsked") ? "stopped: " : "core ended: ") + exit + tail());
        }
        if (running && s.optBoolean("started") && pid != saidStarted) {
            saidStarted = runPid = pid;
            int port = s.optInt("api");
            say("running, pid " + pid + (port > 0 ? ", API on 127.0.0.1:" + port : ", no API"));
        }
        if (!running && runPid == 0 && said.isEmpty())
            say(exit.isEmpty() ? "not running" : "not running; last run: " + exit);
        String state = !running ? "phase=" + phase : "phase=" + phase + " lit=" + s.optBoolean("lit") + " "
                + s.optInt("width") + "x" + s.optInt("height") + " wanted=" + s.optInt("wanted");
        if (s.optBoolean("restarting")) state += " restarting";
        if (!state.equals(sawState)) {
            sawState = state;
            Log.i(CoreService.TAG, "activity: status " + state);
            status.setText(said + "\n" + state);
        }
        if (running) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    /** Extra "tool": the command line of the package tool (ToolService), for example build,ios6.1.6:n81ap,... */
    private void startTool(String[] args) {
        if (pidOf(":tool") != 0) {
            showTool("tool: a job is running already");
            return;
        }
        new File(getFilesDir(), "log/tool.log").delete();
        new File(getFilesDir(), "log/tool.log.res").delete();
        toolSince = System.currentTimeMillis();
        Log.i(CoreService.TAG, "activity: tool: starting " + String.join(" ", args).replaceAll("\\S*/\\S*", "..."));
        showTool("tool: starting");
        startForegroundService(new Intent(this, ToolService.class).putExtra("args", args));
    }

    /** The running job's last lines, and its end: tool.log.res holds "status seconds peak-MB". */
    private void pollTool() {
        int running = pidOf(":tool");
        if (toolSince == 0 && running == 0) return;
        if (toolSince == 0) toolSince = 1;   // started before this activity
        File res = new File(getFilesDir(), "log/tool.log.res");
        String[] r = tail(res, 1).trim().split(" ");
        if (r.length == 3) {
            toolSince = 0;
            String end = "tool: exit " + r[0] + " after " + r[1] + " s, peak " + r[2] + " MB";
            Log.i(CoreService.TAG, "activity: " + end);
            showTool(end);
        } else if (running != 0) {
            showTool("tool: running, pid " + running);
        } else if (System.currentTimeMillis() - toolSince > 10000) {
            toolSince = 0;
            Log.i(CoreService.TAG, "activity: tool: ended without a result");
            showTool("tool: ended without a result");
        }
    }

    private void showTool(String head) {
        String log = tail(new File(getFilesDir(), "log/tool.log"), 6);
        toolView.setText(log.isEmpty() ? head : head + "\n" + log);
        toolView.setVisibility(View.VISIBLE);
    }

    private static String tail(File f, int lines) {
        try (RandomAccessFile in = new RandomAccessFile(f, "r")) {
            byte[] b = new byte[(int) Math.min(in.length(), 4096)];
            in.seek(in.length() - b.length);
            in.readFully(b);
            String[] all = new String(b, StandardCharsets.UTF_8).split("\n");
            return String.join("\n", Arrays.asList(all).subList(Math.max(0, all.length - lines), all.length));
        } catch (IOException e) {
            return "";
        }
    }

    private int pidOf(String process) {
        List<ActivityManager.RunningAppProcessInfo> all =
                getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all != null)
            for (ActivityManager.RunningAppProcessInfo p : all)
                if (p.processName.equals(getPackageName() + process)) return p.pid;
        return 0;
    }

    /** The last lines of the core's log, for the status line. */
    private String tail() {
        String t = tail(new File(getFilesDir(), "log/core.log"), 5);
        return t.isEmpty() ? "" : "\n" + t;
    }

    private void say(String s) {
        if (s.equals(said)) return;
        said = s;
        status.setText(s);
        // A reason it could not start may name a file: the line stops before it.
        String line = s.split("\n")[0];
        int at = line.indexOf('/');
        if (at >= 0) line = line.substring(0, line.lastIndexOf(' ', at) + 1) + "...";
        Log.i(CoreService.TAG, "activity: " + line);
    }
}
