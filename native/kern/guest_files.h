// The file manager's calls (kern/guestfs.h) for a UI in another process: words in, JSON in a file out.
//
//   list <dir> | mkdir <path> | remove <path> | move <from> <to> | import <host path> <to> | export <from> <host path>
//
// Words are percent-encoded, so that any file name gets through whole; so are the names in the answer:
//   {"error":"<code>","detail":"<strerror>"[,"entries":[["<kind>",<size>,<mtime>,"<flags>","<name>","<app>"],...]]}
// error: "" when done, else one of not-started, exists, missing, not-folder, into-itself, refused, no-space, starting,
// failed. kind and flags as in guestfs.h. app: the app's name when the entry is an app's container (which iOS names by
// UUID), else "".
#pragma once

extern "C" {
// Writes the answer to `out`. 0, or an errno value when it could not be written. live_only: this process runs the iOS of
// root and overlay, so nothing is done before its kernel has them ("starting").
__attribute__((visibility("default")))   // the app looks it up in libpurplish.so
int purplish_files(const char* root, const char* overlay, int argc, const char* const* argv, const char* out,
                   bool live_only);
}
