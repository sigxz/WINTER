# WINTER - Windows Downloader and Debloater

New product. Nothing is carried over from any earlier tool except the required behaviour.

- **Binary:** `WINTER.exe`
- **Tagline:** "Download, debloat, deploy Windows."
- **Platform:** Windows 10/11 x64, console UI.
- **Root:** `C:\WINTER`

## 1. Feature parity (must all work)

1. **Download Windows ISO** - resolve builds live from the UUP dump API (`listid.php` → `listlangs.php` → `listeditions.php` → `get.php`), **ignore all updates** (no Cumulative/KB/.NET/Security/Insider entries), download, convert, and land the finished `.iso` only in `<root>\ISO`.
2. **Extract image** - pull one index out of `install.esd`/`install.wim` into `<root>\ISO\sources\install.wim`. Must never mount.
3. **Mount / unmount image** - DISM mount for offline servicing; always cleanly unmounted on exit or failure.
4. **Debloat** - appx removal tiers, packages/capabilities, Windows features, registry and user options.
5. **Build ISO** - repackage the served tree into a bootable ISO.
6. **Write bootable USB** - GPT or MBR, FAT32 (fmifs for >32 GB), correct boot files per style, ESD→WIM conversion when needed, SWM split above 4 GB.
7. **Credits** - every third-party component named, bundled or not.

## 2. Engineering rules

- **Language/build:** C++20, MSVC, `.vcxproj`, x64 Release. Toolchain: `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`.
- **Static CRT** (`/MT`), no third-party runtime, no .NET. Keep the exe small; functionality added as embedded payloads only when unavoidable.
- **One dispatch loop**, no recursive menus.
- **Every destructive action** is gated by a confirmation that names the exact target: disk number/model/size, image path, or folder.
- **Atomic writes:** temp file + rename. Never write directly onto a source image.
- **No silent failures.** Any failed step prints the tool's own error tail and says what state the target is in.
- **Wide APIs** for paths; no fragile `system()` string building when a direct API exists. `system()` allowed only for interactive third-party tools that need a console.
- **Resume-safe downloads:** `get.php` URLs expire, so refresh them rather than trusting a stale URL.
- **Logging:** `<root>\logs\winter-YYYYMMDD.log`, appended, with the step name and exit code.

## 3. Layout

```
C:\WINTER\
  ISO\            final ISOs and the extracted media tree
  output\         staging (never the destination)
  bin\            unpacked tools (wimlib, 7zr, aria2c)
  mount\          offline image mount point
  logs\
```

Open decision: root folder `C:\WINTER`, since this is a separate product.

## 4. Source layout

```
src\main.cpp
src\core\    paths, log, fs, proc, sha, http, bits
src\iso\     uup_catalog, uup_download, uup_convert, iso_build
src\image\   wim, mount, appx, packages, features, registry
src\usb\     enum, partition, format, copy, boot
src\ui\      menu, prompts, credits
```

## 5. Download engine

Failover per file, not per run: **WinHTTP** (baseline, proven) → **BITS** (reboot-safe) → **aria2c** (embedded, multi-connection). A file that fails on one tier is demoted for that file only.

## 6. Credits (must appear in-app)

UUP dump, aria2, wimlib, 7-Zip, cdimage, Microsoft DISM, xorriso, bootmgr/bootsect, Cygwin (if used).

## 7. Build

```
msbuild WINTER.vcxproj /p:Configuration=Release /p:Platform=x64
```

## 8. Known traps to avoid (learned the hard way)

- `diskpart` `select partition`/`assign` in the same script as `clean` fails with "no volume specified". Use `New-Partition -AssignDriveLetter`.
- DISM `/Export-Image` on a stale destination **appends**; always delete first.
- `Split-Image` cannot split an LZMS `.esd` - convert to WIM first.
- `wimlib-imagex.exe` needs `libwim-15.dll` beside it or it fails with `0xC0000135`.
- Never overwrite the running exe (LNK1104).
