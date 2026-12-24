package org.purplish.app;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

import java.io.File;

/**
 * The package tool in a process of its own (:tool): libpurplish.so's purplish_tool_main. Extra "args" (string array)
 * is the command line after "purplish --state files/state". Output: files/log/tool.log, the end: tool.log.res.
 * The process ends with the job, so the next start is a new one.
 */
public class ToolService extends Service {
    private static native int nativeRun(String lib, String[] argv, String log);

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String[] args = intent == null ? null : intent.getStringArrayExtra("args");
        if (args == null) {
            stopSelf(startId);
            return START_NOT_STICKY;
        }
        File log = new File(getFilesDir(), "log"), state = new File(getFilesDir(), "state");
        log.mkdirs();
        state.mkdirs();
        String[] argv = new String[args.length + 3];
        argv[0] = "purplish";
        argv[1] = "--state";
        argv[2] = state.getPath();
        System.arraycopy(args, 0, argv, 3, args.length);
        System.loadLibrary("toollaunch");
        int rc = nativeRun(getApplicationInfo().nativeLibraryDir + "/libpurplish.so", argv,
                           new File(log, "tool.log").getPath());
        if (rc != 0) Log.e("purplish-tool", "not started: " + rc);
        return START_NOT_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
