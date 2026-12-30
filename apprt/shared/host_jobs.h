// An app's side of getting an iOS: what a picked file is, one job (from a file or a download, to a built package)
// with its state written where another process can read it, the list of what is there, and erase and delete.
// host_install does the building and downloading. The Android app reaches this through `purplish` (ToolService).
// Results and states are JSON texts, as ITool.aidl describes them.
#pragma once
#include <cstdint>
#include <string>

#include "host_install.h"

namespace purplish {

// code "" is success. message is a sentence for the person; detail is for the log.
struct Failure {
    std::string code, message, detail;
    bool ok() const { return code.empty(); }
};
std::string failure_json(const Failure& f);   // {"code":..,"message":..,"detail":..}

// The device of the firmware table that the IPSW at path ("fd://N" for an open descriptor) is for, by its own
// Restore.plist. want: the id it has to be, or "". A descriptor that cannot be read at any position is not read at
// all: code "cannot-tell".
Failure identify_ipsw(const std::string& path, const std::string& want, Device* out);
std::string identify_json(const Host& h, const std::string& path);

struct JobRequest {
    bool download = false;     // else from the picked file
    std::string device;        // download: needed; file: "" for whatever it is
    std::string file;          // the picked file: a path or fd://N
    int64_t file_size = -1;    // what the picker says, for the space check of a file that has to be copied
    std::string url;           // download: "" for the device's own
    bool keep = false;         // keep the downloaded IPSW after the build
    bool wifi_only = true;     // download only while the network is not metered
    // Where the state goes (replaced whole each time).
    std::string status_file;
    // What the owner of the job says while it runs, one per line: "stop cancel" or "stop pause"; "net ok", "net
    // metered" or "net none"; "gen N", a new N after the network changed (the connection is made again at once).
    std::string control_file;
    BuildFn build = {};        // tests: instead of ipsw::build_package
};
// Runs one job to its end: "done", "failed", "cancelled" or "paused" (stop pause). While the network is not there or
// not allowed it waits. Returns the final state; *why is set for "failed".
std::string run_job(const Host& h, const JobRequest& r, Failure* why);

// Every device of the table with what is here of it. job_status_file: the running job's, or "" when none runs.
std::string catalog_json(const Host& h, const std::string& job_status_file);

Failure erase_data(const Host& h, const Device& d);    // the user's data; refused while the iOS is in use
Failure delete_ios(const Host& h, const Device& d);    // package, user data, unfinished download
Failure delete_ipsw(const Host& h, const Device& d);   // the kept or partial IPSW
// Cydia (iPhone OS 1.x: Installer) is downloaded and put in at the next start; how far it is (0 to 1) goes into
// progress_file, if one is given.
Failure jailbreak_device(const Host& h, const Device& d, const std::string& progress_file);
Failure safe_mode_next(const Host& h, const Device& d);
Failure delete_precompiled(const Host& h, const Device& d);
// After a process that ran a job was killed: a half built package and a half copied file go. No job may be running.
void tidy(const Host& h);

}  // namespace purplish
