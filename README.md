# MNtfs — NTFS read/write for macOS

Mount and **write** NTFS drives on macOS with **no kernel extension, no disabled
SIP, and no reduced security**. MNtfs is a menu-bar app whose file-system
extension is built on Apple's [FSKit](https://developer.apple.com/documentation/fskit)
(macOS 15.4+) and the proven NTFS engine from
[libntfs-3g](https://github.com/tuxera/ntfs-3g) — the first FSKit-based NTFS
*write* driver we know of, with no FUSE layer anywhere.

Runs at Full Security on Apple Silicon (developed on macOS 26 / M5).

## Features

- Read **and write** NTFS volumes through Apple's official FSKit plumbing.
- **Automatic writes with the NTFS dirty flag.** If the dirty flag is the only
  finding, MNtfs enables writes on every writable drive without prompting.
  The flag stays set. The drive window and Diagnostics show a warning.
  **Writing can cause data loss** if the file system is inconsistent.
  Back up important files and check the drive in Windows. MNtfs does not
  perform a full consistency scan or repair.
- If the dirty flag appears alongside any other warning, MNtfs blocks writes
  and leaves the journal and hibernation image alone. Incomplete checks and
  explicit read-only requests also block writes.
- For **Windows Fast Startup / hibernation** alone, a writable mount resets
  the open NTFS journal without replaying it and removes any detected
  hibernation image. This loses the saved session. After writing from the Mac,
  connect the drive to Windows only after Windows has started. Turning off
  Fast Startup avoids the issue.
- Runs in the menu bar, starts at login and automatically mounts NTFS drives
  without reopening the app or replugging.
- Verify extension enablement through FSKit, including the installed app copy.
  The manager window has a normal application menu and Dock icon while open.
- Mount/remount through Disk Arbitration with media-attachment identity checks
  before and after unmount. Busy volumes are left mounted; automatic takeover
  makes one attempt after the extension is confirmed enabled.
- Stop new writes after a device/writeback failure and retain the first error
  until eject. The live status shows the reason even when kernel mount flags
  still describe the original read/write mount.
- Coalesce drive-list refreshes, discard stale snapshots and preserve the last
  known list on scan failure. Sample disks appear only in the developer preview.
- Shows drives correctly as *Windows NT File System (NTFS)* in Finder and Disk
  Utility (on request, macOS Installer adds a small name bundle to
  `/Library/Filesystems`; delete `mntfs.fs` there in Finder to remove it).
- Reformat a removable NTFS drive from the app (Erase).
- Check for signed updates from the menu bar; automatic checks run daily.
  Installing an update requires ejecting drives using the MNtfs extension.
- Create/read symbolic links; read Windows symlinks and supported junctions.
- Read, list, set and remove NTFS alternate data streams through macOS extended
  attributes, including create-only and replace-only semantics.
- Collect local diagnostics from the menu bar or volume window; copy or save a
  JSON report with mount-time safety state, extension evidence and I/O counters.
  Drive names, paths, UUIDs and network identity are omitted; nothing is uploaded.

## Install (from the DMG)

The signed, notarized `MNtfs-<version>.dmg` runs on any Apple Silicon Mac
(macOS 15.4+) — no developer account needed.

1. Open the DMG, drag **MNtfs** to *Applications*, and launch it.
2. When prompted, choose **Install** to add NTFS name support. macOS Installer
   opens and asks for an admin password. If macOS then asks whether Installer
   may make the change, choose **Allow**.
3. Enable **FastNTFSFSModule** in *System Settings → General → Login Items &
   Extensions → File System Extensions*.
4. Plug in an NTFS drive. The mount policy above applies immediately, including
   automatic writing when only the dirty flag is set.

*Erase* asks for an admin password. If macOS also asks whether MNtfs may access
the removable drive, choose **Allow**. If MNtfs reports that access was not
allowed, turn it on in *Privacy & Security → Full Disk Access* and reopen it.

### Extension enabled, but the drive is not mounted

The extension setting applies to the app. A drive needs to be mounted before
MNtfs can show its access mode. Select **Mount** to check. If Windows is
hibernating on that drive, resume Windows and shut it down fully first.

If **Mount** fails with **49244**, macOS may have rejected the volume during
the file system check. The code alone cannot identify the underlying problem.
With the drive still unmounted, select **Verify**. MNtfs checks the NTFS
dirty flag, hibernation state and journal without making changes. This is a
limited check. A clean result does not rule out other file system errors.

In versions 0.1.4 and 0.1.5, **Verify** can report **Invalid request (-69886)**
before the check starts. With the extension enabled and the drive still
**Not mounted**, run `/sbin/fsck_fskit -t mntfs -n /dev/diskXsY` in Terminal.
Replace `/dev/diskXsY` with the current **Device** shown for that volume.
It can change after reconnecting.

If FSKit reports **Permission denied (code 13)** without any MNtfs findings,
the volume state is still unknown. An administrator can retry the same
read-only check in Terminal with `sudo /sbin/fsck_fskit -t mntfs -n /dev/diskXsY`.
The **Copy Command** button fills in the selected device when available.
Confirm the device still matches the unmounted volume before running the
command. Enter the password only in Terminal. If access is still denied,
keep the output along with **Diagnostics → Copy Report**.

Versions 0.1.4 and 0.1.5 can report **the volume dirty flag is set** followed
by **Resource busy (code 16)** when the NTFS check blocks a mount. New builds
allow writing when the dirty flag is the only finding. The flag alone cannot
identify the cause. To check the volume and resolve the warning, follow these steps.

1. Connect the drive to Windows. Back up important files to another device.
   If the drive cannot be read or Windows asks to format it, stop and recover
   the data before attempting repairs.
2. Close files on the drive. In an administrator Command Prompt, use
   `chkdsk X:` with the correct drive letter to check the volume. After
   backup, if repair is indicated or the flag persists, use `chkdsk X: /f`.
3. Wait for the check to finish and run `fsutil dirty query X:`. If it reports
   **is not dirty**, safely eject the drive and reconnect it to the Mac.
   Do not use **Erase** or force writes to resolve this error.

## Build from source

Requires Xcode 16.3+ and a **paid** Apple Developer team: the FSKit entitlement
`com.apple.developer.fskit.fsmodule` is restricted and needs a real provisioning
profile (free personal teams are refused).

```sh
./scripts/build-vendor.sh     # static libntfs-3g + ntfsprogs (once)
xcodebuild -project "$PWD/FastNTFS.xcodeproj" -scheme FastNTFS \
    -configuration Release -allowProvisioningUpdates build
```

`scripts/release.sh` produces a Developer-ID-signed, notarized, stapled DMG and
ZIP, plus a signed Sparkle appcast (set `ASC_KEY` / `ASC_KEY_ID` / `ASC_ISSUER`
to your App Store Connect API key). See [RELEASING.md](RELEASING.md) for key setup,
the first manual installation, feed hosting, and later release steps.

## Test without mounting a drive

The regression suites run against temporary NTFS images and an in-memory
device; they do not mount or modify connected drives:

```sh
./scripts/test.sh
```

The suite covers mount-state preservation, process exit immediately after sync,
the persistent write-error barrier, FSKit callback adapters, symlinks/junctions,
streams, privacy-safe diagnostics, attachment replacement and refresh races.
See [DURABILITY.md](DURABILITY.md) for the exact
synchronization contract and the limits of simulated failure tests.

`tests/bench_fntfs.c` measures engine throughput, verifies content after
remount, and counts device calls. Its arguments are `<disposable-image> <MiB>
[chunk-KiB] [device-latency-us]`. Test both 64 KiB and 1 MiB calls: larger
buffers alone can conceal the overhead of repeated metadata I/O. The raw
baseline uses a separate scratch file beside the image. These results measure
the bridge; measure Finder copies on a real drive separately to include FSKit,
USB, and physical media latency.

## How it works

```
Finder / any app → kernel FSKit client → FastNTFSFSModule.appex (Swift)
    → fntfs.c bridge → libntfs-3g → FSBlockDeviceResource (block I/O via fskitd)
```

- One `ntfs_inode` per MFT record; hot files stay in an LRU cache with their
  `$DATA` open, avoiding libntfs-3g's double-instance coherence bugs.
- Device callbacks only ever see sector-aligned I/O; unaligned writes become
  read-modify-write cycles under a single volume lock. Large writes read only
  partial edge sectors and write the complete interior directly; small metadata
  updates stay grouped to minimize device calls.
- A bounded 256 KiB cache avoids repeated small bitmap/MFT reads. Writes reach
  the device immediately and invalidate all overlapping cached reads, including
  on failure. Each mount owns a fresh cache.
- The Windows hidden/system flags on the root directory are kept on disk,
  while the FSKit root is exposed as visible with its reserved root item ID.
- Overwrite renames keep the old target under a temporary name until the move
  fully succeeds, so a failed rename never loses data.

## Limitations (v0.1)

- New POSIX symlinks use WSL reparse points. Windows symlinks, supported
  current-volume junctions and Interix links are readable. Cross-volume targets,
  cloud placeholders and other reparse tags are not resolved; their raw data is
  available read-only and their ordinary file contents cannot be overwritten.
- Streams use literal xattr names (including Unicode spelling) with a 127-byte
  name limit and 16 MiB value limit. Larger/unrepresentable streams are preserved
  on disk. There is no AFP_AfpInfo/AFP_Resource translation or `file:stream` path
  syntax. See [METADATA.md](METADATA.md) for the mapping and examples.
- Permissions are synthesized (ownerless volume model, like exFAT).
- FSKit's public flush API does not certify physical power-loss protection.
  The bridge does not provide active transactional journaling; eject drives
  before disconnecting them. See [DURABILITY.md](DURABILITY.md).
- Erase requires a stable volume or partition UUID. If macOS cannot provide
  either identifier, MNtfs refuses the operation instead of relying on a reused
  BSD device number, capacity, and partition type.

If a mounted drive is missing from Desktop, check **Finder → Settings →
General → External disks** (and **Hard disks** for internal volumes). Finder
controls this preference independently of the driver. See [Apple's guide to
showing connected devices](https://support.apple.com/guide/mac-help/mchlp1039/mac).

## License

Links `vendor/ntfs-3g` (GPL-2.0-or-later) statically, so MNtfs as a whole is
distributed under **GPL-2.0**.
