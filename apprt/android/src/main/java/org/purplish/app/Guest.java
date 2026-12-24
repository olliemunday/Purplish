package org.purplish.app;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/** What the APK and the system bring for the core and the tool. */
final class Guest {
    /**
     * The guest helpers and graphics capability files of the APK (assets/guest) as files, unpacked again only when
     * the APK brought other ones. Null when this APK has none. The core and the tool may ask at the same time: each
     * file is replaced whole.
     */
    static File unpack(Context c) throws IOException {
        String stamp;
        try (InputStream in = c.getAssets().open("guest.stamp")) {
            stamp = new String(readAll(in), StandardCharsets.UTF_8);
        } catch (FileNotFoundException e) {
            return null;
        }
        File dir = new File(c.getFilesDir(), "guest"), mark = new File(dir, ".stamp");
        if (mark.isFile() && stamp.equals(new String(Files.readAllBytes(mark.toPath()), StandardCharsets.UTF_8)))
            return dir;
        dir.mkdirs();
        mark.delete();
        for (String name : c.getAssets().list("guest")) {
            File tmp = new File(dir, name + "." + android.os.Process.myPid()), out = new File(dir, name);
            try (InputStream in = c.getAssets().open("guest/" + name); OutputStream o = new FileOutputStream(tmp)) {
                copy(in, o);
            }
            if (!tmp.renameTo(out)) throw new IOException("cannot write " + out);
        }
        Files.write(mark.toPath(), stamp.getBytes(StandardCharsets.UTF_8));
        Log.i(CoreService.TAG, "guest files unpacked to " + dir);
        return dir;
    }

    // InputStream.readAllBytes() and transferTo() are only in Android 13 and later.
    static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        copy(in, out);
        return out.toByteArray();
    }

    private static void copy(InputStream in, OutputStream out) throws IOException {
        byte[] b = new byte[65536];
        for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
    }

    /**
     * The folder of the system's root certificates, for the core's own HTTPS requests (curl there has none
     * built in): the Conscrypt module's (API 34 and later), else the system partition's. Null when neither is
     * there. Certificates the user installed are not included.
     */
    static String rootCertificates() {
        for (String dir : new String[] {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
            String[] all = new File(dir).list();
            if (all == null || all.length == 0) continue;
            Log.i(CoreService.TAG, all.length + " root certificates in " + dir);
            return dir;
        }
        Log.w(CoreService.TAG, "no folder of root certificates can be read");
        return null;
    }
}
