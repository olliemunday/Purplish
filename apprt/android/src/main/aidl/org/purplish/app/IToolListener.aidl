package org.purplish.app;

/** Told by ToolService; see ITool. */
oneway interface IToolListener {
    /** The job changed (at most about twice a second while one runs): the same JSON as ITool.job(). */
    void job(String job);
}
