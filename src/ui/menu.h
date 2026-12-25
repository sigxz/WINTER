#pragma once
// The single dispatch loop. Menus never recurse: every screen returns to the
// loop and the loop decides what to draw next.
namespace winter::ui {

// The download chooser is a cascade, not one flat list: version → release →
// architecture → build. Each step narrows the catalogue, and Back walks one
// step up the same chain.
enum class Screen {
    Main,
    DownloadProduct,
    DownloadRelease,
    DownloadArch,
    DownloadBuild,
    DownloadLanguage,
    DownloadEdition,
    DownloadUpdate,
    MountRecovery,
    MountImage,
    MountIndex,
    MountActive,
    DebloatCategory,
    DebloatTier,
    DebloatList,
    DebloatPlan,
    DebloatRun,
    IsoSource,
    IsoPlan,
    UsbDisk,
    UsbSource,
    UsbLayout,
    UsbPlan,
    Credits,
    Cleanup,
    Exit,
};

// Runs until the user quits. Returns the process exit code.
int Run();

}  // namespace winter::ui
