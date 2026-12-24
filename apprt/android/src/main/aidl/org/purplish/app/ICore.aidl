package org.purplish.app;

import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.view.Surface;
import org.purplish.app.ICoreListener;

/** The UI's side of the core, which runs in the :core process (CoreService). See native/plat/android/app.h. */
interface ICore {
    /** Boots an iOS: options as MainActivity's extras (fw or package, gl, ...). Refused while one runs. */
    boolean start(in Bundle options);
    /** One JSON object: app.h's status plus "fw", "exit" (how the last run ended) and "log" (the last line). */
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
}
