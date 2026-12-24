package org.purplish.app;

oneway interface ICoreListener {
    /** ICore.status(), sent when phase, size, lit or wanted changes and at most four times a second. */
    void changed(String status);
}
