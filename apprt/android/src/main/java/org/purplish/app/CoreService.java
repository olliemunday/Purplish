package org.purplish.app;

import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.ServiceInfo;
import android.graphics.drawable.Icon;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.media.AudioManager;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.Surface;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Runs the emulator core in its own process (":core"), and is the UI's way to it (ICore.aidl). The process belongs to
 * one run of the core: when the core ends, the process ends, and the next start makes a new one. It is a started
 * foreground service while an iOS runs, so it goes on without the UI; Android starts it again after its process dies
 * (START_STICKY), which is when a guest restart is carried out and the end of the last run looked up (RunRecord).
 *
 * Options of start() (MainActivity passes its intent extras):
 *   fw             firmware folder name under files/fw and files/ov (default "ios6.1.4-n41ap")
 *   package        a package folder instead ("@files@" is files/)
 *   gl             "on" or "off"
 *   white          "1": iOS 7 and later start with a black logo on white, "0": white on black
 *   jitCache       MB for translated code (without it: by this device's memory)
 *   perfLog        "1": frame times and more into files/log/perf.log
 *   pcache         "1": keep translated system code for later starts
 *   hz120          "1": the guest's screen runs at 120 Hz (iOS 6 to 8)
 *   hiRes6         "1": iOS 6 has a 750x1334 screen while the UI shows it Adaptive (option "adaptive")
 *   sshPort        where the guest's port 22 is to be reached
 * and, in debuggable builds only:
 *   api            boolean: serve the test API on 127.0.0.1:7341; also headless then
 *   headless       boolean: --headless or not, when "api" should not decide it
 *   args           the core's arguments after argv[0], split on white space; "@files@" is files/
 *   more           more arguments for this boot only
 *   env.NAME       environment variable NAME, set after the app's own, so it wins
 *   javacheck      seconds after the start to make the Java runtime take faults (see javaCheck)
 */
public class CoreService extends Service {
    /** How a screen binds this service. BIND_IMPORTANT puts the core's process in the scheduling group of the
     *  screen's own ("top app") while that is in front: without it Android keeps the process off the fastest
     *  core and at low clocks (Pixel 8a: Epic Citadel at 19 fps with that core idle). */
    public static final int BIND_FLAGS = BIND_AUTO_CREATE | BIND_IMPORTANT;

    static final String TAG = "purplish";
    private static final String ACTION_START = "org.purplish.app.START";
    private static final String ACTION_SHUT_DOWN = "org.purplish.app.SHUT_DOWN";   // the notification's button
    private static final String ACTION_ENDING = "org.purplish.app.ENDING";   // only to stop being sticky
    static final int PORT = 7341;
    private static final int NOTIFICATION = 1;
    private static final int LOGS_KEPT = 5;
    private static final long SHUT_DOWN_MS = 20_000;   // the guest's time to shut down before it is forced
    private static final long FORCED_MS = 5_000;       // and the host's, before the process is killed
    private static final long BACKGROUND_TRIM_MS = 30_000;

    static {
        System.loadLibrary("corelaunch");   // small; libpurplish.so is loaded by the launch, after the environment
    }

    private static native int nativeLog(String log, String dir);

    static native int nativePlan(String lib, String[] argv);

    private static native int nativeStart(String lib, String[] argv, String overlay, String pkg, String work);

    /** purplish_core_network_changed(): new DNS servers, comma separated, or null to keep them. */
    private static native void nativeNetworkChanged(String dns);

    // plat/android/app.h. The ones for the sensors are for Sensors.java.
    private static native void nativeSetSurface(Surface surface);
    private static native void nativeTouches(long[] ids, int[] phases, int[] xy);
    private static native void nativeButton(int button, boolean down);
    private static native void nativeSetActive(boolean active);
    private static native void nativeInCall(boolean call);
    private static native void nativeSetOption(String name, String value);
    private static native void nativeFiles(String root, String overlay, String[] words, String out);
    private static native void nativeTrimMemory(int level);
    private static native void nativeBattery(int percent, boolean charging, boolean external);
    private static native byte[] nativeStatus();   // UTF-8, as the two below
    private static native byte[] nativeInstallStatus();
    private static native byte[] nativeInstallIpa(byte[] path);
    private static native int nativeShutDown(boolean force);
    static native int nativeWanted();
    static native void nativeMotion(float[] accel, float[] gyro, float[] mag);
    static native void nativeLocation(double lat, double lon, double accuracy, double alt, double speed, double course);
    static native void nativeLocationClear();
    static native void nativeRotation(int r);
    static native long nativeSpeechWait();
    static native short[] nativeSpeechPcm(long id);
    static native boolean nativeSpeechWanted(long id);
    static native void nativeSpeechHeard(long id, byte[] text, String error);

    // One per process, like the run: the service object itself can be destroyed and made again while there is none.
    private static boolean claimed;           // a start was accepted; guarded by CoreService.class
    private static volatile boolean launched; // the library is being loaded or runs
    private static volatile boolean started;  // its thread was made
    // The last run ended in a guest restart and the boot that follows has not begun.
    private static volatile boolean restarting;
    private static volatile String runningFw = "";
    private static volatile int port;
    private static volatile RunRecord.End ended;   // the last run before this process's
    private static CountDownLatch resolved;

    private final Handler main = new Handler(Looper.getMainLooper());
    private ConnectivityManager.NetworkCallback network;
    private BroadcastReceiver battery;

    // The UI's listener, and whether it is in front. Guarded by ui.
    private final Object ui = new Object();
    private ICoreListener listener;
    private IBinder.DeathRecipient listenerDeath;
    private static final Object activeLock = new Object();
    private static volatile boolean active;   // of the process, as the core is
    private Handler statusThread;
    private String sentKey = "";

    private final ICore.Stub binder = new ICore.Stub() {
        @Override
        public boolean start(Bundle options) {
            return CoreService.this.start(options == null ? new Bundle() : options);
        }

        @Override
        public String status() {
            return CoreService.this.status().toString();
        }

        @Override
        public void listen(ICoreListener l) {
            setListener(l);
        }

        @Override
        public void setSurface(Surface surface) {
            nativeSetSurface(surface);
            if (surface != null) surface.release();   // this process's handle; the core holds its own
        }

        @Override
        public void touches(long[] ids, int[] phases, int[] xy) {
            nativeTouches(ids, phases, xy);
        }

        @Override
        public void button(int button, boolean down) {
            nativeButton(button, down);
        }

        @Override
        public void setActive(boolean a) {
            CoreService.this.setActive(a);
        }

        @Override
        public void setOptions(Bundle options) {
            SharedPreferences.Editor kept = getSharedPreferences(OPTIONS, MODE_PRIVATE).edit();
            for (String name : options.keySet()) {
                String value = options.getString(name);
                if (value == null) continue;
                kept.putString(name, value);
                if (name.equals("fps")) showsFps = value.equals("1");
                if (name.equals("monitor")) showsMemory = value.equals("1");
                nativeSetOption(name, value);
            }
            kept.apply();
        }

        @Override
        public void setLocationAllowed(boolean allowed) {
            locationAllowed = allowed;
            if (!allowed) followSensors(0);   // the next status brings back what else is wanted
        }

        @Override
        public String installApp(ParcelFileDescriptor ipa, String name) {
            return CoreService.this.installApp(ipa, name);
        }

        @Override
        public void files(String[] words, String out) {
            if (guestRoot != null) nativeFiles(guestRoot, guestOverlay, words, out);
        }

        @Override
        public boolean shutDown(boolean force) {
            return CoreService.this.shutDown(force);
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        sensors = new Sensors(this, new Sensors.Core() {
            public void location(double lat, double lon, double accuracy, double alt, double speed, double course) {
                nativeLocation(lat, lon, accuracy, alt, speed, course);
            }
            public void locationClear() { nativeLocationClear(); }
            public void rotation(int quarterTurns) { nativeRotation(quarterTurns); }
        });
        getSharedPreferences(OPTIONS, MODE_PRIVATE).getAll().forEach((name, value) -> nativeSetOption(name, "" + value));
        resolvePrevious();
    }

    private volatile String guestRoot, guestOverlay;   // of the iOS that runs

    private static final String OPTIONS = "core-options";   // this process alone reads and writes it
    private Sensors sensors;
    /** The person's "Location" switch. iOS keeps its GPS open from boot, so "wanted" alone does not say it. */
    private volatile boolean locationAllowed;

    /** What the guest uses of the phone's location (and, for the screen's turn, sensors); nothing while not in front. */
    private void followSensors(int wanted) {
        main.post(() -> sensors.update(!active ? 0 : locationAllowed ? wanted : wanted & ~8));
    }

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    @Override
    public boolean onUnbind(Intent intent) {
        Log.i(TAG, "core: no client is left");
        synchronized (ui) {
            forgetListener();
        }
        detach();
        return true;   // so that this is called again after the next bind
    }

    @Override
    public void onDestroy() {
        sensors.update(0);
        if (network != null) getSystemService(ConnectivityManager.class).unregisterNetworkCallback(network);
        network = null;
        if (battery != null) unregisterReceiver(battery);
        battery = null;
        synchronized (ui) {
            if (statusThread != null) statusThread.getLooper().quit();
            statusThread = null;
        }
        super.onDestroy();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? null : intent.getAction();
        if (ACTION_ENDING.equals(action)) return START_NOT_STICKY;
        if (ACTION_SHUT_DOWN.equals(action)) {
            Log.i(TAG, "core: shut down asked from the notification");
            if (!shutDown(false)) shutDown(true);
            if (!isClaimed()) stopSelf(startId);
            return START_NOT_STICKY;
        }
        if (ACTION_START.equals(action)) {
            claim();   // start() has, unless this process is not the one it was asked in
            foreground();
            Bundle options = intent.getBundleExtra("options");
            boot(options == null ? new Bundle() : options);
        } else if (intent == null) {
            // Android made this process anew after the last one died: a guest restart, or a crash or a kill.
            new Thread(() -> {
                RunRecord.End end = awaitPrevious();
                main.post(() -> {
                    if (end != null && end.restart != null && restarting && claim()) {
                        Log.i(TAG, "core: iOS restarted, booting it again");
                        foreground();
                        boot(end.restart);
                    } else if (!isClaimed()) {
                        stopForeground(Service.STOP_FOREGROUND_REMOVE);
                        stopSelf(startId);
                    }
                });
            }, "purplish-restart").start();
        }
        return START_STICKY;
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (launched) Log.i(TAG, "core: trim memory " + level);
        nativeTrimMemory(level);
    }

    @Override
    public void onLowMemory() {
        super.onLowMemory();
        Log.i(TAG, "core: low memory");
        nativeTrimMemory(TRIM_MEMORY_COMPLETE);
    }

    // ---- starting ----

    private static synchronized boolean claim() {
        if (claimed) return false;
        claimed = true;
        return true;
    }

    private static synchronized boolean isClaimed() {
        return claimed;
    }

    private static synchronized void unclaim() {
        claimed = false;
    }

    /** Called on the UI's main thread: claims the process and returns, the launch does the waiting. */
    private boolean start(Bundle options) {
        if (!claim()) {
            Log.i(TAG, "core: already running in pid " + Process.myPid() + ", start ignored");
            return false;
        }
        try {
            startForegroundService(new Intent(this, CoreService.class).setAction(ACTION_START)
                    .putExtra("options", options));
        } catch (RuntimeException e) {   // Android refuses it to an app in the background
            Log.e(TAG, "core: cannot start the service: " + e.getClass().getSimpleName());
            unclaim();
            return false;
        }
        restarting = false;   // a boot the client asked for is not the restart
        pushStatus();
        return true;
    }

    private boolean booted;   // main thread only

    private void boot(Bundle options) {
        if (booted || launched) return;
        booted = true;
        // Not on the main thread: a package's first start copies its overlay, and Android gives a service
        // some seconds there.
        new Thread(() -> {
            try {
                launch(options);
            } catch (Throwable e) {
                Log.e(TAG, "core: cannot start (see core.log)");   // the message can name the user's files
                note(this, "core: cannot start: " + e);
                RunRecord.failed(this, String.valueOf(e.getMessage()));
                end();
            }
        }, "purplish-launch").start();
    }

    private volatile boolean refused;   // the foreground, which the app has to get when it is in front again

    private void foreground() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel("core", "Emulator", NotificationManager.IMPORTANCE_LOW));
        Icon icon = Icon.createWithResource(this, android.R.drawable.ic_media_play);
        PendingIntent open = PendingIntent.getActivity(this, 0,
                getPackageManager().getLaunchIntentForPackage(getPackageName()), PendingIntent.FLAG_IMMUTABLE);
        PendingIntent shutDown = PendingIntent.getService(this, 1,
                new Intent(this, CoreService.class).setAction(ACTION_SHUT_DOWN), PendingIntent.FLAG_IMMUTABLE);
        Notification.Builder builder = new Notification.Builder(this, "core")
                .setSmallIcon(icon)
                .setContentTitle("Purplish")
                .setContentText("iOS is running")
                .setContentIntent(open)
                .addAction(new Notification.Action.Builder(icon, "Open", open).build())
                .addAction(new Notification.Action.Builder(icon, "Shut Down", shutDown).build())
                .setOngoing(true);
        Notification n = builder.build();
        // "specialUse": an emulator that keeps running is none of the other types, and dataSync stops
        // after 6 hours in 24 on Android 15. Below API 34 the type is not needed and not known.
        try {
            if (Build.VERSION.SDK_INT >= 34)
                startForeground(NOTIFICATION, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            else
                startForeground(NOTIFICATION, n);
            refused = false;
        } catch (IllegalStateException e) {   // ForegroundServiceStartNotAllowedException (API 31)
            Log.w(TAG, "core: Android refuses the foreground now: " + e.getClass().getSimpleName());
            refused = true;
            // Without it Android may end this process at any time: an ordinary notification asks for a tap, and the
            // app in front gets the foreground (setActive).
            nm.notify(NOTIFICATION, builder.setContentText("iOS restarted. Tap to keep it running").setOngoing(false)
                    .build());
        }
    }

    private void launch(Bundle options) throws Exception {
        boolean debuggable = (getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        if (!debuggable) {
            Bundle allowed = new Bundle();
            for (String name : new String[] {"fw", "package", "gl", "white", "jitCache", "perfLog", "pcache", "hz120", "hiRes6", "sshPort"})
                if (options.getString(name) != null) allowed.putString(name, options.getString(name));
            if (options.getBoolean("restarted")) allowed.putBoolean("restarted", true);
            options = allowed;
        } else {   // files/debug.env: NAME=value lines, as env.NAME options for the real UI's starts too
            File more = new File(getFilesDir(), "debug.env");
            if (more.isFile())
                for (String line : Files.readAllLines(more.toPath()))
                    if (line.indexOf('=') > 0)
                        options.putString("env." + line.substring(0, line.indexOf('=')), line.substring(line.indexOf('=') + 1));
        }
        awaitPrevious();   // the last run's record is replaced by this run's
        RunRecord.running(this, options);
        if (options.getBoolean("restarted")) setenv("IOSUSER_RESTARTED", "1");   // as the core's own: no --script again
        File files = getFilesDir();
        File logs = new File(files, "log");
        logs.mkdirs();
        for (int i = LOGS_KEPT - 1; i > 0; i--)
            new File(logs, i == 1 ? "core.log" : "core." + (i - 1) + ".log").renameTo(new File(logs, "core." + i + ".log"));
        File log = new File(logs, "core.log");
        File[] left = new File(getCacheDir(), "ipa").listFiles();   // installs an ended run did not take
        if (left != null)
            for (File dir : left) {
                File[] in = dir.listFiles();
                if (in != null) for (File f : in) f.delete();
                dir.delete();
            }

        // All of the environment before the libraries: the core reads some variables in static constructors.
        setenv("HOME", files.getPath());
        setenv("TMPDIR", getCacheDir().getPath());
        setenv("PURPLISH_DNS", String.join(",", dnsServers()));
        setenv("PURPLISH_TZ", TimeZone.getDefault().getID());
        setenv("PURPLISH_REGION", Locale.getDefault().getCountry());
        String zones = zoneData();
        if (zones != null) setenv("PURPLISH_ZONEINFO", zones);
        String roots = Guest.rootCertificates();
        if (roots != null) setenv("PURPLISH_CA_PATH", roots);
        File guest = Guest.unpack(this);
        if (guest != null) setenv("PURPLISH_GUEST_DIR", guest.getPath());
        setenv("PURPLISH_RAM_LIMIT_MB", Long.toString(ramLimitMb()));
        // The API listens on 127.0.0.1, which every app on the device can reach: a new secret for every start.
        String token = newToken();
        setenv("PURPLISH_API_TOKEN", token);
        // From the app's own screens. white: iOS 7 and later draw a black logo on white.
        if (options.getString("white") != null) setenv("IOSUSER_DEVICE_COLOR_POLICY", options.getString("white"));
        if (options.getString("jitCache") != null) setenv("IOSUSER_JIT_POOL_MB", options.getString("jitCache"));
        if (options.getString("perfLog") != null) {
            setenv("IOSUSER_PERF", "1");
            setenv("IOSUSER_PERF_LOG", new File(logs, "perf.log").getPath());
        }
        if (options.getString("pcache") != null) setenv("PURPLISH_PCACHE", options.getString("pcache"));
        if (options.getString("hz120") != null) setenv("PURPLISH_VSYNC_HZ", "120");
        if (options.getString("hiRes6") != null) setenv("PURPLISH_SCREEN_ADAPTIVE", "750x1334");
        if (options.getString("sshPort") != null) setenv("PURPLISH_SSH_PORT", options.getString("sshPort"));
        for (String k : options.keySet())
            if (k.startsWith("env.")) setenv(k.substring(4), options.getString(k, ""));

        int rc = nativeLog(log.getPath(), files.getPath());
        if (rc != 0) throw new IOException("core.log: errno " + rc);
        List<String> argv = arguments(options, files);
        String api = after(argv, "--api");
        if (api != null) port = Integer.parseInt(api.substring(api.lastIndexOf(':') + 1));
        if (port > 0) writeToken(files, System.getenv("PURPLISH_API_TOKEN"));
        else new File(files, "api.token").delete();
        String root = after(argv, "--root"), overlay = after(argv, "--overlay"), profile = after(argv, "--profile");
        String fw = options.getString("fw", "");
        runningFw = !fw.isEmpty() ? fw : profile != null ? profile.replace(':', '-') : "";
        new File(files, "ov").mkdirs();
        synchronized (activeLock) {
            nativeSetActive(active);
        }
        boolean known = overlay != null && root != null;
        guestOverlay = overlay;
        guestRoot = known ? root : null;
        launched = true;
        rc = nativeStart(getApplicationInfo().nativeLibraryDir + "/libpurplish.so", argv.toArray(new String[0]),
                known ? overlay : null, known ? new File(root).getParent() : null, known ? files.getPath() : null);
        if (rc != 0) throw new IOException("nativeStart: errno " + rc);
        started = true;
        Speech.start(this);
        main.post(this::watch);
        Log.i(TAG, "core: started in pid " + Process.myPid() + (port > 0 ? ", with the API" : ""));
        pushStatus();
        int javacheck = options.getInt("javacheck", 0);
        if (javacheck > 0) javaCheck(javacheck);
    }

    private static String after(List<String> argv, String name) {
        int at = argv.indexOf(name);
        return at >= 0 && at + 1 < argv.size() ? argv.get(at + 1) : null;
    }

    /**
     * The core's arguments. "args" gives them all. Else the package is the folder "package", else files/fw/&lt;fw>,
     * else what the tool built in files/state for the device of that name ("ios6.1.6-n81ap" is ios6.1.6:n81ap).
     * For the first and the last the shared host logic answers (BootPlan), with its overlay and environment, and
     * "more" adds core arguments to it ("--install @files@/x.ipa") for this boot only. A "package" with no "fw" says
     * itself which device it is for.
     * files/fw/&lt;fw> holds only a rootfs, pushed by tools/android-device.sh: the arguments are this class's own.
     */
    private List<String> arguments(Bundle options, File files) throws Exception {
        boolean named = options.containsKey("fw");
        String args = options.getString("args", "").trim(), fw = options.getString("fw", "ios6.1.4-n41ap");
        String pkg = options.getString("package", "").replace("@files@", files.getPath());
        boolean api = options.getBoolean("api"), headless = options.getBoolean("headless", api);
        if (args.isEmpty() && pkg.isEmpty() && new File(files, "fw/" + fw).isDirectory())
            args = defaultArgs(fw, options.getString("gl", "off"), api, headless);
        List<String> argv = new ArrayList<>();
        if (!args.isEmpty()) {
            argv.add("ios-user");
            for (String a : args.split("\\s+")) argv.add(a.replace("@files@", files.getPath()));
            return argv;
        }
        if (options.containsKey("gl")) setenv("PURPLISH_GL", options.getString("gl"));
        // --on-reboot exit: the core's own restart is an execv of itself, which in an app is app_process.
        List<String> extra = new ArrayList<>(Arrays.asList("--on-reboot", "exit"));
        if (api) extra.addAll(Arrays.asList("--api", "127.0.0.1:" + PORT));
        for (String a : options.getString("more", "").trim().split("\\s+"))
            if (!a.isEmpty()) extra.add(a.replace("@files@", files.getPath()));
        BootPlan plan = BootPlan.of(this, pkg.isEmpty() || named ? profile(fw) : "", pkg, headless, extra);
        plan.apply();
        return plan.argv;
    }

    private static String profile(String fw) {
        int cut = fw.lastIndexOf('-');
        return cut < 0 ? fw : fw.substring(0, cut) + ":" + fw.substring(cut + 1);
    }

    static String defaultArgs(String fw, String gl, boolean api, boolean headless) {
        String dir = "@files@/fw/" + fw;
        // --on-reboot exit: the core's own restart is an execv of itself, which in an app is app_process.
        return "--root " + dir + "/rootfs --overlay @files@/ov/" + fw + " --devicetree " + dir + "/DeviceTree.bin"
                + " --profile " + profile(fw) + (headless ? " --headless" : "") + " --gl " + gl + " --on-reboot exit"
                + (api ? " --api 127.0.0.1:" + PORT : "") + " /sbin/launchd";
    }

    private void setenv(String name, String value) throws ErrnoException {
        Os.setenv(name, value, true);
    }

    // ---- while it runs ----

    /** The host's state the guest follows: main thread. */
    private void watch() {
        watchNetwork();
        battery = new BroadcastReceiver() {
            @Override
            public void onReceive(Context c, Intent i) {
                int level = i.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
                int scale = i.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
                int status = i.getIntExtra(BatteryManager.EXTRA_STATUS, -1);
                if (level >= 0 && scale > 0)
                    nativeBattery(level * 100 / scale, status == BatteryManager.BATTERY_STATUS_CHARGING
                            || status == BatteryManager.BATTERY_STATUS_FULL,
                            i.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0);
            }
        };
        registerReceiver(battery, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));   // sticky: one comes at once
    }

    private final Runnable backgroundTrim = () -> {
        Log.i(TAG, "core: in the background for " + BACKGROUND_TRIM_MS / 1000 + " s, trim memory");
        nativeTrimMemory(TRIM_MEMORY_UI_HIDDEN);
    };

    private void setActive(boolean a) {
        synchronized (activeLock) {
            if (active == a) return;
            active = a;
            Log.i(TAG, "core: the app is " + (a ? "in front" : "in the background"));
            nativeSetActive(a);
        }
        // The iPhone app frees what it can when it goes to the background. Here another activity (a file picker)
        // does that too, so only after a while.
        main.removeCallbacks(backgroundTrim);
        if (!a && launched) main.postDelayed(backgroundTrim, BACKGROUND_TRIM_MS);
        if (!a) followSensors(0);
        if (a) {
            if (refused) main.post(this::foreground);
            pushStatus();
        }
    }

    /** The UI is gone: nothing is drawn any more. */
    private void detach() {
        nativeSetSurface(null);
        setActive(false);
    }

    private void forgetListener() {   // ui held
        if (listener != null) listener.asBinder().unlinkToDeath(listenerDeath, 0);
        listener = null;
        listenerDeath = null;
    }

    private void setListener(ICoreListener l) {
        synchronized (ui) {
            forgetListener();
            if (l == null) return;
            IBinder b = l.asBinder();
            listenerDeath = () -> {
                synchronized (ui) {
                    if (listener == null || listener.asBinder() != b) return;   // a newer UI has taken its place
                    listener = null;
                    listenerDeath = null;
                }
                Log.i(TAG, "core: the UI's process is gone");
                detach();
            };
            try {
                b.linkToDeath(listenerDeath, 0);
            } catch (RemoteException e) {
                return;
            }
            listener = l;
            sentKey = "";
            if (statusThread == null) {
                HandlerThread t = new HandlerThread("purplish-status");
                t.start();
                statusThread = new Handler(t.getLooper());
            }
        }
        pushStatus();
    }

    private final Runnable statusPoll = this::sendStatus;
    private volatile boolean showsFps, showsMemory;   // the counts are on the screen: a status each second
    private long countsSent;   // the status thread's own

    private void pushStatus() {
        synchronized (ui) {
            if (statusThread == null) return;
            statusThread.removeCallbacks(statusPoll);
            statusThread.post(statusPoll);
        }
    }

    /** Sends the status when what the contract names has changed; looks again in a while. */
    private void sendStatus() {
        ICoreListener to;
        synchronized (ui) {
            to = listener;
        }
        if (to == null) return;
        JSONObject s = status();
        followSensors(s.optInt("wanted"));
        followCalls(s.optBoolean("running"));
        String key = s.optString("phase") + s.optInt("width") + "x" + s.optInt("height") + s.optBoolean("lit")
                + s.optInt("wanted") + s.optString("install") + s.optBoolean("restarting") + s.optBoolean("running") + s.optBoolean("started") + s.optString("exit") + s.optString("fw");
        boolean send;
        synchronized (ui) {
            send = to == listener && !key.equals(sentKey);
            if (send) sentKey = key;
        }
        long now = SystemClock.elapsedRealtime();
        if ((showsFps || showsMemory) && active && now - countsSent >= 1000) {
            send = true;
            countsSent = now;
        }
        if (send)
            try {
                to.changed(s.toString());
            } catch (RemoteException ignored) {   // its death notice follows
            }
        synchronized (ui) {
            if (statusThread == null) return;
            statusThread.removeCallbacks(statusPoll);
            statusThread.postDelayed(statusPoll, active ? 250 : 1000);
        }
    }

    /** Android leaves an app's sound on while a phone call rings or runs, unless the app sees to it. Asking for the
     *  sound focus would tell, but would also stop other apps' music, which goes on beside iOS as on the iPhone. */
    private void followCalls(boolean running) {
        if (!running || !active) return;
        int mode = getSystemService(AudioManager.class).getMode();
        nativeInCall(mode == AudioManager.MODE_RINGTONE || mode == AudioManager.MODE_IN_CALL);
    }

    private JSONObject status() {
        try {
            String core = launched ? utf8(nativeStatus()) : null;
            String install = launched ? utf8(nativeInstallStatus()) : null;
            JSONObject s = core != null ? new JSONObject(core) : new JSONObject()
                    .put("phase", isClaimed() ? "starting" : "ended").put("width", 0).put("height", 0)
                    .put("lit", false).put("frames", 0).put("presented", 0).put("wanted", 0).put("error", "");
            RunRecord.End end = ended;
            if (install != null) s.put("install", appNames(new JSONObject(install)));
            return s.put("restarting", restarting && !started).put("fw", runningFw).put("running", isClaimed()).put("started", started).put("pid", Process.myPid()).put("api", port)
                    .put("exit", end == null ? "" : end.text).put("exitAsked", end != null && end.asked)
                    .put("log", lastLogLine());
        } catch (JSONException e) {
            throw new IllegalStateException("the core's status is not JSON", e);
        }
    }

    // The core names an app by the file installApp() made for it.
    private static JSONObject appNames(JSONObject install) throws JSONException {
        for (String key : new String[] {"now", "last"}) {
            String name = install.optString(key);
            if (name.regionMatches(true, name.length() - 4, ".ipa", 0, 4))
                install.put(key, name.substring(0, name.length() - 4));
        }
        return install;
    }

    private static String utf8(byte[] b) {
        return b == null ? null : new String(b, StandardCharsets.UTF_8);
    }

    private String lastLogLine() {
        try (RandomAccessFile r = new RandomAccessFile(new File(getFilesDir(), "log/core.log"), "r")) {
            byte[] b = new byte[(int) Math.min(r.length(), 1000)];
            r.seek(r.length() - b.length);
            r.readFully(b);
            String[] lines = new String(b, StandardCharsets.UTF_8).split("\n");
            return lines.length == 0 ? "" : lines[lines.length - 1];
        } catch (IOException e) {
            return "";
        }
    }

    // ---- installing ----

    private String installApp(ParcelFileDescriptor ipa, String name) {
        try (ParcelFileDescriptor fd = ipa) {
            if (!launched) return "iOS is not running";
            if (fd == null) return "no file";
            // The core's name for it: the file's own, without what would lead elsewhere.
            String safe = name == null ? "" : name.replaceAll("[/\\p{Cntrl}]", "_");
            while (safe.getBytes(StandardCharsets.UTF_8).length > 200) safe = safe.substring(safe.length() / 4);
            if (safe.isEmpty() || safe.equals(".") || safe.equals("..")) safe = "app.ipa";
            File dir = new File(getCacheDir(), "ipa/" + System.nanoTime());   // of its own, so the name can stay
            dir.mkdirs();
            File copy = new File(dir, safe);
            try (InputStream in = new FileInputStream(fd.getFileDescriptor());
                    OutputStream out = new FileOutputStream(copy)) {
                Guest.copy(in, out);
            } catch (IOException e) {
                copy.delete();
                dir.delete();
                return "cannot copy the file";
            }
            String why = utf8(nativeInstallIpa(copy.getPath().getBytes(StandardCharsets.UTF_8)));
            copy.delete();   // the core has taken it away, unless it refused it
            dir.delete();
            Log.i(TAG, "core: install " + (why == null ? "queued" : "refused"));
            return why;
        } catch (IOException e) {   // closing
            return "cannot read the file";
        }
    }

    // ---- ending ----

    private boolean shutDown(boolean force) {
        if (!isClaimed()) {
            if (!restarting) return false;
            restarting = false;   // the boot after the restart has not been made yet: leave it unmade
            pushStatus();
            return true;
        }
        RunRecord.stopping(this);   // first: the core can be gone before this returns
        int asked = launched ? nativeShutDown(force) : 0;
        Log.i(TAG, "core: shut down" + (force ? ", forced" : "") + (asked == 1 ? "" : ": the core cannot be asked"));
        if (asked != 1 && !force) {
            RunRecord.notStopping(this);
            return false;
        }
        try {
            startService(new Intent(this, CoreService.class).setAction(ACTION_ENDING));
        } catch (IllegalStateException e) {   // in the background: the new process finds the run was asked to stop
            Log.i(TAG, "core: stays sticky");
        }
        if (asked != 1) {
            main.postDelayed(this::end, 100);   // after the binder's answer
            return true;
        }
        if (!force)
            main.postDelayed(() -> {
                Log.w(TAG, "core: the guest has not shut down, forcing it");
                nativeShutDown(true);
            }, SHUT_DOWN_MS);
        main.postDelayed(this::end, force ? FORCED_MS : SHUT_DOWN_MS + FORCED_MS);
        return true;
    }

    /** Ends this process, and with it whatever of the core runs. */
    private void end() {
        Log.i(TAG, "core: ending pid " + Process.myPid());
        stopForeground(Service.STOP_FOREGROUND_REMOVE);
        stopSelf();
        Process.killProcess(Process.myPid());
    }

    private void resolvePrevious() {
        synchronized (CoreService.class) {
            if (resolved != null) return;
            resolved = new CountDownLatch(1);
        }
        JSONObject run = RunRecord.unresolved(this);
        if (run == null) {
            ended = RunRecord.last(this);
            resolved.countDown();
            return;
        }
        Context app = getApplicationContext();
        new Thread(() -> {
            ended = RunRecord.resolve(app, run);
            restarting = ended.restart != null && !isClaimed();
            Log.i(TAG, "core: the last run: " + (ended.text.startsWith("cannot start") ? "cannot start" : ended.text)
                    + (ended.asked ? ", as asked" : ""));
            resolved.countDown();
            // The dead run's notification can outlive it (seen: shut down, with the UI still bound).
            if (ended.restart == null)
                main.post(() -> {
                    if (isClaimed()) return;
                    stopForeground(Service.STOP_FOREGROUND_REMOVE);
                    getSystemService(NotificationManager.class).cancel(NOTIFICATION);
                });
            pushStatus();
        }, "purplish-exit").start();
    }

    private RunRecord.End awaitPrevious() {
        try {
            resolved.await(20, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        return ended;
    }

    // ---- the host ----

    /** The servers of the default network; Android has no /etc/resolv.conf to read them from. */
    private List<String> dnsServers() {
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        Network net = cm.getActiveNetwork();
        return dnsOf(net == null ? null : cm.getLinkProperties(net));
    }

    private static List<String> dnsOf(LinkProperties lp) {
        List<String> out = new ArrayList<>();
        if (lp != null)
            for (InetAddress a : lp.getDnsServers()) {
                String s = a.getHostAddress();
                int scope = s.indexOf('%');
                out.add(scope < 0 ? s : s.substring(0, scope));
            }
        return out;
    }

    private void watchNetwork() {
        network = new ConnectivityManager.NetworkCallback() {
            @Override
            public void onLinkPropertiesChanged(Network n, LinkProperties lp) {
                List<String> dns = dnsOf(lp);
                Log.i(TAG, "core: network, " + dns.size() + " DNS servers");
                nativeNetworkChanged(dns.isEmpty() ? null : String.join(",", dns));
            }

            @Override
            public void onLost(Network n) {
                nativeNetworkChanged(null);
            }
        };
        getSystemService(ConnectivityManager.class).registerDefaultNetworkCallback(network);
    }

    /** Android's time zone rules in one file, wherever this version of it lets an app read them. */
    private static String zoneData() {
        String use = null;
        for (String p : new String[] {"/apex/com.android.tzdata/etc/tz/tzdata", "/system/usr/share/zoneinfo/tzdata"}) {
            boolean ok;
            try (FileInputStream in = new FileInputStream(p)) {
                ok = in.read() >= 0;
            } catch (IOException e) {
                ok = false;
            }
            Log.i(TAG, "core: zone data " + p + (ok ? " readable" : " not readable"));
            if (ok && use == null) use = p;
        }
        return use;
    }

    /**
     * Android sets no limit on an app's native memory: lmkd kills when the device runs short. The core treats
     * this many as its budget (it also never counts on more than MemAvailable): half of the device's memory.
     */
    private long ramLimitMb() {
        ActivityManager.MemoryInfo m = new ActivityManager.MemoryInfo();
        getSystemService(ActivityManager.class).getMemoryInfo(m);
        Log.i(TAG, "core: memory total " + (m.totalMem >> 20) + " MB, available " + (m.availMem >> 20)
                + " MB, low below " + (m.threshold >> 20) + " MB");
        return m.totalMem >> 21;
    }

    private static String newToken() {
        byte[] b = new byte[16];
        new SecureRandom().nextBytes(b);
        StringBuilder s = new StringBuilder();
        for (byte x : b) s.append(String.format(Locale.ROOT, "%02x", x & 0xff));
        return s.toString();
    }

    /** This run's token in a private file, so that a test can read it with run-as. Never in logcat. */
    private static void writeToken(File files, String token) throws IOException {
        File f = new File(files, "api.token"), tmp = new File(files, "api.token.new");
        Files.write(tmp.toPath(), token.getBytes(StandardCharsets.US_ASCII));
        if (!tmp.renameTo(f)) throw new IOException("cannot write " + f);
    }

    // ---- javacheck: the runtime's own implicit checks are SIGSEGVs; do they still work next to the core's handlers?

    private static volatile Object nothing;
    private static int depth;

    private static int hash() {
        return nothing.hashCode();
    }

    private static int recurse(int n) {
        depth = n;
        return recurse(n + 1) + 1;
    }

    private void javaCheck(int after) {
        Thread t = new Thread(() -> {
            try {
                Thread.sleep(after * 1000L);
            } catch (InterruptedException e) {
                return;
            }
            int npe = 0, soe = 0;
            for (int i = 0; i < 200000; i++)
                try {
                    hash();
                } catch (NullPointerException e) {
                    npe++;
                }
            for (int i = 0; i < 50; i++)
                try {
                    recurse(0);
                } catch (StackOverflowError e) {
                    soe++;
                }
            String s = "javacheck: NullPointerException " + npe + "/200000, StackOverflowError " + soe
                    + "/50 (depth " + depth + ")";
            Log.i(TAG, s);
            note(this, s);
        }, "javacheck");
        t.start();
    }

    /** A line for core.log from Java, where the file may not be the process's output yet. */
    static void note(Context c, String line) {
        new File(c.getFilesDir(), "log").mkdirs();
        try (FileOutputStream log = new FileOutputStream(new File(c.getFilesDir(), "log/core.log"), true)) {
            log.write((line + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.e(TAG, "cannot write core.log");
        }
    }
}
