package org.purplish.app;

import android.os.ParcelFileDescriptor;
import org.purplish.app.IToolListener;

/**
 * How the UI gets an iOS onto the phone, erases it and deletes it. The other end is ToolService, in the :tool process:
 *
 *     bindService(new Intent(context, ToolService.class), connection, Context.BIND_AUTO_CREATE)
 *
 * The service keeps itself alive while a job runs, whether the UI is there or not: after a new bind, job() says where
 * it is. There is one job at a time; it stays readable when it has ended, until dismiss() or the next start.
 * Calls read the disk: not on the main thread.
 *
 * Texts are JSON. An error is {"code", "message", "detail"}: message is a sentence for the person, detail is for the
 * log. Codes: "busy" (a job runs already), "running" (that iOS runs or is being used), "no-space", "not-ipsw",
 * "damaged", "unsupported", "network", "server", "cancelled", "interrupted", "failed". Methods that return an error
 * return null when they did what was asked.
 */
interface ITool {
    /**
     * {"freeBytes": n, "wifiOnly": bool, "devices": [device...]}, one device for every iOS the app knows:
     * {"id": "ios6.1.6:n81ap", "os": "ios6.1.6", "board": "n81ap", "product": "iPod4,1", "version": "6.1.6",
     *  "build": "10B500", "file": Apple's name of the IPSW, "url": where it is downloaded from, "ipswBytes": n,
     *  "needBytes": free space a download and build need now,
     *  "state": "none" (not there) | "downloading" | "partial" (part downloaded) | "downloaded" (the IPSW is here,
     *           the iOS is not built) | "building" | "ready" | "running" (in use) | "broken" (delete it),
     *  "buildable": bool, "why": if not, the sentence,
     *  "packageBytes": n, "userBytes": n (of packageBytes, the user's own data), "userData": bool,
     *  "partialBytes": n, "savedIpswBytes": n (a whole IPSW that is kept)}
     */
    String list();

    /**
     * {"state": "none"}, or
     * {"state": "running" | "waiting-network" | "waiting-wifi" | "paused" | "done" | "failed" | "cancelled",
     *  "kind": "file" | "download", "device": id ("" until a picked file is recognised), "version": "6.1.6",
     *  "stage": "copy" | "download" | "verify" | "unzip" | "decrypt+extract" | "devicetree" | "overlay" | "finish",
     *  "done": n, "total": n (of this stage; bytes, except for "overlay"), "fraction": 0..1 (of the whole job),
     *  "speed": bytes per second, 0 when unknown,
     *  "code": "", "message": "", "detail": ""  (set when failed, paused or waiting)}
     * "paused" goes on by itself or with resume().
     */
    String job();

    /**
     * What a picked file is, without copying it: {"ok": true, "device": id, "version", "build", "product",
     * "needBytes", "freeBytes", "ready": already built} or an error. A file that cannot be read at any position
     * (some cloud providers) answers {"ok": false, "code": "cannot-tell", ...}: startFile() still takes it.
     */
    String identify(in ParcelFileDescriptor ipsw);

    /**
     * Builds from the picked file. The descriptor is read where it is; it is copied to the app first only if it
     * cannot be read at any position. uri is the document's content:// address or null: with it, and after
     * takePersistableUriPermission, the job can go on after the service was killed. size is OpenableColumns.SIZE,
     * or -1.
     */
    String startFile(in ParcelFileDescriptor ipsw, String uri, long size);

    /**
     * Downloads the IPSW of device and builds it. url null: the device's own. keepIpsw: the IPSW stays after the
     * build. A part that was downloaded before is carried on.
     */
    String startDownload(String device, String url, boolean keepIpsw);

    /** Downloads wait while the network is metered (mobile data). Remembered; true to begin with. */
    void setWifiOnly(boolean wifiOnly);

    /** Stops the job. A part that was downloaded stays (deleteIpsw removes it); a half built iOS does not. */
    void cancel();
    /** Tries a paused, failed, cancelled or interrupted job again. */
    String resume();
    /** Forgets a job that has ended. */
    void dismiss();

    /** The user's data of one iOS goes: its next start is a fresh one. */
    String eraseUserData(String device);
    /** The iOS goes: package, user data, unfinished download. A kept IPSW and the settings stay. */
    String deleteIos(String device);
    /** The kept or partial IPSW of one device goes. */
    String deleteIpsw(String device);
    /** The kept translated system code. */
    String deletePrecompiled(String device);

    /** Downloads Cydia (iPhone OS 1.x: Installer), which takes a while; it goes in at the next start of that iOS. The
     *  answer as from the others. progress: 0 to 1, of the one under way. */
    String jailbreak(String device);
    float jailbreakProgress();
    /** Without Substrate's tweaks at the next start. */
    String safeMode(String device);

    /** The files of an iOS that does not run: words as in native/kern/guest_files.h, the answer in a file. */
    void files(String device, in String[] words, String answer);

    /** null listener: nobody is told any more. One listener. */
    void listen(IToolListener listener);
}
