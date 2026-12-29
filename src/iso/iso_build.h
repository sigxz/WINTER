#pragma once
// Rebuilds a bootable ISO from a serviced image.
//
// The edited installation tree only exists inside the mount folder until an
// unmount commits it, so this captures the live mount into a fresh install.wim
// instead of exporting from the source image. That keeps a build honest: the
// ISO always holds exactly what was serviced, never the pre-edit image.
//
// Boot files cannot be invented, so the build starts from a real ISO's media
// tree: that ISO is unpacked, its install image replaced, and the result is
// imaged with the same boot sectors the original used.
#include <string>
#include <vector>

namespace winter::isobuild {

// How the installation image is stored inside the finished media.
enum class ImageMode {
    // Plain LZX install.wim. Fastest, still mountable and editable.
    Keep,
    // Solid install.esd, matching retail media. Smallest, mount-read only.
    Esd,
    // install.swm parts under 4 GB, which is what FAT32 USB writing needs.
    Split,
};

struct Options {
    ImageMode mode = ImageMode::Keep;
    long long partMb = 3800;          // swm part size
    std::wstring label;               // ISO volume label

    // Metadata carried onto the captured image. The build keeps the identity of
    // the image it was mounted from, so the result is recognisable instead of a
    // nameless "Windows" every time. Empty falls back to that default.
    std::wstring imageName;
    std::wstring imageDesc;
};

struct Result {
    bool ok = false;
    std::wstring isoPath;
    std::string tail;                 // converter/tool output tail on failure
    long long bytes = 0;
};

// What a source ISO carries as its installation image. It decides the build
// mode: media that already ships a solid .esd cannot be re-compressed into a
// plain .wim without expanding it first, so the mode is not a free choice there.
enum class SourceImage {
    Unknown,
    Wim,   // sources\install.wim, editable LZX image
    Esd,   // sources\install.esd, solid LZMS image
    Swm,   // sources\install.swm, pre-split image
};

// What a build would get from a source ISO. Read before anything is unpacked,
// so an ISO that cannot boot is rejected in seconds instead of after a full
// copy of the media tree.
struct Preflight {
    bool ok = false;
    std::string error;                // why the ISO cannot be used, when !ok
    std::wstring label;               // suggested volume label
    long long bytes = 0;              // size of the source ISO
    bool hasBios = false;             // boot\etfsboot.com
    bool hasEfi = false;              // efi\microsoft\boot\efisys.bin
    bool hasSetup = false;            // bootmgr and sources\boot.wim
    SourceImage image = SourceImage::Unknown;
};

// Inspects an ISO without extracting it.
Preflight Inspect(const std::wstring& mediaIso);

// Free bytes a build of this source needs on the staging volume: the unpacked
// tree, the captured image, and the finished ISO never coexist for less.
long long RequiredSpace(long long mediaBytes);

// Reports progress between long steps. `stage` is a short lowercase phrase.
using Notify = void (*)(const wchar_t* stage, void* ctx);

// `mediaIso` supplies the boot files and the rest of the media tree.
// `mountDir` is the live mount holding the serviced Windows tree; the captured
// image is named from `options`. The staging tree lives beside the finished ISO.
Result Build(const std::wstring& mediaIso, const std::wstring& mountDir,
             const Options& options, Notify notify, void* ctx);

// Staging folder used by Build, so session cleanup can remove it.
std::wstring StagingDir();

// The same media primitives a build uses, shared with the USB writer so both
// paths unpack and capture through one proven implementation.

// Unpacks a source ISO into `outDir` (created if missing).
bool UnpackMedia(const std::wstring& mediaIso, const std::wstring& outDir, std::string& error);

// Captures the live mount into a fresh image at `target`, named from `options`.
bool CaptureMedia(const std::wstring& mountDir, const std::wstring& target,
                  const Options& options, std::string& error);

// Exports the serviced image from the file it was mounted from. Preferred over
// CaptureMedia for media meant to be written to a stick: a mount folder holds
// sparse files whose holes capture as nothing, while the backing image holds
// the real data.
bool ExportMedia(const std::wstring& imageFile, int index, const std::wstring& target,
                 std::string& error);

// Deletes whole paths from an image file, for the leftovers a package removal
// leaves behind. The image file is the only safe place for this: DISM holds
// every file in a live mount open, so the same delete fails there with access
// denied. Paths are image-relative with backslashes, as in
// Windows\PolicyDefinitions\WindowsStore.admx. Paths that are not in the image
// are skipped, never reported as failures, and the result is read back so a
// path that survived is named instead of assumed gone.
bool StripImagePaths(const std::wstring& imageFile, const std::vector<std::wstring>& imagePaths,
                     std::vector<std::wstring>& removed, std::vector<std::wstring>& failed,
                     std::string& error);

}  // namespace winter::isobuild
