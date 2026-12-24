package org.purplish.app;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.io.RandomAccessFile;
import java.util.Arrays;

/**
 * Starts the core service, says whether it runs and how it ended, and shows the last frame.
 *
 * Intent extras (debuggable builds only), besides the ones CoreService takes:
 *   start (boolean)   start the core with these extras ("args" alone also does)
 *   stop (boolean)    stop it
 *   view (boolean)    false: do not pull frames (nothing is connected to the core's API)
 */
public class MainActivity extends Activity {
    private static final int POLL_MS = 700;
    private static final int EXIT_RECORD_MS = 15000;   // longest wait for Android to complete an exit record

    private final Handler main = new Handler(Looper.getMainLooper());
    private TextView status, toolView;
    private long toolSince;   // when a job of the package tool was started (0: none is watched)
    private FrameView screen;
    private FrameClient client;
    private boolean bound, visible, view = true, stopping;
    private IBinder core;
    private Bundle extras = new Bundle();
    /** The :core process being watched (0: none yet), and since when one is expected (0: none). */
    private int pid;
    private long expectedSince;
    private long goneSince;   // when the process was first seen to be gone
    private String said = "";

    private final ServiceConnection connection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder service) {
            core = service;
            poll();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            core = null;
            unbind();
            poll();
        }

        @Override
        public void onBindingDied(ComponentName name) {
            onServiceDisconnected(name);
        }
    };

    private final Runnable polling = new Runnable() {
        @Override
        public void run() {
            poll();
            main.postDelayed(this, POLL_MS);
        }
    };

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        LinearLayout all = new LinearLayout(this);
        all.setOrientation(LinearLayout.VERTICAL);
        all.setFitsSystemWindows(true);
        status = new TextView(this);
        status.setTypeface(Typeface.MONOSPACE);
        status.setTextSize(11);
        status.setPadding(16, 16, 16, 16);
        all.addView(status);
        LinearLayout buttons = new LinearLayout(this);
        button(buttons, "Start", v -> start(new Bundle()));
        button(buttons, "Stop", v -> stop());
        button(buttons, "Home", v -> {
            if (client == null) return;
            client.send("{\"op\":\"button\",\"button\":\"home\",\"down\":true}");
            main.postDelayed(() -> {
                if (client != null) client.send("{\"op\":\"button\",\"button\":\"home\",\"down\":false}");
            }, 100);
        });
        all.addView(buttons);
        toolView = new TextView(this);
        toolView.setTypeface(Typeface.MONOSPACE);
        toolView.setTextSize(11);
        toolView.setPadding(16, 0, 16, 0);
        toolView.setVisibility(View.GONE);
        all.addView(toolView);
        screen = new FrameView(this);
        all.addView(screen, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1));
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
        String[] tool = e.getStringArray("tool");
        if (tool != null) startTool(tool);
        if (e.getBoolean("stop")) stop();
        else if (e.getBoolean("start") || e.containsKey("args")) start(e);
    }

    @Override
    protected void onStart() {
        super.onStart();
        visible = true;
        bind();
        main.post(polling);
    }

    @Override
    protected void onStop() {
        visible = false;
        main.removeCallbacks(polling);
        closeClient();   // the core copies every frame while a client is connected
        unbind();
        super.onStop();
    }

    private void bind() {
        // No BIND_AUTO_CREATE: the system must not bring the core back after it has ended.
        if (!bound) bound = bindService(new Intent(this, CoreService.class), connection, 0);
    }

    private void unbind() {
        if (bound) unbindService(connection);
        bound = false;
        core = null;
    }

    private void start(Bundle with) {
        int running = corePid();
        if (running != 0) {
            say("running already, pid " + running + " (stop it first)");
            return;
        }
        extras = new Bundle(with);
        stopping = false;
        pid = 0;
        closeClient();
        screen.show(null);
        expectedSince = System.currentTimeMillis();
        goneSince = 0;
        say("starting");
        try {
            startForegroundService(new Intent(this, CoreService.class).putExtras(with));
        } catch (RuntimeException e) {
            expectedSince = 0;
            say("cannot start: " + e);
            return;
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        bind();
    }

    private void stop() {
        int running = corePid();
        if (running == 0) {
            say("not running");
            return;
        }
        stopping = true;
        say("stopping pid " + running);
        if (client != null) client.send("{\"op\":\"quit\"}");   // the core's own way out
        main.postDelayed(() -> {
            if (corePid() == running)
                startService(new Intent(this, CoreService.class).setAction(CoreService.ACTION_STOP));
        }, client == null ? 0 : 3000);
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
        Log.i(CoreService.TAG, "activity: tool: starting " + String.join(" ", args));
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

    private int corePid() {
        return pidOf(":core");
    }

    private int pidOf(String process) {
        List<ActivityManager.RunningAppProcessInfo> all =
                getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all != null)
            for (ActivityManager.RunningAppProcessInfo p : all)
                if (p.processName.equals(getPackageName() + process)) return p.pid;
        return 0;
    }

    /** The record of the core process that ended after `since`; with `of` != 0, of that process only. */
    private ApplicationExitInfo exitOf(int of, long since) {
        for (ApplicationExitInfo i : getSystemService(ActivityManager.class)
                .getHistoricalProcessExitReasons(getPackageName(), of, 16))
            if (i.getProcessName().equals(getPackageName() + ":core") && i.getTimestamp() >= since) return i;
        return null;
    }

    private void poll() {
        pollTool();
        int running = corePid();
        if (running != 0) {
            goneSince = 0;
            if (running != pid) {
                pid = running;
                if (expectedSince == 0) {
                    expectedSince = 1;   // found it running, started before this activity
                    getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                }
            }
            connect();
            return;
        }
        if (expectedSince == 0) {
            if (said.isEmpty()) {
                ApplicationExitInfo last = exitOf(0, 0);
                say(last == null ? "not running" : "not running; last run: " + describe(last));
            }
            return;
        }
        // Gone. The system writes its record a little later than the process disappears.
        ApplicationExitInfo info = exitOf(pid, expectedSince);
        // Android writes the record first and fills in the reason and status afterwards (seen: no reason on
        // Android 11, a native crash with signal 0 on Android 16).
        if (goneSince == 0) goneSince = System.currentTimeMillis();
        if (info == null || incomplete(info) && System.currentTimeMillis() - goneSince < EXIT_RECORD_MS) {
            if (pid != 0) say("core ended, waiting for the reason");
            return;
        }
        goneSince = 0;
        long ran = info.getTimestamp() - expectedSince;
        pid = 0;
        expectedSince = 0;
        closeClient();
        unbind();
        bind();
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        say((stopping ? "stopped: " : "core ended: ") + describe(info) + tail());
        // Exit status 3 is --on-reboot exit: iOS restarted. A new process boots it again.
        if (!stopping && info.getReason() == ApplicationExitInfo.REASON_EXIT_SELF && info.getStatus() == 3
                && visible && ran > 10_000) {
            Bundle again = new Bundle(extras);
            again.putString("env.IOSUSER_RESTARTED", "1");   // as the core's own restart: no --script again
            again.remove("more");   // for one boot (CoreService)
            start(again);
        }
    }

    private void connect() {
        IBinder b = core;
        if (b == null || client != null || !view || !visible || stopping) return;
        Parcel data = Parcel.obtain(), reply = Parcel.obtain();
        try {
            if (!b.transact(CoreService.INFO, data, reply, 0) || reply.readInt() == 0) return;
            int of = reply.readInt(), port = reply.readInt();
            String token = reply.readString();
            // An activity made anew has not got what the core was started with, and needs it to restart it.
            Bundle with = reply.readBundle(getClassLoader());
            if (with != null) {
                extras = with;
                view = with.getBoolean("view", true);
            }
            say("running, pid " + of + (port > 0 ? ", API on 127.0.0.1:" + port : ", no API"));
            if (port > 0) {
                client = new FrameClient(port, token, screen::show);
                screen.client = client;
            }
        } catch (RemoteException ignored) {   // the poll notices
        } finally {
            data.recycle();
            reply.recycle();
        }
    }

    private void closeClient() {
        if (client != null) client.close();
        client = null;
        screen.client = null;
    }

    private static boolean incomplete(ApplicationExitInfo i) {
        int why = i.getReason();
        return why == ApplicationExitInfo.REASON_UNKNOWN || i.getStatus() == 0
                && (why == ApplicationExitInfo.REASON_CRASH_NATIVE || why == ApplicationExitInfo.REASON_SIGNALED);
    }

    private static String describe(ApplicationExitInfo i) {
        int s = i.getStatus();
        switch (i.getReason()) {
            case ApplicationExitInfo.REASON_EXIT_SELF:
                return "exit status " + s + (s == 126 ? " (the core library did not load)" : "");
            case ApplicationExitInfo.REASON_SIGNALED:
                return s == 0 ? "killed by a signal" : "killed by signal " + s;
            case ApplicationExitInfo.REASON_CRASH_NATIVE:
                return s == 0 ? "native crash" : "native crash, signal " + s;
            case ApplicationExitInfo.REASON_CRASH:
                return "Java exception";
            case ApplicationExitInfo.REASON_LOW_MEMORY:
                return "the system needed its memory";
            default:
                return "reason " + i.getReason() + ", status " + s
                        + (i.getDescription() == null ? "" : " (" + i.getDescription() + ")");
        }
    }

    /** The last lines of the core's log, for the status line. */
    private String tail() {
        File f = new File(getFilesDir(), "log/core.log");
        try (java.io.RandomAccessFile r = new java.io.RandomAccessFile(f, "r")) {
            byte[] b = new byte[(int) Math.min(r.length(), 2000)];
            r.seek(r.length() - b.length);
            r.readFully(b);
            String[] lines = new String(b, StandardCharsets.UTF_8).split("\n");
            StringBuilder out = new StringBuilder();
            for (int i = Math.max(0, lines.length - 5); i < lines.length; i++) out.append('\n').append(lines[i]);
            return out.toString();
        } catch (IOException e) {
            return "";
        }
    }

    private void say(String s) {
        if (s.equals(said)) return;
        said = s;
        status.setText(s);
        Log.i(CoreService.TAG, "activity: " + s.split("\n")[0]);
    }
}
