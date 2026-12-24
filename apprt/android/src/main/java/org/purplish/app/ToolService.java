package org.purplish.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;

/**
 * The package tool in a process of its own (:tool): libpurplish.so's purplish_tool_main. Extra "args" (string array)
 * is the command line after "purplish --state files/state"; "@files@" in it is the app's files folder. Output:
 * files/log/tool.log, the end: tool.log.res. The process ends with the job, so the next start is a new one.
 *
 * In the foreground while the job runs: building a package takes half a minute to some minutes, a download with it
 * longer. The type is dataSync, which Android names for import and local file processing. It is limited to 6 hours
 * in 24 on Android 15; shortService would end after 3 minutes, which a build on a slow phone can exceed.
 */
public class ToolService extends Service {
    private static final int NOTIFICATION = 2;
    private static final String TAG = "purplish-tool";
    private boolean running;

    private static native int nativeRun(String lib, String[] argv, String log);

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        foreground();
        String[] args = intent == null ? null : intent.getStringArrayExtra("args");
        if (running) {
            Log.w(TAG, "a job is running, start ignored");
        } else {
            try {
                if (args == null) throw new IOException("no extra \"args\"");
                run(args);
                running = true;
            } catch (IOException | ErrnoException | RuntimeException | UnsatisfiedLinkError e) {
                // Not left as an idle process: the activity would take it for a job that runs.
                Log.e(TAG, "not started", e);
                Process.killProcess(Process.myPid());
            }
        }
        return START_NOT_STICKY;
    }

    private void foreground() {
        getSystemService(NotificationManager.class)
                .createNotificationChannel(new NotificationChannel("tool", "Packages", NotificationManager.IMPORTANCE_LOW));
        PendingIntent open = PendingIntent.getActivity(this, 0, new Intent(this, MainActivity.class),
                PendingIntent.FLAG_IMMUTABLE);
        Notification n = new Notification.Builder(this, "tool")
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setContentTitle("Purplish")
                .setContentText("Working on an iOS package")
                .setContentIntent(open)
                .setOngoing(true)
                .setProgress(0, 0, true)
                .build();
        startForeground(NOTIFICATION, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
    }

    private void run(String[] args) throws IOException, ErrnoException {
        File files = getFilesDir(), log = new File(files, "log"), state = new File(files, "state");
        log.mkdirs();
        state.mkdirs();
        List<String> argv = new ArrayList<>(List.of("purplish", "--state", state.getPath()));
        File guest = Guest.unpack(this);
        if (guest != null) argv.addAll(List.of("--resources", guest.getPath()));
        for (String a : args) argv.add(a.replace("@files@", files.getPath()));
        Os.setenv("HOME", files.getPath(), true);
        Os.setenv("TMPDIR", getCacheDir().getPath(), true);
        String roots = Guest.rootCertificates();
        if (roots != null) Os.setenv("PURPLISH_CA_PATH", roots, true);
        System.loadLibrary("toollaunch");
        int rc = nativeRun(getApplicationInfo().nativeLibraryDir + "/libpurplish.so", argv.toArray(new String[0]),
                           new File(log, "tool.log").getPath());
        if (rc != 0) throw new IOException("nativeRun: errno " + rc);
    }

    /** Android 15 and later: the hours for this type are used up. */
    @Override
    public void onTimeout(int startId, int fgsType) {
        Log.e(TAG, "stopped by Android: the time for " + fgsType + " is used up");
        Process.killProcess(Process.myPid());
    }

    @Override
    public IBinder onBind(Intent intent) {
        return tool;
    }

    /** ITool.aidl. A stand-in until the jobs are behind it. */
    private final ITool.Stub tool = new ITool.Stub() {
        private static final String NOT_YET =
                "{\"code\":\"failed\",\"message\":\"This is not built yet.\",\"detail\":\"stand-in\"}";

        @Override public String list() { return "{\"freeBytes\":0,\"wifiOnly\":true,\"devices\":[]}"; }
        @Override public String job() { return "{\"state\":\"none\"}"; }
        @Override public String identify(ParcelFileDescriptor ipsw) { return NOT_YET; }
        @Override public String startFile(ParcelFileDescriptor ipsw, String uri, long size) { return NOT_YET; }
        @Override public String startDownload(String device, String url, boolean keepIpsw) { return NOT_YET; }
        @Override public void setWifiOnly(boolean wifiOnly) { }
        @Override public void cancel() { }
        @Override public String resume() { return NOT_YET; }
        @Override public void dismiss() { }
        @Override public String eraseUserData(String device) { return NOT_YET; }
        @Override public String deleteIos(String device) { return NOT_YET; }
        @Override public String deleteIpsw(String device) { return NOT_YET; }
        @Override public void listen(IToolListener listener) { }
    };
}
