package org.purplish.app;

import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.ServiceInfo;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.TimeZone;

/**
 * Runs the emulator core in its own process (":core"). The process belongs to one run of the core: when
 * the core ends, the process ends, and the next start makes a new one.
 *
 * Intent extras (debuggable builds only):
 *   args           the core's arguments after argv[0], split on white space; "@files@" is files/
 *   fw             firmware folder name under files/fw and files/ov (default "ios6.1.4-n41ap")
 *   gl             "on" or "off" (default "off"), for the default arguments
 *   env.NAME       environment variable NAME, set after the app's own, so it wins
 *   javacheck      seconds after the start to make the Java runtime take faults (see javaCheck)
 */
public class CoreService extends Service {
    static final String TAG = "purplish";
    static final String ACTION_STOP = "org.purplish.app.STOP";
    static final int INFO = IBinder.FIRST_CALL_TRANSACTION;
    static final int PORT = 7341;
    private static final int NOTIFICATION = 1;
    private static final int LOGS_KEPT = 5;

    private static native int nativeStart(String lib, String[] argv, String log, String dir);

    /** purplish_core_network_changed(): new DNS servers, comma separated, or null to keep them. */
    private static native void nativeNetworkChanged(String dns);

    private volatile boolean started;
    private volatile int port;
    private volatile String token = "";
    /** What this run was started with, for an activity that was recreated and has to restart it. */
    private volatile Bundle startedWith = new Bundle();
    private ConnectivityManager.NetworkCallback network;

