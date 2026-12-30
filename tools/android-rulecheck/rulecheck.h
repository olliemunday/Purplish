// Entry points of rulecheck.c, for the command line and the Android app.
#ifndef RULECHECK_H
#define RULECHECK_H

// Runs every check, one "NAME PASS|FAIL|INFO detail" line per call of `out`, then "rulecheck DONE".
// `dir` is a writable directory for the file checks. Returns the number of FAIL lines.
int rulecheck_run(const char *dir, void (*out)(const char *line));

// Number of threads the thread check starts (default 1000). Call before rulecheck_run.
void rulecheck_set_threads(int n);

#endif
