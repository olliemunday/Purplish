package org.purplish.app;

import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.view.Surface;
import org.purplish.app.ICoreListener;

/**
 * The UI's side of the core, which runs in the :core process (CoreService). See native/plat/android/app.h.
 * One process runs one iOS once: a guest restart, a shutdown and a crash all end it, and this binder with it. The UI
 * then binds again and sends listen, setSurface and setActive again. CoreService keeps "exit" in a file, so the next
 * process can still say how the last run ended, and it starts the iOS again by itself after a guest restart.
 * After onServiceDisconnected: unbind first (Android waits up to half an hour before it restarts a service that
 * crashed), and make a new Surface, because the old one still counts as connected to the dead process. One client for
 * the whole UI process: setActive and setSurface do not say who calls.
 */
interface ICore {
    /** Boots an iOS: options as MainActivity's extras (fw or package, gl, ...). Refused while one runs. */
    boolean start(in Bundle options);
    /** One JSON object: app.h's status plus "fw", "exit" (how the last run ended), "log" (the last line)
     *  and "install" (purplish_app_install_status, app names without ".ipa"); also "running", "started", "pid",
     *  "exitAsked" and "restarting": true from a restart asked in iOS until the core of the next boot starts, so
     *  "exit" is only text to show; in a new process it is false while "exit" is still "". "phase" is "ended" when
     *  nothing runs. */
    String status();
    void listen(ICoreListener listener);

    /** null takes it away. The old Surface is no longer drawn into when this returns. */
    void setSurface(in Surface surface);
    /** The changed fingers of one event: xy holds two numbers for each id, in guest pixels. */
    oneway void touches(in long[] ids, in int[] phases, in int[] xy);
    oneway void button(int button, boolean down);
    /** false when the app leaves the front. */
    void setActive(boolean active);

    /** null: queued. Else why not. */
    String installApp(in ParcelFileDescriptor ipa, String name);
    boolean shutDown(boolean force);

    /** Whether iOS may use this device's location: off until a client says so, and nothing asks Android for a
     *  place while it is off. The permission is the client's to ask for. */
    void setLocationAllowed(boolean allowed);

    /** Strings by name, as app.h's purplish_app_set_option has them. They apply at once, and the service keeps them for
     *  the runs it starts by itself (a restart of iOS while the app is closed). */
    void setOptions(in Bundle options);

    /** The files of the iOS that runs here: words as in native/kern/guest_files.h, the answer in a file. */
    void files(in String[] words, String answer);
}