    private final Binder binder = new Binder() {
        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
            if (code != INFO) return false;
            reply.writeInt(started ? 1 : 0);
            reply.writeInt(Process.myPid());
            reply.writeInt(port);
            reply.writeString(token);
            reply.writeBundle(startedWith);
            return true;
        }
    };

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    @Override
    public void onDestroy() {
        if (network != null) getSystemService(ConnectivityManager.class).unregisterNetworkCallback(network);
        network = null;
        super.onDestroy();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        foreground();
        if (intent == null || ACTION_STOP.equals(intent.getAction())) {
            Log.i(TAG, "core: stop asked, ending pid " + Process.myPid());
            stopForeground(Service.STOP_FOREGROUND_REMOVE);
            stopSelf();
            Process.killProcess(Process.myPid());
        } else if (started) {
            Log.i(TAG, "core: already running in pid " + Process.myPid() + ", start ignored");
        } else {
            try {
                launch(intent.getExtras() == null ? new Bundle() : intent.getExtras());
            } catch (Throwable e) {
                Log.e(TAG, "core: cannot start", e);
                note("core: cannot start: " + e);   // the activity shows the end of the log
                Process.killProcess(Process.myPid());
            }
        }
        return START_NOT_STICKY;
    }

    private void foreground() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel("core", "Emulator", NotificationManager.IMPORTANCE_LOW));
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, MainActivity.class),
                PendingIntent.FLAG_IMMUTABLE);
        Notification n = new Notification.Builder(this, "core")
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentTitle("Purplish")
                .setContentText("iOS is running")
                .setContentIntent(open)
                .setOngoing(true)
                .build();
        // "specialUse": an emulator that keeps running is none of the other types, and dataSync stops
        // after 6 hours in 24 on Android 15. Below API 34 the type is not needed and not known.
        if (Build.VERSION.SDK_INT >= 34)
            startForeground(NOTIFICATION, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        else
            startForeground(NOTIFICATION, n);
    }

    private void launch(Bundle extras) throws Exception {
        if ((getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) == 0) extras = new Bundle();
        File files = getFilesDir();
        File logs = new File(files, "log");
        logs.mkdirs();
        for (int i = LOGS_KEPT - 1; i > 0; i--)
            new File(logs, i == 1 ? "core.log" : "core." + (i - 1) + ".log").renameTo(new File(logs, "core." + i + ".log"));
        File log = new File(logs, "core.log");

        // All of the environment before the libraries: the core reads some variables in static constructors.
        setenv("HOME", files.getPath());
        setenv("TMPDIR", getCacheDir().getPath());
        setenv("PURPLISH_DNS", String.join(",", dnsServers()));
        setenv("PURPLISH_TZ", TimeZone.getDefault().getID());
        setenv("PURPLISH_REGION", Locale.getDefault().getCountry());
        String zones = zoneData();
        if (zones != null) setenv("PURPLISH_ZONEINFO", zones);
        String roots = rootCertificates();
        if (roots != null) setenv("PURPLISH_CA_PATH", roots);
        File guest = unpackGuest(files);
        if (guest != null) setenv("PURPLISH_GUEST_DIR", guest.getPath());
        setenv("PURPLISH_RAM_LIMIT_MB", Long.toString(ramLimitMb()));
        // The API listens on 127.0.0.1, which every app on the device can reach: a new secret for every start.
        setenv("PURPLISH_API_TOKEN", newToken());
        for (String k : extras.keySet())
            if (k.startsWith("env.")) setenv(k.substring(4), extras.getString(k, ""));
        token = System.getenv("PURPLISH_API_TOKEN");
        writeToken(files, token);

        List<String> argv = new ArrayList<>();
        argv.add("ios-user");
        String args = extras.getString("args", "").trim();
        if (args.isEmpty()) args = defaultArgs(extras.getString("fw", "ios6.1.4-n41ap"), extras.getString("gl", "off"));
        for (String a : args.split("\\s+")) argv.add(a.replace("@files@", files.getPath()));
        int at = argv.indexOf("--api");
        if (at >= 0 && at + 1 < argv.size()) {
            String v = argv.get(at + 1);
            port = Integer.parseInt(v.substring(v.lastIndexOf(':') + 1));
        }
        new File(files, "ov").mkdirs();
        System.loadLibrary("corelaunch");
        int rc = nativeStart(getApplicationInfo().nativeLibraryDir + "/libpurplish.so", argv.toArray(new String[0]),
                log.getPath(), files.getPath());
        if (rc != 0) throw new IOException("nativeStart: errno " + rc);
        startedWith = new Bundle(extras);
        started = true;
        watchNetwork();
        Log.i(TAG, "core: started in pid " + Process.myPid() + ", log " + log);
        int javacheck = extras.getInt("javacheck", 0);
        if (javacheck > 0) javaCheck(javacheck);
    }

    static String defaultArgs(String fw, String gl) {
        String dir = "@files@/fw/" + fw;
        int cut = fw.lastIndexOf('-');
        String profile = cut < 0 ? fw : fw.substring(0, cut) + ":" + fw.substring(cut + 1);
        // --on-reboot exit: the core's own restart is an execv of itself, which in an app is app_process.
        return "--root " + dir + "/rootfs --overlay @files@/ov/" + fw + " --devicetree " + dir + "/DeviceTree.bin"
                + " --profile " + profile + " --headless --gl " + gl + " --on-reboot exit"
                + " --api 127.0.0.1:" + PORT + " /sbin/launchd";
    }

    private void setenv(String name, String value) throws ErrnoException {
        Os.setenv(name, value, true);
    }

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
                Log.i(TAG, "core: network, DNS " + dns);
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
     * The guest helpers of the APK (assets/guest) as files, unpacked again only when the APK brought other ones.
     * Null when this APK has none.
     */
    private File unpackGuest(File files) throws IOException {
        String stamp;
        try (InputStream in = getAssets().open("guest.stamp")) {
            stamp = new String(readAll(in), StandardCharsets.UTF_8);
        } catch (FileNotFoundException e) {
            return null;
        }
        File dir = new File(files, "guest"), mark = new File(dir, ".stamp");
        if (mark.isFile() && stamp.equals(new String(Files.readAllBytes(mark.toPath()), StandardCharsets.UTF_8)))
            return dir;
        dir.mkdirs();
        mark.delete();
        File[] old = dir.listFiles();
        if (old != null)
            for (File f : old) f.delete();
        for (String name : getAssets().list("guest"))
            try (InputStream in = getAssets().open("guest/" + name)) {
                Files.copy(in, new File(dir, name).toPath());
            }
        Files.write(mark.toPath(), stamp.getBytes(StandardCharsets.UTF_8));   // last: a half unpacked folder has none
        Log.i(TAG, "core: guest helpers unpacked to " + dir);
        return dir;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] b = new byte[4096];
        for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
        return out.toByteArray();
    }

    /**
     * Android sets no limit on an app's native memory: lmkd kills when the device runs short. The core treats
     * this many as its budget (it also never counts on more than MemAvailable): half of the device's memory.
     */
    /**
     * The folder of the system's root certificates, for the core's own HTTPS requests (curl there has none
     * built in): the Conscrypt module's (API 34 and later), else the system partition's. Null when neither is
     * there. Certificates the user installed are not included.
     */
    private static String rootCertificates() {
        for (String dir : new String[] {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
            String[] all = new File(dir).list();
            if (all == null || all.length == 0) continue;
            Log.i(TAG, "core: " + all.length + " root certificates in " + dir);
            return dir;
        }
        Log.w(TAG, "core: no folder of root certificates can be read");
        return null;
    }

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
            note(s);
        }, "javacheck");
        t.start();
    }

    private void note(String line) {
        try (FileOutputStream log = new FileOutputStream(new File(getFilesDir(), "log/core.log"), true)) {
            log.write((line + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.e(TAG, "log", e);
        }
    }
}
