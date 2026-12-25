#pragma once
// Filesystem primitives. Every write that produces a deliverable goes through
// WriteAtomic so a killed run never leaves a half file behind.
#include <string>
#include <vector>

namespace winter::fs {

bool FileExists(const std::wstring& path);
bool DirExists(const std::wstring& path);

// True for junctions and symlinks. Used to tell a link this program created
// from a real folder shipped inside a tool archive, which must never be
// deleted just because it sits where a link is about to go.
bool IsReparsePoint(const std::wstring& path);

// -1 when the file is missing.
long long Size(const std::wstring& path);

bool ReadAll(const std::wstring& path, std::string& out);
bool ReadAll(const std::wstring& path, std::wstring& out);

// temp file in the same folder, then rename over the target.
bool WriteAtomic(const std::wstring& path, const std::string& data);
bool WriteAtomic(const std::wstring& path, const std::wstring& data);

bool RemoveFile(const std::wstring& path);
bool RemoveTree(const std::wstring& path);

// Move with overwrite. Returns false and reports the reason via GetLastError
// semantics when the target is locked.
bool MoveOverwrite(const std::wstring& from, const std::wstring& to);

// Renames within the same volume; removes any existing target first.
bool Rename(const std::wstring& from, const std::wstring& to);

// Recursive copy of a directory tree. Links inside the source are skipped
// instead of being followed, so a junction can never pull in another volume.
bool CopyTree(const std::wstring& from, const std::wstring& to);

// Copies with a progress callback receiving bytes done and total.
bool CopyFileWithProgress(const std::wstring& from, const std::wstring& to,
                          void (*progress)(long long done, long long total, void* ctx), void* ctx);

// Non-recursive listing; entries are file names only.
std::vector<std::wstring> ListFiles(const std::wstring& dir);
std::vector<std::wstring> ListDirs(const std::wstring& dir);

// Collects files matching `pattern` (e.g. L"*.iso") recursively.
std::vector<std::wstring> FindRecursive(const std::wstring& dir, const std::wstring& pattern);

// Free bytes on the volume holding `path`.
long long FreeSpace(const std::wstring& path);

// Last Win32 error rendered as "0x%08X: message".
std::wstring LastErrorText(unsigned long code);

}  // namespace winter::fs
