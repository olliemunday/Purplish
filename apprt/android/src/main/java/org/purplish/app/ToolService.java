package org.purplish.app;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.Uri;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.os.Process;
import android.os.RemoteException;
import android.system.ErrnoException;
import android.system.Os;
import android.util.AtomicFile;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;

/**
 * The package tool (libpurplish.so's purplish_tool_main) in a process of its own, :tool. Two ways in:
 *
 * The app's UI binds ITool (see ITool.aidl). A job runs on a thread here while the service is in the foreground.
 * What it was asked is in files/state/job.json, what it says in job.status, and what it is told (stop, the network)
 * in job.control; so a UI that comes back finds it, and a service that was killed carries it on: at once if Android
 * restarts it, else when the UI next asks.
 *
 * Tests: extra "args" (string array) is a command line after "purplish --state files/state"; "@files@" in it is the
 * app's files folder. Output: files/log/tool.log, the end: tool.log.res. The process ends with that command.
 *
 * The foreground type is dataSync, which Android names for downloads and local file processing. It is limited to 6
 * hours in 24 on Android 15; shortService would end after 3 minutes, which a build on a slow phone can exceed.
 */
public class ToolService extends Service {
    private static final int NOTIFICATION = 2, NOTIFICATION_ENDED = 3;
    private static final String TAG = "purplish-tool";
    private static final String ACTION_JOB = "org.purplish.app.tool.JOB", ACTION_CANCEL = "org.purplish.app.tool.CANCEL";
    /** Times a job is carried on after its process died without having got further. */
    private static final int TRIES = 3;

    private static native int nativeRun(String lib, String[] argv, String log);

    private static native int nativeLog(String log);

    private static native int nativeCall(String lib, String[] argv);

    private final Handler main = new Handler(Looper.getMainLooper());
    private boolean legacy;   // a command from "args" runs: the process ends with it

    // The job. Guarded by this.
    private Thread thread;
    private boolean pending;             // asked, the service's start command not yet here
    private ParcelFileDescriptor file;   // the picked file, while it is needed
    private String stop = "";            // "", "cancel", "pause"
    private String net = "ok";
    private long gen;
    private Network network;
    private boolean foreground;
    private IToolListener listener;
    private String told = "";
    private PowerManager.WakeLock wake;
    private ConnectivityManager.NetworkCallback watching;
    private boolean prepared;
    private int calls;

    // ---- files ----

    private File state() {
        File dir = new File(getFilesDir(), "state");
        dir.mkdirs();
        return dir;
    }

    private File statusFile() {
        return new File(state(), "job.status");
    }

    private static String readText(File f) {
        try {
            return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return null;
        }
    }

    private static void writeText(File f, String text) {
        // On a full disk the job's reserve (host_jobs) is given up: a cancel still has to be written.
        if (!tryWrite(f, text) && new File(f.getParentFile(), "job.reserve").delete()) tryWrite(f, text);
    }

    private static boolean tryWrite(File f, String text) {
        AtomicFile a = new AtomicFile(f);
        FileOutputStream o = null;
        try {
            o = a.startWrite();
            o.write(text.getBytes(StandardCharsets.UTF_8));
            a.finishWrite(o);
            return true;
        } catch (IOException e) {
            Log.e(TAG, "cannot write " + f, e);
            if (o != null) a.failWrite(o);
            return false;
        }
    }

    private static JSONObject json(String text) {
        try {
            return text == null ? null : new JSONObject(text);
        } catch (JSONException e) {
            return null;
        }
    }

