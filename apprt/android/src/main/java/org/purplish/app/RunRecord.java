package org.purplish.app;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.os.Bundle;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Iterator;

/**
 * What outlives a :core process: files/run.json while it runs an iOS, and files/exit.json, how the last run ended.
 * The process cannot say that itself (the core ends it, and so can Android), so the next :core process asks the
 * system for the exit record of the one that run.json names.
 */
final class RunRecord {
    /** Exit status of --on-reboot exit: iOS restarted. */
    private static final int REBOOT = 3;
    private static final long MIN_RUN_MS = 10_000;   // a guest that restarts sooner than this is not started again
    private static final long RECORD_WAIT_MS = 15_000;   // longest wait for Android to complete an exit record

    private static boolean askedToStop;

    private RunRecord() {}

    /** How the last run ended ("" when none did), whether it was asked to, and whether to start it again. */
    static final class End {
        String text = "";
        boolean asked;
        Bundle restart;   // the options to boot again with, after a guest restart; else null
    }

    static synchronized void running(Context c, Bundle options) {
        try {
            write(c, "run.json", new JSONObject().put("pid", Process.myPid()).put("since", System.currentTimeMillis())
                    .put("asked", askedToStop).put("options", toJson(options)));
        } catch (JSONException | IOException e) {
            Log.e(CoreService.TAG, "core: cannot write the run record", e);
        }
    }

    /** Somebody asked this run to stop: it is not started again, whatever status it ends with. */
    static synchronized void stopping(Context c) {
        askedToStop = true;   // also when the launch has not written its record yet
        note(c, "asked", Boolean.TRUE);
    }

    /** The request was refused after all. */
    static synchronized void notStopping(Context c) {
        askedToStop = false;
        note(c, "asked", Boolean.FALSE);
    }

    static synchronized void failed(Context c, String why) {
        note(c, "error", why);
    }

    private static void note(Context c, String name, Object value) {
        JSONObject run = read(c, "run.json");
        if (run == null) return;
        try {
            write(c, "run.json", run.put(name, value));
        } catch (JSONException | IOException e) {
            Log.e(CoreService.TAG, "core: cannot write the run record", e);
        }
    }

    /**
     * The record of a run that has not been looked up yet, else null. Only before this process has started a run of its
     * own: what is there then is an earlier process's.
     */
    static JSONObject unresolved(Context c) {
        return read(c, "run.json");
    }

    /** What an earlier process found out. */
    static End last(Context c) {
        End end = new End();
        JSONObject o = read(c, "exit.json");
        if (o != null) {
            end.text = o.optString("text");
            end.asked = o.optBoolean("asked");
        }
        return end;
    }

    /** Looks up how `run` ended, waiting for Android's record, and keeps the answer. Not for the main thread. */
    static End resolve(Context c, JSONObject run) {
        int pid = run.optInt("pid");
        long since = run.optLong("since"), deadline = System.currentTimeMillis() + RECORD_WAIT_MS;
        ApplicationExitInfo info = null;
        // From before the phone last started (a reboot, a flat battery): what is not there now will not come.
        boolean old = since < System.currentTimeMillis() - SystemClock.elapsedRealtime();
        // Android writes the record a little after the process is gone, and fills in the reason and status later
        // still (seen: no reason on Android 11, a native crash with signal 0 on Android 16).
        while (true) {
            for (ApplicationExitInfo i : c.getSystemService(ActivityManager.class)
                    .getHistoricalProcessExitReasons(c.getPackageName(), pid, 4))
                if (i.getProcessName().equals(c.getPackageName() + ":core") && i.getTimestamp() >= since) {
                    info = i;
                    break;
                }
            if (info != null && !incomplete(info) || old || System.currentTimeMillis() > deadline) break;
            try {
                Thread.sleep(100);
            } catch (InterruptedException e) {
                break;
            }
        }
        End end = new End();
        end.asked = run.optBoolean("asked");
        String error = run.optString("error");
        end.text = !error.isEmpty() ? "cannot start: " + error
                : info == null ? "ended, the system does not say how" : describe(info);
        if (!end.asked && error.isEmpty() && info != null && info.getReason() == ApplicationExitInfo.REASON_EXIT_SELF
                && info.getStatus() == REBOOT && info.getTimestamp() - since > MIN_RUN_MS) {
            end.restart = fromJson(run.optJSONObject("options"));
            end.restart.putBoolean("restarted", true);
        }
        try {
            write(c, "exit.json", new JSONObject().put("text", end.text).put("asked", end.asked));
        } catch (JSONException | IOException e) {
            Log.e(CoreService.TAG, "core: cannot write the exit record", e);
        }
        new File(c.getFilesDir(), "run.json").delete();
        return end;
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
            case ApplicationExitInfo.REASON_USER_REQUESTED:
                return "stopped from the system's settings";
            default:
                return "reason " + i.getReason() + ", status " + s
                        + (i.getDescription() == null ? "" : " (" + i.getDescription() + ")");
        }
    }

    /** The options of a start are strings, booleans and whole numbers; "more" is for one boot only. */
    private static JSONObject toJson(Bundle options) throws JSONException {
        JSONObject o = new JSONObject();
        for (String name : options.keySet()) {
            @SuppressWarnings("deprecation") Object v = options.get(name);
            if (!name.equals("more") && (v instanceof String || v instanceof Boolean || v instanceof Integer))
                o.put(name, v);
        }
        return o;
    }

    private static Bundle fromJson(JSONObject o) {
        Bundle options = new Bundle();
        if (o == null) return options;
        for (Iterator<String> names = o.keys(); names.hasNext(); ) {
            String name = names.next();
            Object v = o.opt(name);
            if (v instanceof String) options.putString(name, (String) v);
            else if (v instanceof Boolean) options.putBoolean(name, (Boolean) v);
            else if (v instanceof Integer) options.putInt(name, (Integer) v);
        }
        return options;
    }

    private static JSONObject read(Context c, String name) {
        try {
            byte[] b = Files.readAllBytes(new File(c.getFilesDir(), name).toPath());
            return new JSONObject(new String(b, StandardCharsets.UTF_8));
        } catch (IOException | JSONException e) {
            return null;
        }
    }

    private static void write(Context c, String name, JSONObject o) throws IOException {
        File f = new File(c.getFilesDir(), name), tmp = new File(c.getFilesDir(), name + ".new");
        Files.write(tmp.toPath(), o.toString().getBytes(StandardCharsets.UTF_8));
        if (!tmp.renameTo(f)) throw new IOException("cannot write " + name);
    }
}
