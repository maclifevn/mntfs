#!/bin/sh
# Package mntfs.fs, the name-only bundle that makes Finder and Disk Utility
# show "Windows NT File System (NTFS)". Apple's Installer has to place it:
# since macOS 27, /Library/Filesystems needs a privacy approval that a root
# shell started by osascript cannot request, so cp fails with EPERM there.
# Usage: build-name-support-pkg.sh OUTPUT.pkg
#   MNTFS_INSTALLER_ID  "Developer ID Installer: …" identity (unset = unsigned)
set -eu
TASK_ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
OUT="${1:?usage: build-name-support-pkg.sh OUTPUT.pkg}"
SOURCE="$TASK_ROOT/NameSupport"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/mntfs-name-pkg.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
umask 022
VERSION=$(plutil -extract CFBundleShortVersionString raw "$SOURCE/Info.plist")
IDENTIFIER=$(plutil -extract CFBundleIdentifier raw "$SOURCE/Info.plist")

mkdir -p "$WORK/root/mntfs.fs/Contents/Resources"
install -m 0644 "$SOURCE/Info.plist" "$WORK/root/mntfs.fs/Contents/Info.plist"

# Never relocate the bundle to a copy found elsewhere, and always reinstall:
# the version check would skip repairing a damaged bundle of the same version.
pkgbuild --analyze --root "$WORK/root" "$WORK/component.plist" >/dev/null
plutil -replace 0.BundleIsRelocatable -bool NO "$WORK/component.plist"
plutil -replace 0.BundleIsVersionChecked -bool NO "$WORK/component.plist"
pkgbuild --root "$WORK/root" --component-plist "$WORK/component.plist" \
    --identifier "$IDENTIFIER" --version "$VERSION" --ownership recommended \
    --install-location /Library/Filesystems "$WORK/component.pkg" >/dev/null

if [ -n "${MNTFS_INSTALLER_ID:-}" ]; then
    productbuild --distribution "$SOURCE/Distribution.xml" --package-path "$WORK" \
        --sign "$MNTFS_INSTALLER_ID" --timestamp "$WORK/product.pkg" >/dev/null
else
    productbuild --distribution "$SOURCE/Distribution.xml" --package-path "$WORK" \
        "$WORK/product.pkg" >/dev/null
fi
mkdir -p "$(dirname "$OUT")"
mv -f "$WORK/product.pkg" "$OUT"
echo "OK: $OUT"
