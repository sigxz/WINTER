#pragma once
// Resolves an image the mount flow can hand to DISM, and finds candidates.
//
// wimlib reads LZMS-compressed .esd files that DISM would otherwise need to
// expand first. An .iso cannot be read by wimlib at all, so its
// sources\install.esd is unpacked once with 7-Zip into
// <workspace>\output\fromiso and the mount works from that copy. Nothing here
// ever mounts or exports: DISM services the image, this only makes it readable.
#include <string>
#include <vector>

namespace winter::image {

// One entry of an image's index table, as wimlib reports it.
struct Index {
    int number = 0;
    std::string name;
    std::string description;
    long long size = 0;
};

// True when `path` names something this module can open (.wim, .esd, .swm, .iso).
bool IsImageFile(const std::wstring& path);

// Install images found directly under a folder: images in its sources\, and any
// image or .iso at its root.
std::vector<std::wstring> FindImages(const std::wstring& folder);

// Turns a picked path into a file DISM can mount. A plain .wim, .esd or .swm is
// returned unchanged; an .iso has its install image unpacked to
// <workspace>\output\fromiso first. Empty on failure, with `error` filled.
std::wstring ResolveForMount(const std::wstring& picked, std::string& error);

// Reads the index table without touching the image.
bool ListIndexes(const std::wstring& image, std::vector<Index>& out, std::string& error);

}  // namespace winter::image
