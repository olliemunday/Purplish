package org.purplish.app;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;

/**
 * What `purplish boot` answers for a package: it makes the overlay, and libbootplan.so (cpp/bootplan.c) hands back
 * the arguments and the environment it would have started the core with.
 */
final class BootPlan {
    final List<String> argv = new ArrayList<>();
    final Map<String, String> env = new HashMap<>();
    String lock = "";

    /**
     * device: "ios6.1.6:n81ap". pkg: a package folder of one's own (rootfs, DeviceTree.bin, overlay-base), or ""
     * for the one the tool built in files/state. own: environment the shared logic has to see (PURPLISH_GL ...).
     * extra: core arguments after the plan's, so they win.
     */
    static BootPlan of(Context c, String device, String pkg, Map<String, String> own, String... extra)
            throws IOException, InterruptedException {
        File files = c.getFilesDir(), out = new File(c.getCacheDir(), "bootplan");
        File log = new File(c.getCacheDir(), "bootplan.log");
        out.delete();
        final long t0 = System.currentTimeMillis();
        String libs = c.getApplicationInfo().nativeLibraryDir;
        List<String> run = new ArrayList<>(List.of(libs + "/libbootplan.so", "plan", libs + "/libpurplish.so",
                "--state", new File(files, "state").getPath(), "--headless",
                // A package that is not there is an error. This keeps `boot` from downloading one instead.
                "--ipsw", "/dev/null/none"));
        File guest = new File(files, "guest");
        if (guest.isDirectory()) run.addAll(List.of("--resources", guest.getPath()));
        if (!pkg.isEmpty()) run.addAll(List.of("--package", pkg));
        run.addAll(List.of("boot", device, "--"));
        run.addAll(List.of(extra));

        ProcessBuilder pb = new ProcessBuilder(run).redirectErrorStream(true).redirectOutput(log);
        Map<String, String> given = new HashMap<>(own);
        given.put("HOME", files.getPath());
        given.put("TMPDIR", c.getCacheDir().getPath());
        given.put("BOOTPLAN_OUT", out.getPath());
        pb.environment().clear();
        pb.environment().putAll(given);
        Process p = pb.start();
        if (!p.waitFor(300, TimeUnit.SECONDS)) {
            p.destroy();
            throw new IOException("purplish boot did not end");
        }
        String said = new String(Files.readAllBytes(log.toPath()), StandardCharsets.UTF_8).trim();
        for (String line : said.split("\n"))
            if (!line.isEmpty()) Log.i(CoreService.TAG, "core: " + line);
        if (p.exitValue() != 0 || !out.isFile())
            throw new IOException("purplish boot " + device + ": " + said.substring(said.lastIndexOf('\n') + 1));

        Log.i(CoreService.TAG, "core: purplish boot " + device + " took " + (System.currentTimeMillis() - t0) + " ms");
        BootPlan plan = new BootPlan();
        boolean whole = false;
        for (String r : new String(Files.readAllBytes(out.toPath()), StandardCharsets.UTF_8).split("\0")) {
            if (r.isEmpty()) continue;
            String v = r.substring(1);
            int eq = v.indexOf('=');
            if (r.charAt(0) == 'A') plan.argv.add(v);
            else if (r.charAt(0) == 'L') plan.lock = v;
            else if (r.charAt(0) == '.') whole = true;
            else if (eq > 0 && !List.of("HOME", "TMPDIR", "BOOTPLAN_OUT").contains(v.substring(0, eq)))
                plan.env.put(v.substring(0, eq), v.substring(eq + 1));
        }
        if (!whole || plan.argv.isEmpty()) throw new IOException("purplish boot " + device + ": no plan");
        // What the shared logic unset: of what it was given, what did not come back.
        String all = "\0" + new String(Files.readAllBytes(out.toPath()), StandardCharsets.UTF_8);
        for (String name : own.keySet())
            if (!all.contains("\0E" + name + "=")) plan.env.put(name, null);
        return plan;
    }

    /** Puts the plan's environment on top of this process's. */
    void apply() throws ErrnoException {
        for (Map.Entry<String, String> e : env.entrySet()) {
            if (e.getValue() == null) Os.unsetenv(e.getKey());
            else Os.setenv(e.getKey(), e.getValue(), true);
        }
    }
}
