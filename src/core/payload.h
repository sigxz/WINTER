#pragma once
// Extracts the third-party tools embedded in WINTER.exe into <root>\tools.
//
// Embedding keeps the app a single file with no loose side-data to lose, while
// <root>\tools keeps extraction to a one-time cost. A file is rewritten only
// when its size on disk disagrees with the payload — a truncated copy from a
// quarantine tool is the usual cause.
#include <string>

namespace winter::payload {

enum class Id {
    Aria2c = 1,
    SevenZipr = 2,
    Converter7z = 3,
};

// Writes the payload to `dest` if missing or the wrong size.
bool Materialise(Id id, const std::wstring& dest);

// Convenience: materialise into <root>\tools\<name> and return the path, or
// empty on failure.
std::wstring Tool(Id id);

// Known file names inside <root>\tools.
std::wstring Aria2cPath();
std::wstring SevenZipPath();
std::wstring ConverterArchivePath();

}  // namespace winter::payload