    private static void put(JSONObject o, String key, Object value) {
        try {
            o.put(key, value);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** What was asked, or null: there is no job. */
    private JSONObject spec() {
        return json(readText(new File(state(), "job.json")));
    }

    private void save(JSONObject spec) {
        writeText(new File(state(), "job.json"), spec.toString());
    }

    private boolean wifiOnlySet() {
        return !new File(state(), "mobile-data-allowed").exists();
    }

    private static String error(String code, String message, String detail) {
        JSONObject o = new JSONObject();
        put(o, "code", code);
        put(o, "message", message);
        put(o, "detail", detail);
        return o.toString();
    }

    // ---- the tool ----

    /** The start of a command line. Once per process, before the first: the tool's output and surroundings. */
    private synchronized List<String> command() throws IOException, ErrnoException {
        File files = getFilesDir(), log = new File(files, "log");
        if (!prepared) {
            log.mkdirs();
            Os.setenv("HOME", files.getPath(), true);
            Os.setenv("TMPDIR", getCacheDir().getPath(), true);
            String roots = Guest.rootCertificates();
            if (roots != null) Os.setenv("PURPLISH_CA_PATH", roots, true);
            System.loadLibrary("toollaunch");
            File out = new File(log, "jobs.log");
            if (out.length() > 1 << 20) out.renameTo(new File(log, "jobs.log.1"));
            int rc = nativeLog(out.getPath());
            if (rc != 0) throw new IOException("nativeLog: errno " + rc);
            prepared = true;
        }
        List<String> argv = new ArrayList<>(List.of("purplish", "--state", state().getPath()));
        File guest = Guest.unpack(this);
        if (guest != null) argv.addAll(List.of("--resources", guest.getPath()));
        return argv;
    }

    private String lib() {
        return getApplicationInfo().nativeLibraryDir + "/libpurplish.so";
    }

    // Both under ToolService.class, and of the process: a later instance of the service can share it.
    private static int asking;        // commands running on binder threads (an erase takes a while)
    private static boolean unwanted;  // the service is destroyed and was not made again

    /** Nothing uses the process: it ends, with the tool it loaded, and never in the middle of an erase or delete. */
    private static synchronized void endUnwantedProcess() {
        if (unwanted && asking == 0) Process.killProcess(Process.myPid());
    }

    /** One command that answers with a JSON text. */
    private String ask(String... what) {
        File out;
        synchronized (this) {
            out = new File(getCacheDir(), "answer-" + Process.myPid() + "-" + calls++);
        }
        try {
            int rc = call(List.of("--out", out.getPath()), what);
            String answer = readText(out);
            if (answer != null) return answer.trim();
            return error("failed", "Something went wrong.", what[0] + ": exit " + rc);
        } catch (IOException | ErrnoException | RuntimeException | UnsatisfiedLinkError e) {
            Log.e(TAG, what[0], e);
            return error("failed", "Something went wrong.", e.toString());
        } finally {
            out.delete();
        }
    }

    /** Runs the tool with these words, whole within the time this process is wanted. */
    private int call(List<String> first, String... then) throws IOException, ErrnoException {
        synchronized (ToolService.class) {
            asking++;
        }
        try {
            List<String> argv = command();
            argv.addAll(first);
            argv.addAll(List.of(then));
            return nativeCall(lib(), argv.toArray(new String[0]));
        } finally {
            synchronized (ToolService.class) {
                asking--;
                endUnwantedProcess();
            }
        }
    }

    // ---- the job ----

    private synchronized boolean busy() {
        return pending || thread != null;
    }

    private static String busyError() {
        return error("busy", "Something else is being worked on. Wait for it, or cancel it.", "a job is running");
    }

    /** Asks for the service to start and run spec. Returns an error, or null. */
    private synchronized String begin(JSONObject spec) {
        if (busy() || legacy) return busyError();
        JSONObject before = spec();
        put(spec, "active", true);
        save(spec);
        stop = "";
        pending = true;
        try {
            startForegroundService(new Intent(this, ToolService.class).setAction(ACTION_JOB));
        } catch (RuntimeException e) {   // Android refuses a start from the background
            Log.w(TAG, "not started", e);
            pending = false;
            if (before == null) new File(state(), "job.json").delete();
            else save(before);
            return error("failed", "Open the app to carry on.", e.toString());
        }
        // The job writes its own; this thread still holds the lock the start waits for. A job that is carried on keeps
        // the progress there was.
        if (spec.optBoolean("again")) writeStatus("running", "", "", "");
        else statusFile().delete();
        return null;
    }

    /** The job of job.json, if it has not ended and nothing runs it: its process died, or Android stopped it. */
    private synchronized void carryOn() {
        JSONObject spec = spec();
        if (busy() || legacy || spec == null || !spec.optBoolean("active")) return;
        JSONObject status = json(readText(statusFile()));
        String stage = status == null ? "" : status.optString("stage");
        long done = status == null ? 0 : status.optLong("done");
        boolean stuck = spec.optString("stage").equals(stage) && done <= spec.optLong("done");
        int died = stuck ? spec.optInt("died") + 1 : 0;
        put(spec, "stage", stage);
        put(spec, "done", done);
        put(spec, "died", died);
        boolean lost = spec.optString("kind").equals("file") && spec.isNull("uri");
        if (died > TRIES || lost) {
            put(spec, "active", false);
            save(spec);
            writeStatus("failed", "interrupted", lost ? "The work was interrupted. Pick the file again."
                    : "The work was interrupted again and again. Try once more.", "carried on " + died + " times");
            tidyLater();
            return;
        }
        Log.i(TAG, "carrying the job on");
        put(spec, "again", true);
        begin(spec);
    }

    /** A state the tool did not write itself. */
    private synchronized void writeStatus(String state, String code, String message, String detail) {
        JSONObject o = json(readText(statusFile())), spec = spec();
        if (o == null) {
            o = new JSONObject();
            put(o, "kind", spec == null ? "" : spec.optString("kind"));
            put(o, "device", spec == null ? "" : spec.optString("device"));
        }
        put(o, "state", state);
        put(o, "speed", 0);
        put(o, "code", code);
        put(o, "message", message);
        put(o, "detail", detail);
        writeText(statusFile(), o.toString());
    }

    private synchronized String jobText() {
        JSONObject spec = spec();
        if (spec == null) return "{\"state\":\"none\"}";
        JSONObject o = json(readText(statusFile()));
        if (o == null) {
            o = new JSONObject();
            put(o, "state", busy() ? "running" : "paused");
            put(o, "kind", spec.optString("kind"));
            put(o, "device", spec.optString("device"));
            put(o, "stage", "");
            put(o, "fraction", 0);
        }
        String s = o.optString("state");
        if (!busy() && (s.equals("running") || s.startsWith("waiting-"))) {
            put(o, "state", "paused");
            put(o, "speed", 0);
            put(o, "code", "interrupted");
            put(o, "message", "Paused.");
        }
        return o.toString();
    }

    private synchronized void control() {
        // The tool only downloads on an unmetered network; with mobile data allowed it is told there is one.
        String told = net.equals("metered") && !wifiOnlySet() ? "ok" : net;
        writeText(new File(state(), "job.control"),
                (stop.isEmpty() ? "" : "stop " + stop + "\n") + "net " + told + "\ngen " + gen + "\n");
    }

    private static String netOf(NetworkCapabilities c) {
        if (c == null || !c.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) return "none";
        return c.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED) ? "ok" : "metered";
    }

    private synchronized void changed(Network n, String what) {
        boolean other = n != null && !n.equals(network);
        if (!other && what.equals(net)) return;
        if (n != null) network = n;
        if (other) gen++;   // the connection there was goes nowhere now
        net = what;
        Log.i(TAG, "network: " + net + (other ? " (another)" : ""));
        if (thread != null) control();
    }

    // ---- the service ----

    @Override
    public void onCreate() {
        super.onCreate();
        synchronized (ToolService.class) {
            unwanted = false;
        }
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        network = cm.getActiveNetwork();
        net = netOf(cm.getNetworkCapabilities(network));
        watching = new ConnectivityManager.NetworkCallback() {
            @Override
            public void onCapabilitiesChanged(Network n, NetworkCapabilities c) {
                changed(n, netOf(c));
            }

            @Override
            public void onLost(Network n) {
                changed(null, "none");
            }
        };
        cm.registerDefaultNetworkCallback(watching);
    }

    @Override
    public void onDestroy() {
        getSystemService(ConnectivityManager.class).unregisterNetworkCallback(watching);
        super.onDestroy();
        // Nothing runs and nobody is bound: the process goes too, with the tool it loaded. MainActivity takes a :tool
        // process for a command that runs.
        synchronized (this) {
            if (busy() || legacy) return;
        }
        synchronized (ToolService.class) {
            unwanted = true;
            endUnwantedProcess();
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? null : intent.getAction();
        if (ACTION_CANCEL.equals(action)) {
            cancelJob();
            synchronized (this) {
                if (!busy() && !legacy) stopSelf(startId);
            }
            return START_NOT_STICKY;
        }
        if (intent != null && !ACTION_JOB.equals(action)) return startCommand(intent.getStringArrayExtra("args"));
        // A job: asked for now, or Android started the service again after its process died.
        synchronized (this) {
            try {
                show(notification("Working on an iOS", 0, true));
            } catch (RuntimeException e) {   // not allowed from the background: it goes on when the app is opened
                Log.w(TAG, "not in the foreground", e);
                if (!pending) {
                    stopSelf(startId);
                    return START_NOT_STICKY;
                }
            }
            if (intent == null) carryOn();
            else if (pending && thread == null) run();
            idle();
        }
        return START_STICKY;
    }

    private void show(Notification n) {
        startForeground(NOTIFICATION, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        foreground = true;
    }

    private Notification notification(String text, int permille, boolean running) {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel("tool", "Packages", NotificationManager.IMPORTANCE_LOW));
        Intent app = getPackageManager().getLaunchIntentForPackage(getPackageName());
        Notification.Builder b = new Notification.Builder(this, "tool")
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle("Purplish")
                .setContentText(text)
                .setOngoing(running)
                .setOnlyAlertOnce(true);
        if (app != null) b.setContentIntent(PendingIntent.getActivity(this, 0, app, PendingIntent.FLAG_IMMUTABLE));
        if (running) {
            b.setProgress(1000, permille, permille <= 0);
            PendingIntent cancel = PendingIntent.getService(this, 1,
                    new Intent(this, ToolService.class).setAction(ACTION_CANCEL), PendingIntent.FLAG_IMMUTABLE);
            b.addAction(new Notification.Action.Builder(null, "Cancel", cancel).build());
        }
        return b.build();
    }

    /** Starts the thread of job.json's job. */
    private synchronized void run() {
        JSONObject spec = spec();
        pending = false;
        if (spec == null || !spec.optBoolean("active")) return;
        List<String> argv;
        try {
            argv = command();
            argv.addAll(List.of("job", "--status", statusFile().getPath(), "--control",
                    new File(state(), "job.control").getPath(), "--wifi-only"));
            if (spec.optBoolean("keep")) argv.add("--keep-download");
            if (!spec.optString("device").isEmpty()) argv.add(spec.optString("device"));
            if (spec.optString("kind").equals("file")) {
                if (file == null) file = getContentResolver().openFileDescriptor(Uri.parse(spec.getString("uri")), "r");
                if (file == null) throw new FileNotFoundException("no descriptor for " + spec.getString("uri"));
                argv.addAll(List.of("--ipsw", "fd://" + file.getFd(), "--size", String.valueOf(spec.optLong("size", -1))));
            } else {
                argv.add("--download");
                if (!spec.isNull("url")) argv.addAll(List.of("--url", spec.getString("url")));
            }
        } catch (IOException | ErrnoException | JSONException | RuntimeException | UnsatisfiedLinkError e) {
            Log.e(TAG, "job not started", e);
            put(spec, "active", false);
            save(spec);
            writeStatus("failed", "failed", spec.optString("kind").equals("file")
                    ? "The file cannot be opened any more. Pick it again." : "The work could not be started.", e.toString());
            tell();
            return;
        }
        control();
        if (checkSelfPermission(Manifest.permission.WAKE_LOCK) == PackageManager.PERMISSION_GRANTED) {
            wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "purplish:tool");
            wake.acquire(6 * 60 * 60 * 1000L);
        }
        getSystemService(NotificationManager.class).cancel(NOTIFICATION_ENDED);
        String lib = lib();
        thread = new Thread(null, () -> {
            int rc = nativeCall(lib, argv.toArray(new String[0]));
            main.post(() -> ended(rc));
        }, "job", 8L << 20);
        thread.start();
        main.postDelayed(tick, 500);
    }

    private final Runnable tick = new Runnable() {
        @Override
        public void run() {
            synchronized (ToolService.this) {
                if (thread == null) return;
                tell();
                JSONObject o = json(readText(statusFile()));
                if (o != null && foreground) {
                    getSystemService(NotificationManager.class).notify(NOTIFICATION,
                            notification(line(o), (int) (o.optDouble("fraction", 0) * 1000), true));
                }
                main.postDelayed(this, 500);
            }
        }
    };

    private static String line(JSONObject o) {
        String ios = o.optString("version").isEmpty() ? "iOS" : "iOS " + o.optString("version");
        if (o.optString("state").startsWith("waiting-")) return o.optString("message");
        switch (o.optString("stage")) {
            case "copy":
                return "Copying " + ios;
            case "download":
                return "Downloading " + ios;
            case "verify":
                return "Checking " + ios;
            default:
                return "Building " + ios;
        }
    }

    private synchronized void ended(int rc) {
        thread = null;
        main.removeCallbacks(tick);
        closeFile();
        if (wake != null && wake.isHeld()) wake.release();
        wake = null;
        JSONObject o = json(readText(statusFile()));
        String end = o == null ? "" : o.optString("state");
        Log.i(TAG, "job ended: " + rc + " " + end);
        if (!end.equals("done") && !end.equals("cancelled") && !end.equals("failed") && !end.equals("paused")) {
            end = "failed";
            writeStatus(end, "failed", "Something went wrong.", "the tool returned " + rc);
            o = json(readText(statusFile()));
        }
        JSONObject spec = spec();
        if (spec != null) {   // a paused job is carried on at the next chance
            put(spec, "active", end.equals("paused"));
            save(spec);
        }
        if (end.equals("done") || end.equals("failed")) {
            String text = end.equals("done") ? "iOS " + o.optString("version") + " is ready" : o.optString("message");
            getSystemService(NotificationManager.class).notify(NOTIFICATION_ENDED, notification(text, 0, false));
        }
        tell();
        idle();
    }

    private synchronized void closeFile() {
        if (file == null) return;
        try {
            file.close();
        } catch (IOException e) {
            Log.w(TAG, "close", e);
        }
        file = null;
    }

    /** No job runs: out of the foreground, and gone once nobody is bound. */
    private synchronized void idle() {
        if (busy() || legacy) return;
        closeFile();
        if (foreground) stopForeground(STOP_FOREGROUND_REMOVE);
        foreground = false;
        stopSelf();
    }

    private synchronized void tell() {
        if (listener == null) return;
        String now = jobText();
        if (now.equals(told)) return;
        told = now;
        try {
            listener.job(now);
        } catch (RemoteException e) {   // the UI is gone
            listener = null;
        }
    }

    private synchronized void cancelJob() {
        if (thread != null) {
            stop = "cancel";
            control();
            return;
        }
        pending = false;
        closeFile();
        JSONObject spec = spec();
        if (spec == null) return;
        JSONObject o = json(readText(statusFile()));
        String end = o == null ? "" : o.optString("state");
        if (end.equals("done") || end.equals("failed")) return;
        put(spec, "active", false);
        save(spec);
        writeStatus("cancelled", "cancelled", "Cancelled.", "cancelled");
        tidyLater();
        tell();
    }

    /** What a process that died left half done. */
    private void tidyLater() {
        new Thread(() -> {
            try {
                List<String> argv = command();
                argv.add("tidy");
                if (!busy()) nativeCall(lib(), argv.toArray(new String[0]));
            } catch (IOException | ErrnoException | RuntimeException | UnsatisfiedLinkError e) {
                Log.w(TAG, "tidy", e);
            }
        }, "tidy").start();
    }

    /** Android 15 and later: the hours for this type are used up. */
    @Override
    public void onTimeout(int startId, int fgsType) {
        Log.e(TAG, "stopped by Android: the time for " + fgsType + " is used up");
        synchronized (this) {
            if (thread == null) {
                Process.killProcess(Process.myPid());
                return;
            }
            stop = "pause";   // carried on when the app is next opened
            control();
            stopForeground(STOP_FOREGROUND_REMOVE);
            foreground = false;
            stopSelf();
        }
    }

    // ---- ITool ----

    @Override
    public IBinder onBind(Intent intent) {
        return tool;
    }

    private final ITool.Stub tool = new ITool.Stub() {
        @Override
        public String list() {
            String answer = ask(busy() ? new String[] {"catalog", "--status", statusFile().getPath()}
                    : new String[] {"catalog"});
            JSONObject o = json(answer);
            if (o == null || !o.has("devices")) return answer;
            put(o, "wifiOnly", wifiOnlySet());
            return o.toString();
        }

        @Override
        public String job() {
            carryOn();
            return jobText();
        }

        @Override
        public String identify(ParcelFileDescriptor ipsw) {
            if (ipsw == null) return error("failed", "No file.", "null descriptor");
            try (ParcelFileDescriptor f = ipsw) {
                return ask("identify", "--ipsw", "fd://" + f.getFd());
            } catch (IOException e) {
                return error("failed", "The file could not be read.", e.toString());
            }
        }

        @Override
        public String startFile(ParcelFileDescriptor ipsw, String uri, long size) {
            if (ipsw == null) return error("failed", "No file.", "null descriptor");
            synchronized (ToolService.this) {
                JSONObject spec = new JSONObject();
                put(spec, "kind", "file");
                put(spec, "device", "");
                put(spec, "uri", uri == null ? JSONObject.NULL : uri);
                put(spec, "size", size);
                if (busy() || legacy) {
                    try {
                        ipsw.close();
                    } catch (IOException e) {
                        Log.w(TAG, "close", e);
                    }
                    return busyError();
                }
                closeFile();
                file = ipsw;
                String refused = begin(spec);
                if (refused != null) closeFile();
                return refused;
            }
        }

        @Override
        public String startDownload(String device, String url, boolean keepIpsw) {
            if (device == null) return error("unsupported", "Purplish does not know this iOS.", "no device");
            JSONObject spec = new JSONObject();
            put(spec, "kind", "download");
            put(spec, "device", device);
            put(spec, "url", url == null ? JSONObject.NULL : url);
            put(spec, "keep", keepIpsw);
            return begin(spec);
        }

        @Override
        public void setWifiOnly(boolean only) {
            synchronized (ToolService.this) {
                File allowed = new File(state(), "mobile-data-allowed");
                if (only) allowed.delete();
                else writeText(allowed, "");
                if (thread != null) control();
            }
        }

        @Override
        public void cancel() {
            cancelJob();
        }

        @Override
        public String resume() {
            synchronized (ToolService.this) {
                JSONObject spec = spec();
                if (spec == null) return error("failed", "There is nothing to carry on.", "no job");
                if (busy()) return busyError();
                if (spec.optString("kind").equals("file") && spec.isNull("uri"))
                    return error("interrupted", "Pick the file again.", "no uri was given");
                put(spec, "died", 0);
                put(spec, "again", true);
                return begin(spec);
            }
        }

        @Override
        public void dismiss() {
            synchronized (ToolService.this) {
                if (busy()) return;
                new File(state(), "job.json").delete();
                statusFile().delete();
                new File(state(), "job.control").delete();
                tell();
            }
            getSystemService(NotificationManager.class).cancel(NOTIFICATION_ENDED);
        }

        @Override
        public String eraseUserData(String device) {
            return change("erase-data", device);
        }

        @Override
        public String deleteIos(String device) {
            return change("delete", device);
        }

        @Override
        public String deleteIpsw(String device) {
            return change("delete-ipsw", device);
        }

        @Override
        public String deletePrecompiled(String device) {
            return change("delete-precompiled", device);
        }

        private File jailbreakFile() {
            return new File(getCacheDir(), "jailbreak.permille");
        }

        @Override
        public String jailbreak(String device) {
            jailbreakFile().delete();
            return change("jailbreak", device, "--status", jailbreakFile().getPath());
        }

        @Override
        public float jailbreakProgress() {
            String s = readText(jailbreakFile());
            try {
                return s == null || s.trim().isEmpty() ? 0 : Integer.parseInt(s.trim()) / 1000f;
            } catch (NumberFormatException e) {   // read while it was written
                return 0;
            }
        }

        @Override
        public String safeMode(String device) {
            return change("safemode", device);
        }

        @Override
        public void files(String device, String[] words, String out) {
            try {
                call(List.of("--out", out, "files", device), words);
            } catch (IOException | ErrnoException | UnsatisfiedLinkError e) {
                Log.e(TAG, "files", e);   // no answer file says it
            }
        }

        /** An erase or delete: refused for the iOS a job works on (a picked file not yet recognised: any). */
        private String change(String what, String device, String... more) {
            if (device == null) return error("unsupported", "Purplish does not know this iOS.", "no device");
            JSONObject o = json(jobText());
            if (busy() && o != null && (device.equals(o.optString("device")) || o.optString("device").isEmpty()))
                return busyError();
            List<String> words = new ArrayList<>(List.of(what, device));
            words.addAll(List.of(more));
            String answer = ask(words.toArray(new String[0]));
            JSONObject a = json(answer);
            return a != null && a.optString("code").isEmpty() ? null : answer;
        }

        @Override
        public void listen(IToolListener l) {
            synchronized (ToolService.this) {
                listener = l;
                told = "";
                tell();
            }
        }
    };

    // ---- the tests' way in ----

    private int startCommand(String[] args) {
        synchronized (this) {
            // The same type as before, so that a command's start never leaves the service without a notification.
            show(notification("Working on an iOS package", 0, true));
            if (legacy || busy()) {
                Log.w(TAG, "a job is running, start ignored");
            } else {
                try {
                    if (args == null) throw new IOException("no extra \"args\"");
                    runCommand(args);
                    legacy = true;
                } catch (IOException | ErrnoException | RuntimeException | UnsatisfiedLinkError e) {
                    // Not left as an idle process: the activity would take it for a job that runs.
                    Log.e(TAG, "not started", e);
                    Process.killProcess(Process.myPid());
                }
            }
        }
        return START_NOT_STICKY;
    }

    private void runCommand(String[] args) throws IOException, ErrnoException {
        File files = getFilesDir(), log = new File(files, "log");
        List<String> argv = command();
        for (String a : args) argv.add(a.replace("@files@", files.getPath()));
        int rc = nativeRun(lib(), argv.toArray(new String[0]), new File(log, "tool.log").getPath());
        if (rc != 0) throw new IOException("nativeRun: errno " + rc);
    }
}
