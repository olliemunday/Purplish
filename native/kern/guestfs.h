// The host app's file manager for a guest's filesystem (Settings > Storage > an iOS version > Files): list, new
// folder, delete, move, copy in from the host and out to it, with the guest kernel's overlay rules (kern/vfs.h):
// a deleted rootfs path gets a whiteout, a moved rootfs file is copied up first, and so on, so what the host does
// looks to the guest just as if a guest process had done it.
//
// root / overlay name an iOS's rootfs dir and its writable overlay dir. When that iOS is running, its kernel's own
// Vfs does the work (the whiteout index it holds in memory stays in step); else a Vfs made for the call. Paths are
// guest paths ("/var/mobile/Media"). Every call returns 0 or an errno. Calls are serialised.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
namespace kern { class Vfs; }
// The running kernel's Vfs (native/main.cpp), nullptr when it stops; waits for a file manager call in progress.
void guestfs_set_live(const kern::Vfs* v);
// Whether the running kernel is that of this iOS and has its Vfs already.
bool guestfs_is_live(const char* root, const char* overlay);
extern "C" {
#endif

// Entries of a directory, malloc'd into *out (free with purplish_fs_free), *len bytes: one record per entry,
// "<kind>\t<size>\t<mtime>\t<flags>\t<name>\0". kind: d dir, f file, L symlink to a dir, l other symlink, o other.
// flags: "s" when the entry comes from the rootfs (iOS itself), else "-". Sorted by name, case-insensitively.
int purplish_fs_list(const char* root, const char* overlay, const char* dir, char** out, size_t* len);
void purplish_fs_free(char* p);
int purplish_fs_mkdir(const char* root, const char* overlay, const char* path);
// Deletes a file, symlink or whole folder.
int purplish_fs_remove(const char* root, const char* overlay, const char* path);
// Moves or renames `from` to `to` (the new full path, which must not exist).
int purplish_fs_move(const char* root, const char* overlay, const char* from, const char* to);
// Copies a host file or folder (tree) to the guest path `to` (must not exist). New items get the guest owner of the
// folder they land in (mobile under /var/mobile when it has none recorded).
int purplish_fs_import(const char* root, const char* overlay, const char* host_from, const char* to);
// A guest file's contents (symlinks followed), up to `max` bytes, malloc'd into *out (free with purplish_fs_free).
// EFBIG when it is bigger. For small files the browser looks inside, e.g. an app's Info.plist for its name.
int purplish_fs_read(const char* root, const char* overlay, const char* path, size_t max, char** out, size_t* len);
// Copies a guest file or folder (tree) out to the host path `host_to` (must not exist).
int purplish_fs_export(const char* root, const char* overlay, const char* from, const char* host_to);

#ifdef __cplusplus
}
#endif
