#pragma once
// Locates the private workspace and the folder tree under it.
//
// Two locations matter:
//   * the folder holding WINTER.exe receives finished images only, so the user
//     sees their result and nothing else;
//   * the workspace (%LOCALAPPDATA%\WINTER) holds packages, tools, scratch
//     space and logs — gigabytes of machinery the user never needs to touch.
#include <string>

namespace winter::paths {

// Resolves both locations and creates the standard tree. Called once.
void Init();

const std::wstring& ExePath();     // full path of WINTER.exe
const std::wstring& ExeDir();      // folder holding it, also where images go
const std::wstring& Root();        // private workspace root

// Absolute path for a workspace-relative fragment, e.g. Rel(L"logs").
std::wstring Rel(const std::wstring& relative);

// Named roots, created on first use.
const std::wstring& Iso();         // finished images: the exe's own folder
const std::wstring& Uup();         // UUP package sets, one folder per build
const std::wstring& Output();      // staging: conversion workspace, scratch
const std::wstring& Tools();       // unpacked third-party tools
const std::wstring& Logs();
const std::wstring& Mount();       // offline image mount point

// Creates the folder if missing; returns its absolute path.
std::wstring Ensure(const std::wstring& absolute);
std::wstring EnsureRel(const std::wstring& relative);

// Joins without duplicating separators.
std::wstring Join(const std::wstring& a, const std::wstring& b);

}  // namespace winter::paths
