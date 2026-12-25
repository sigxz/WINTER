#pragma once
// Append-only daily log at <root>\logs\winter-YYYYMMDD.log.
//
// One line per event: timestamp, step name, exit code or note. The file is
// flushed on every write so a crashed run still explains itself.
#include <string>

namespace winter::log {

enum class Level { Info, Step, Warn, Error };

void Init();

// Records a step outcome. `code` is the child process exit code or an HRESULT;
// pass 0 for a step that completed normally.
void Step(const std::wstring& name, int code, const std::wstring& note = L"");
void Info(const std::wstring& message);
void Warn(const std::wstring& message);
void Error(const std::wstring& message);

// Full path of the current day's file, for display in the UI.
const std::wstring& CurrentFile();

}  // namespace winter::log
