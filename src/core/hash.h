#pragma once
// Hashing for package verification. UUP publishes SHA-1 and SHA-256 per file;
// the recorded value decides completeness, never the file size alone.
#include <string>

namespace winter::hash {

// Lowercase hex, empty string on failure.
std::string Sha1File(const std::wstring& path);
std::string Sha256File(const std::wstring& path);

bool Sha1Matches(const std::wstring& path, const std::string& expectedHex);
bool Sha256Matches(const std::wstring& path, const std::string& expectedHex);

}  // namespace winter::hash
