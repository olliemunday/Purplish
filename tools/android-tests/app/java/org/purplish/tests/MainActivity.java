package org.purplish.tests;

import android.app.Activity;
import android.os.Bundle;
import android.view.WindowManager;
import java.io.File;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Map;

/**
 * Runs one test as a child of the app, so it has the app's SELinux domain and system-call filter.
 * Extras: id (names filesDir/out/id.log and .res), limit (seconds), env ("A=1 B=2"), args (program first, no
 * spaces inside an argument; @T@ is an empty folder of this run).
 */
public class MainActivity extends Activity {
    private static boolean started;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        final String id = getIntent().getStringExtra("id");
        final String args = getIntent().getStringExtra("args");
        if (started || id == null || args == null) return;
        started = true;
        final String env = getIntent().getStringExtra("env");
        final int limit = getIntent().getIntExtra("limit", 120);
        final boolean keep = getIntent().getBooleanExtra("keepmask", false);
        new Thread(() -> run(id, args, env, limit, keep)).start();
    }

    private static void delete(File f) {
        File[] in = f.listFiles();
        if (in != null && !java.nio.file.Files.isSymbolicLink(f.toPath())) {
            f.setWritable(true);
            for (File c : in) delete(c);
        }
        f.delete();
    }

    private void run(String id, String args, String env, int limit, boolean keep) {
        try {
            File out = new File(getFilesDir(), "out");
            File tmp = new File(getFilesDir(), "t");
            delete(tmp);
            out.mkdirs();
            tmp.mkdirs();
            String libs = getApplicationInfo().nativeLibraryDir;
            ArrayList<String> cmd = new ArrayList<>();
            cmd.add(libs + "/librunner.so");
            if (keep) cmd.add("-k");
            cmd.add(Integer.toString(limit));
            cmd.add(new File(out, id + ".part").getPath());
            ArrayList<String> a = new ArrayList<>(Arrays.asList(args.split(" ")));
            cmd.add(libs + "/lib" + a.remove(0) + ".so");
            for (String s : a) cmd.add(s.replace("@T@", tmp.getPath()));
            ProcessBuilder pb = new ProcessBuilder(cmd);
            Map<String, String> e = pb.environment();
            e.put("TMPDIR", tmp.getPath());
            e.put("LD_LIBRARY_PATH", libs);   // the ASan runtime
            if (env != null && !env.isEmpty())
                for (String kv : env.split(" ")) e.put(kv.substring(0, kv.indexOf('=')), kv.substring(kv.indexOf('=') + 1));
            pb.directory(tmp);
            pb.redirectErrorStream(true);
            pb.redirectOutput(new File(out, id + ".log"));
            pb.start().waitFor();
            new File(out, id + ".part").renameTo(new File(out, id + ".res"));
        } catch (Exception x) {
            android.util.Log.e("ptests", "run " + id, x);
        }
    }
}
