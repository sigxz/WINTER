<table>
  <tr>
    <td><img src="assets/winter.png" width="96" alt="WINTER"></td>
    <td>
      <strong>Windows Image Debloater</strong><br>
      Download, Debloat, Deploy<br>
      Version 1.2
    </td>
  </tr>
</table>

A single self-contained Windows executable. No installer, no .NET, no runtime to
download. Drop it anywhere and run it; everything it caches lives in
`%LOCALAPPDATA%\WINTER`, and the only things it hands back are the images you
asked for.

---

## Menu

| # | Entry | What it does |
|---|-------|--------------|
| 1 | Download Windows ISO | Fetches a UUP set and builds a bootable ISO |
| 2 | Mount image | Servicing mount from `.wim`, `.esd`, `.swm` or `.iso` |
| 3 | Debloat image | Apps, Packages, Features, four tiers each (needs a mounted image) |
| 4 | Write bootable USB | Setup media from an ISO, image from the live mount (needs a mounted image) |
| 5 | Build ISO | Captures the live mount into a finished ISO (needs a mounted image) |
| 6 | Clear workspace | Wipes caches and logs; shows **Unmount and clear workspace** while mounted |
| 7 | Credits | People and components |
| 0 | Exit | Leaves WINTER |

The order is the real flow: download, mount, debloat, deploy.

## Download

Files are fetched per file with failover: **WinHTTP -> BITS -> aria2c**, so one
bad file does not restart the run. Downloads resume from partials. The converter runs
windowless with a live line for step, bytes and elapsed time.

## Mount

- `.wim` is used as-is, `.esd` is read directly by wimlib.
- `.iso` has its `sources\install.esd` unpacked to `output\fromiso` first.
- Every mount is read-write, and nothing reaches the image until **Unmount and
  save**.
- While mounted, every other entry except 3, 4 and 5 is locked.
- If WINTER dies mid-mount, the next start shows a recovery screen and asks
  explicitly to discard, commit or clear. Nothing is auto-deleted or
  auto-committed.

## Debloat

Works on the image you already mounted, never a hidden second one.

| Tier | Scope |
|------|-------|
| 1 Safe | Legacy and optional payload only |
| 2 No security | Everything removable except core, security and release identity; language and servicing packages are included |
| 3 Everything | Everything removable except the bare bootable core |
| 4 Custom | Your own pick |

Every item gets its own log line with an exit code. A package the image does not
carry (`0x800f0805`) is reported and skipped, not fatal to the run. The release
identity and enablement packages (the update that turns the 26100 base into
26H2 and the version data it owns) are treated as core: no tier removes them,
because the installed system would fall back to the base release on first boot
while the image file still claimed to be 26H2.

A debloated image also stops apps from installing themselves after Setup: the
consumer app-staging switches are written into the machine and every profile
hive, removed packages get their `Deprovisioned` record, and the OOBE updater
entries that fetch new Outlook, Dev Home and Mobile devices are deleted from the
image. The inbox accessibility tools (Live Captions, Magnifier, Narrator and
Voice Access) are stripped from the image, Get Started and desktop stickers are
turned off, and Family Safety and Mobile devices are in the safe-bloat list.
Get Started and Windows Backup are hidden from the Start menu through their
Client.CBS manifest entries instead of removing the core package, Start menu
recommendations and account notifications are turned off per profile so online
promoted apps do not fill the menu, and Xbox mode, Game Bar and Game Mode are
disabled by policy and per-profile registry values. Each profile also gets
optimizations for windowed games and notifications turned off, AutoPlay turned
off, and Bluetooth disabled by default through the supported Connectivity
policy. Windows Spotlight stays available in Personalization: the policies that
hid it are no longer written and are removed from images that carry them. The
Wi-Fi, Ethernet and wireless packages are ordinary debloat items, so a user can
remove them at any tier that reaches them.

## Windows Update

WINTER does not force Windows Update installs or disable Windows Update
services or policies. Updates that stage during Setup or servicing finish only
after a restart; there is no supported way to force those updates to complete
without one, so WINTER leaves Windows Update to Windows and reports this
limitation rather than promising a rebootless install.

## Write USB

Two explicit choices, both FAT32: `1 UEFI` (GPT) and `2 MBR/BIOS`. The boot tree
comes from a setup ISO, the image from the debloated live mount. If `install.wim`
exceeds the FAT32 limit it is split. `diskpart` handles the erase, partition table
and format; `bootsect` writes boot code, with `/mbr` on the MBR path only. The
staging tree is always removed afterwards.

## Build ISO

Captures the live mount and writes an ISO beside `WINTER.exe`, using the source
ISO for the boot files and media tree. Refuses to pack a mount that lacks
`ntoskrnl.exe` or a loader. Expect roughly an hour for a full recapture.

## Safety

- Destructive actions ask for a confirmation naming the exact target.
- Writes are atomic: temporary file, then rename.
- Nothing fails silently; every step lands in a daily log with its exit code.
- Wide-character APIs throughout; paths with spaces and non-ASCII names work.
- Only one instance runs at a time.

## Workspace

```
%LOCALAPPDATA%\WINTER\
  logs\      winter-YYYYMMDD.log - every step and exit code
  uup\       downloaded package sets
  output\    build output, unpacked ISO copies
  mount\     active DISM mount points
  tools\     embedded helpers, extracted on demand
```

Finished ISOs land beside `WINTER.exe`, never in the workspace, so clearing the
workspace cannot take them.

## Building

MSVC with the C++20 toolset, static CRT, x64 Release:

```
msbuild WINTER.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output: `build\Release\WINTER.exe`. Helpers are embedded as RCDATA and extracted
to `tools\` at runtime.
