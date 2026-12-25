#pragma once
// Writes a bootable Windows USB stick from a media tree.
//
// Three rules shape this module, because the cost of being wrong is a wiped
// disk rather than a bad file:
//
//   1. The target is identified by disk number, model and size, and the user
//      confirms that exact sentence before anything is erased.
//   2. USB only: a fixed internal disk is refused outright, so a mis-numbered
//      drive can never be chosen by accident.
//   3. Every step is separate and reports its own tool output, so a failure
//      names the stage that broke instead of leaving a half-written stick.
//
// The boot layout follows the media, not a prompt: FAT32 with an MBR when the
// install image fits the FAT32 file limit, NTFS with GPT when it does not.
#include <string>
#include <vector>

namespace winter::usb {

// A physical disk as the enumeration step sees it.
struct Disk {
    int number = -1;
    std::wstring model;
    long long bytes = 0;
    std::wstring bus;           // "USB", "SATA", ...
    bool removable = false;
    bool system = false;        // holds the running OS
    std::wstring problem;       // why it cannot be used, when not empty
};

const long long kMinStick = 8LL * 1024 * 1024 * 1024;

// Every physical disk, with `problem` filled for anything unusable.
bool ListDisks(std::vector<Disk>& out, std::string& error);

// How the stick will be laid out. Chosen from the media, never asked.
enum class Layout {
    Fat32Mbr,   // default: boots BIOS and UEFI, 4 GiB per file
    NtfsGpt,    // install image above the FAT32 limit
};

// What a media tree implies, decided before any disk is touched.
struct Plan {
    bool ok = false;
    std::string error;
    Layout layout = Layout::Fat32Mbr;
    long long need = 0;          // bytes the tree occupies, plus overhead
    std::wstring media;          // the tree being written
    std::wstring label;          // volume label
    long long installBytes = 0;  // install image size, for the layout choice
    bool needsSplit = false;     // an install image still has to be split

    // Set when the user has already approved this layout on the plan screen.
    // It then survives Prepare untouched: a staged image that would imply a
    // different filesystem is split for FAT32 or kept whole for NTFS, never
    // the other way round.
    bool layoutPinned = false;
};

// Reads a media tree and decides layout, label and space requirement.
Plan Inspect(const std::wstring& mediaRoot, const std::wstring& label);

// The same decision for a media ISO, read from its file table before anything
// is unpacked, so the plan screen can name the layout and the space it needs
// while the stick is still untouched.
Plan InspectIso(const std::wstring& mediaIso, const std::wstring& label);

// Prepares the tree in place for the chosen layout: a solid .esd is expanded,
// and an install.wim above the FAT32 limit is split into .swm parts. Safe to
// call on a staging tree only; it never touches a source image.
bool Prepare(Plan& plan, std::string& error);

struct Progress {
    void (*step)(const wchar_t* stage, void* ctx) = nullptr;
    void (*bytes)(long long done, long long total, void* ctx) = nullptr;
    void* ctx = nullptr;
};

// Erases `disk` and writes the prepared tree. The only function here that
// destroys data; called only after the caller confirmed the exact disk.
//
// The disk is re-checked here (still USB, still not the system disk, same model
// and size as when the user confirmed it) so a stick unplugged and swapped for
// another one cannot be erased in its place.
bool Write(const Disk& disk, const Plan& plan, const Progress& progress, std::string& error);

// Staging tree the screens build before writing, so cleanup can remove it.
std::wstring StagingDir();

}  // namespace winter::usb
