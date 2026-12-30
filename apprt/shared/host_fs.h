// File work for the shared host logic (host_*.h): trees the guest wrote, settings files, free space.
// Nothing here follows a symlink out of the folder it was given, runs another program or reads HOME.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace purplish::fsutil {

bool exists(const std::string& path);      // anything, a dangling symlink included
bool is_dir(const std::string& path);      // a real folder, not a link to one
bool is_file(const std::string& path);     // a real regular file
// No folder on the way to root/rel is a link or a file (parts that are not there yet are fine; the last part is not
// looked at). Check it before writing into a tree the guest wrote: a link there may lead anywhere.
bool no_links_below(const std::string& root, const std::string& rel);

bool make_dirs(const std::string& path, std::string* err);
bool read_file(const std::string& path, std::string* out, size_t max = 1 << 20);
bool write_file(const std::string& path, const std::string& data, std::string* err);   // temp file, fsync, rename
bool rename_path(const std::string& from, const std::string& to, std::string* err);

// Deletes a file or a tree: read-only folders (and, on Apple, uchg flags) are opened up first; symlinks are removed,
// never followed. True when nothing is left.
bool remove_tree(const std::string& path, std::string* err);
// Copies a folder to dst, which must not exist: files, folders, symlinks and FIFOs with their modes, times and
// extended attributes (plat/xattr.h, where the guest's owners and modes live). Sockets are left out.
bool copy_tree(const std::string& src, const std::string& dst, std::string* err);
bool copy_file(const std::string& src, const std::string& dst, std::string* err);   // replaces dst, mode of src
bool same_bytes(const std::string& a, const std::string& b);
uint64_t file_size(const std::string& path);   // 0 when missing

// Free bytes for this user on the file system holding path (or its nearest existing parent); UINT64_MAX when unknown.
uint64_t free_bytes(const std::string& path);

// KEY=VALUE lines, '#' comments: the format of the apps' purplish.env.
using KeyValues = std::vector<std::pair<std::string, std::string>>;
KeyValues read_env_file(const std::string& path);
// Sets key in the file (an empty value removes it), keeping the other lines.
bool set_env_value(const std::string& path, const std::string& key, const std::string& value, std::string* err);
const std::string* find_value(const KeyValues& kv, const std::string& key);
void put_value(KeyValues& kv, const std::string& key, const std::string& value);

// s as a JSON string, quotes and all, at the end of out.
void json_string(std::string& out, const std::string& s);

}  // namespace purplish::fsutil
