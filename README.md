# WINTER

**Windows Image Debloater - Download, Debloat, Deploy.** v1.0

A single self-contained ~9 MB Windows executable. No installer, no .NET, no
runtime to download. Drop it anywhere and run it; everything it caches lives in
`%LOCALAPPDATA%\WINTER`, and the only things it hands back are the images you
asked for.

---

## What works in 1.0

| # | Feature | State |
|---|---------|-------|
| 1 | Download a Windows ISO | Works |
| 2 | Mount / unmount an image for servicing | Works |
| 3 | Debloat - Apps, Packages, Features | Works |
| 4 | Write a bootable USB | Works |
| 5 | Build a bootable ISO | Works |
| 6 | Credits | Works |
| 7 | Clear workspace | Works |

All seven entries are live. Nothing in the menu is a placeholder.

The order is deliberate: writing a stick does not need an ISO. An ISO is only a
container around a folder, and what makes a stick boot is the setup media tree
(`bootmgr`, `boot\`, `efi\`, `sources\boot.wim`, `sources\install.wim`), not the
installed `Windows\` tree that lives inside a mount. Menu 4 therefore reads the
boot tree from a setup ISO and the image from the live mount, copies the result
to the stick, writes the boot sector for legacy BIOS, and handles the 4 GB FAT32
file limit by splitting `install.wim` or by formatting NTFS. Menu 5 is the
optional archive step, for when the build has to be kept as one shareable file.

The menu follows the actual flow - download, mount, debloat, deploy. Mounting is
the only step that prepares an image: give it an `.iso` and it unpacks
`sources\install.esd` into the workspace itself, so there is nothing to convert
by hand first.

### 1 - Download Windows ISO

Pick product, release, architecture. Files are fetched per file with failover:
**WinHTTP → BITS → aria2c**, so a file that fails one way is demoted for that
file only instead of restarting the run. Downloads resume from partials, and a
stale oversized partial or an `HTTP 416` resets that one file safely.

Verified end to end: 98 files, 8.29 GB, zero failures.

When the download finishes, the official UUP converter turns the verified
package set into a bootable ISO. It runs windowless: WINTER shows the current
step, the bytes written and the elapsed time on its own screen instead of
handing the console over to another program.

### 2 - Mount / unmount

Hand it any `.wim`, `.esd`, `.swm` or `.iso`:

- `.wim` is used as-is.
- `.esd` is read directly by wimlib, so no expansion step is needed.
- `.iso` has its `sources\install.esd` (or `install.wim`) unpacked to
  `output\fromiso` first, then that copy is mounted.

Servicing happens through DISM against the mounted image. Every mount is
read-write, so the image can actually be serviced, and nothing reaches the
`.wim` until you choose **Unmount and save**.

- While an image is mounted, every other menu entry except 3, 4 and 5 is locked.
- **Unmount and throw the changes away** discards cleanly.
- If WINTER dies mid-mount, the next start shows a recovery screen that
  separates images DISM still knows about from orphaned folders, and asks you
  explicitly to discard, commit or clear. Nothing is ever auto-deleted and
  nothing is ever auto-committed.

### 3 - Debloat

Debloat works on the image you already mounted, never on a second hidden one,
so it can't silently service something other than what you're looking at. Three
categories, four tiers each:

| Tier | Apps | Packages | Features |
|------|------|----------|----------|
| 1 Safe | Keeps what Windows needs | Safe removal set | Safe disable set |
| 2 No security | Everything not security-related | Everything removable except security | Everything removable except security |
| 3 Everything | Bare bootable core | Bare bootable core | Bare bootable core |
| 4 Custom | Your own pick | Your own pick | Your own pick |

A run returns to the debloat menu when it finishes, so the next category is one
keypress away rather than a trip back through the main menu.

- **Apps** - provisioned Store packages. An image that ships no provisioned apps
  says so plainly instead of opening an empty tier screen.

  Apps are a property of the image, not of this tool. An empty Apps list means
  the media genuinely stages no `.appx` payload: `ProgramData\Microsoft\Windows
  \AppRepository\Packages` is the folder Windows records staged apps in, and
  when it is empty DISM truthfully answers "0 provisioned Appx packages".
  Checked against a build downloaded by this tool (`26300.10253`, internal
  SVC_IM channel): UUP dump lists `appxPresent: true` yet no loose `.appx` or
  `.msix` files, and none of the ESD payloads in that set contains a
  `WindowsApps` or `AppRepository` tree. The same binary against a retail-channel
  ISO of the same version (`26300.9168`) lists 57 apps, so the difference is the
  source media. Internal flight sets can ship without the app payload; media
  that carries provisioned apps lists them normally. Packages and Features are
  unaffected and work on either.

Every item gets its own log line with an exit code. One item that the image
doesn't carry (a stale package variant answering `0x800f0805`) is reported and
skipped; it no longer abandons the rest of the plan.

### 4 - Write a bootable USB

Two screens, and no hidden choices between them:

- **Pick the disk.** One screen lists every removable disk with its size and
  current layout. Nothing is selected silently and internal disks are excluded.
- **Confirm.** Shows the source, the layout, the sizes, and the exact sentence
  naming the disk that is about to be erased.

The layout is decided by the install image, not by taste:

| Condition | Result |
|---|---|
| `install.wim` fits under 4 GB (with margin) | FAT32 / MBR |
| Image is larger | NTFS / GPT |
| Source is a solid `.esd` | Expanded to `.wim` first, then split if needed |
| FAT32 needed and image is large | Split into `.swm` parts |

Before anything is erased, the staged tree is inspected again and the write
refuses on a contradiction: a leftover `.esd` or `.swm` under an NTFS layout, or
an oversized `.wim` under a FAT32 layout. `diskpart` handles the erase, the
partition table and the format; `bootsect` writes the boot code, with `/mbr` on
the MBR path only, so a GPT disk never has MBR code written to its first sector.

The staging tree is always removed after the attempt, success or failure, so a
failed write costs nothing except time.

### 5 - Build a bootable ISO

Captures the live mount and writes a finished ISO beside `WINTER.exe`. The boot
files and media tree come from the source ISO the mount came from, so the result
is a complete setup medium rather than a bare image.

- Debloating first is optional. A build of an untouched mount is a repack of
  stock media, which is supported and simply costs the capture time.
- The capture refuses to run if the mount is not a complete Windows tree: no
  `Windows\System32\ntoskrnl.exe`, or no `winload.exe` / `winload.efi`, means
  the mount is broken and packing it would produce an image that cannot boot.
- Image mode follows the source: an `.esd` source stays an `.esd`, a `.wim`
  source stays an editable `.wim`, a pre-split source stays split.
- Expect roughly an hour for a full recapture at these sizes.

### 6 - Credits

The people first: **sigxz** (writer and maintainer), **OpenCode** (agent
harness), **DeepSeek V4.1 Flash** (pair programmer). Then one line naming the
components WINTER is built on and one naming the Windows components it uses
from your own install.

### 7 - Clear workspace

One typed confirmation, then the whole private workspace goes: UUP packages,
build output, unpacked tools, staged backups, mounts and every log. It refuses
outright while an image is mounted, because the mount folder lives inside the
workspace.

Finished ISOs are never in reach - they sit beside `WINTER.exe`, not in the
workspace - so clearing costs you only caches and re-downloads them.

---

## Safety and behaviour

- Destructive actions ask for confirmation that names the exact target.
- Writes are atomic: temporary file, then rename.
- Nothing fails silently - every step lands in a daily log with its exit code.
- Wide-character APIs throughout; paths with spaces and non-ASCII names work.
- Exiting clears the whole console scrollback.
- Only one instance runs at a time.

## Workspace

```
%LOCALAPPDATA%\WINTER\
  logs\      winter-YYYYMMDD.log - every step and exit code
  uup\       downloaded package sets
  output\    build output, unpacked ISO copies, staged tool backups
  mount\     active DISM mount points
  tools\     embedded helpers (aria2c, 7zr, the converter) extracted on demand
```

Finished ISOs land beside `WINTER.exe` (next to `build\Release\`), never in the
workspace, which is why clearing the workspace cannot take them.

## Building

Requires MSVC with the C++20 toolset. Static CRT, x64 Release:

```
msbuild WINTER.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output: `build\Release\WINTER.exe`.

Helpers (aria2c, 7zr, the converter archive) are embedded as RCDATA and
extracted to `tools\` at runtime; they are not loose files next to the exe.
