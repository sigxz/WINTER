#pragma once
// Offline servicing mount.
//
// DISM keeps its own global table of mounted images: a folder that still holds
// one is registered under %WINDIR%\... and DISM refuses to mount that image
// again until the entry is unmounted. Nothing here may leave such an entry
// behind, so every mount is recorded in the log before DISM is called and every
// unmount is retried, and startup inspects the table before the user can mount
// anything new.
//
// Unmount is deliberately two-valued: committing writes the edited image back,
// discarding throws the edits away. Neither is ever chosen on the user's
// behalf — a crash recovery screen always asks.
#include <string>
#include <vector>

namespace winter::mount {

// One entry of DISM's mount table.
struct Entry {
    std::wstring mountDir;
    std::wstring imageFile;
    int index = 0;
    bool readWrite = false;
    bool ok = false;          // "Status : Ok"; a dirty entry reports otherwise
};

// What startup found, and what should be offered to the user.
struct Recovery {
    std::vector<Entry> entries;   // registered in DISM's table
    std::vector<std::wstring> orphans;   // folders under mount\ that are litter
    bool clean = true;            // nothing to do at all
};

// Where every mount lands: <workspace>\mount\<index>-<image stem>.
std::wstring MountPointFor(const std::wstring& imageFile, int index);

// Reads DISM's table. Returns false only when DISM itself could not be run;
// an empty table is a success with `out` empty.
bool List(std::vector<Entry>& out, std::string& error);

// Compares the table against the mount folder. `orphans` holds folders left
// under <workspace>\mount that no table entry claims.
Recovery Inspect();

// Mounts `index` of `imageFile` to `mountPoint`, creating the folder.
// `readWrite` false mounts read-only, which is the safe way to inspect an image.
bool Mount(const std::wstring& imageFile, int index, const std::wstring& mountPoint,
           bool readWrite, std::string& error);

// Removes one entry. `commit` false discards the edits.
bool Unmount(const std::wstring& mountPoint, bool commit, std::string& error);

// Deletes a leftover mount folder that DISM no longer knows about.
bool ClearOrphan(const std::wstring& mountPoint, std::string& error);

}  // namespace winter::mount
