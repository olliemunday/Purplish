package org.purplish.app;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * What the shared host logic says to start: `purplish plan`, run in this process. It never builds or downloads
 * (--no-build), and this process keeps the device's lock from before the package is read until it ends.
 */
final class BootPlan {
    final List<String> argv = new ArrayList<>();
    private final Map<String, String> env = new HashMap<>();   // a null value: must not be set

    /**
     * device "": the package says which. pkg "": what the tool built in files/state. extra: core arguments after the
     * plan's, so they win. The app's environment is already this process's.
     */
    static BootPlan of(Context c, String device, String pkg, boolean headless, List<String> extra)
            throws IOException, JSONException {
        File files = c.getFilesDir(), out = new File(c.getCacheDir(), "plan.json");
        out.delete();
        final long t0 = System.currentTimeMillis();
        List<String> run = new ArrayList<>(Arrays.asList("purplish", "--state", new File(files, "state").getPath(),
                "--no-build", "--hold-lock", "--out", out.getPath()));
        if (headless) run.add("--headless");
        File guest = new File(files, "guest");
        if (guest.isDirectory()) run.addAll(Arrays.asList("--resources", guest.getPath()));
        if (!pkg.isEmpty()) run.addAll(Arrays.asList("--package", pkg));
        run.add("plan");
        if (!device.isEmpty()) run.add(device);
        run.add("--");
        run.addAll(extra);

        int rc = CoreService.nativePlan(c.getApplicationInfo().nativeLibraryDir + "/libpurplish.so",
                run.toArray(new String[0]));
        String said;
        try (InputStream in = new FileInputStream(out)) {
            said = new String(Guest.readAll(in), StandardCharsets.UTF_8);
        } catch (IOException e) {
            throw new IOException("purplish plan: exit " + rc + " and no answer (see core.log)", e);
        } finally {
            out.delete();   // it holds the API token
        }
        JSONObject json = new JSONObject(said);
        JSONArray lines = json.getJSONArray("log");
        // To core.log (this process's standard output), not logcat: they name files.
        for (int i = 0; i < lines.length(); i++) CoreService.note(c, "purplish: " + lines.getString(i));
        if (rc != 0 || !json.getBoolean("ok"))
            throw new IOException("purplish plan " + device + ": " + json.getString("error"));

        BootPlan plan = new BootPlan();
        JSONArray argv = json.getJSONArray("argv");
        for (int i = 0; i < argv.length(); i++) plan.argv.add(argv.getString(i));
        // Where there is no DISPLAY variable, as here, the tool adds --headless by itself.
        if (!headless) plan.argv.remove("--headless");
        JSONObject env = json.getJSONObject("env");
        for (Iterator<String> names = env.keys(); names.hasNext(); ) {
            String name = names.next();
            plan.env.put(name, env.isNull(name) ? null : env.getString(name));
        }
        Log.i(CoreService.TAG, "core: purplish plan " + json.getString("device") + " took "
                + (System.currentTimeMillis() - t0) + " ms");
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
