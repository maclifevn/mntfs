#!/bin/sh
# Build standalone regressions and run only against temporary NTFS images.
set -eu
TASK_ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
cd "$TASK_ROOT"
TASK_TMP=$(mktemp -d /tmp/mntfs-tests.XXXXXX)
trap 'rm -rf "$TASK_TMP"' EXIT
CLANG_MODULE_CACHE_PATH="$TASK_TMP/module-cache"
export CLANG_MODULE_CACHE_PATH
LIB="$TASK_ROOT/vendor/ntfs-3g/libntfs-3g/.libs/libntfs-3g.a"
MKNTFS="$TASK_ROOT/vendor/ntfs-3g/ntfsprogs/mkntfs"
[ -f "$LIB" ] && [ -x "$MKNTFS" ] || {
    echo "Run ./scripts/build-vendor.sh first."
    exit 1
}

compile_c() {
    clang -O2 -arch arm64 -mmacosx-version-min=15.4 \
        -I vendor/ntfs-3g/include -I vendor/ntfs-3g/include/ntfs-3g \
        "$@" "$LIB" -framework CoreFoundation
}
make_image() {
    mkfile -n 64m "$1"
    "$MKNTFS" -Q -F -L Regression "$1" > "$TASK_TMP/mkntfs.log" 2>&1
}

compile_c tests/test_mount_policy.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_mount_policy"
for state in dirty hibernate journal v2journal both dirty-hibernate dirty-journal dirty-v2journal dirty-both; do
    make_image "$TASK_TMP/$state.img"
    "$TASK_TMP/test_mount_policy" "$TASK_TMP/$state.img" "$state"
done

compile_c tests/test_durability.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_durability"
make_image "$TASK_TMP/durability.img"
"$TASK_TMP/test_durability" "$TASK_TMP/durability.img"

compile_c tests/test_error_latch.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_error_latch"
for state in write short-write read flush; do
    make_image "$TASK_TMP/latch-$state.img"
    "$TASK_TMP/test_error_latch" "$TASK_TMP/latch-$state.img" "$state"
done

compile_c tests/test_metadata.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_metadata"
make_image "$TASK_TMP/metadata.img"
"$TASK_TMP/test_metadata" "$TASK_TMP/metadata.img"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    -import-objc-header Sources/FSModule/BridgingHeader.h \
    Sources/Shared/NTFSStatus.swift Sources/FSModule/BlockDevice.swift tests/test_block_device.swift \
    -o "$TASK_TMP/test_block_device"
"$TASK_TMP/test_block_device"

compile_c -DFNTFS_TESTING tests/test_fntfs.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_fntfs"
make_image "$TASK_TMP/engine.img"
"$TASK_TMP/test_fntfs" "$TASK_TMP/engine.img"

compile_c -DFNTFS_TESTING -DSECTOR=4096 tests/test_fntfs.c Sources/FSModule/Bridge/fntfs.c \
    -o "$TASK_TMP/test_fntfs_4k"
make_image "$TASK_TMP/engine-4k.img"
"$TASK_TMP/test_fntfs_4k" "$TASK_TMP/engine-4k.img"

compile_c tests/test_device_io.c -o "$TASK_TMP/test_device_io"
"$TASK_TMP/test_device_io"

clang -O2 -arch arm64 -mmacosx-version-min=15.4 \
    -I vendor/ntfs-3g/include -I vendor/ntfs-3g/include/ntfs-3g \
    -c Sources/FSModule/Bridge/fntfs.c -o "$TASK_TMP/fntfs.o"
xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    -import-objc-header Sources/FSModule/BridgingHeader.h \
    Sources/Shared/NTFSStatus.swift Sources/FSModule/NTFSVolume.swift Sources/FSModule/NTFSItem.swift \
    Sources/FSModule/BlockDevice.swift tests/test_volume.swift \
    "$TASK_TMP/fntfs.o" "$LIB" -framework CoreFoundation -o "$TASK_TMP/test_volume"
make_image "$TASK_TMP/volume.img"
"$TASK_TMP/test_volume" "$TASK_TMP/volume.img"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    -import-objc-header Sources/FSModule/BridgingHeader.h \
    Sources/Shared/NTFSStatus.swift Sources/FSModule/NTFSVolume.swift \
    Sources/FSModule/NTFSItem.swift Sources/FSModule/BlockDevice.swift \
    tests/test_fskit_metadata.swift "$TASK_TMP/fntfs.o" "$LIB" \
    -framework CoreFoundation -o "$TASK_TMP/test_fskit_metadata"
make_image "$TASK_TMP/fskit-metadata.img"
"$TASK_TMP/test_fskit_metadata" "$TASK_TMP/fskit-metadata.img" "$TASK_TMP/dirty.img" "$TASK_TMP/dirty-both.img"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    Sources/App/DiskMountService.swift tests/test_disk_mount.swift \
    -o "$TASK_TMP/test_disk_mount"
"$TASK_TMP/test_disk_mount"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    Sources/App/SnapshotRefreshCoordinator.swift tests/test_snapshot_refresh.swift \
    -o "$TASK_TMP/test_snapshot_refresh"
"$TASK_TMP/test_snapshot_refresh"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    Sources/App/ExtensionStatus.swift tests/test_extension_status.swift \
    -o "$TASK_TMP/test_extension_status"
"$TASK_TMP/test_extension_status"

xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    Sources/Shared/NTFSStatus.swift Sources/App/ExtensionStatus.swift Sources/App/Diagnostics.swift \
    Sources/App/DiskMountService.swift tests/test_diagnostics.swift -o "$TASK_TMP/test_diagnostics"
"$TASK_TMP/test_diagnostics"

# Package under a restrictive umask: the installed bundle must stay readable.
(umask 077; MNTFS_INSTALLER_ID= sh scripts/build-name-support-pkg.sh "$TASK_TMP/NTFSNameSupport.pkg")
for suite in test_volume_access test_erase test_label_support; do
    xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
        -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
        Sources/Shared/NTFSStatus.swift Sources/App/ExtensionStatus.swift Sources/App/Diagnostics.swift \
        Sources/App/DiskMountService.swift Sources/App/SnapshotRefreshCoordinator.swift \
        Sources/App/ContentView.swift Sources/App/UpdateSafety.swift Sources/App/DeviceAccess.swift \
        "tests/$suite.swift" -o "$TASK_TMP/$suite"
    "$TASK_TMP/$suite" "$TASK_TMP/NTFSNameSupport.pkg" "$MKNTFS"
done
xcrun swiftc -O -swift-version 5 -target arm64-apple-macos15.4 \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    Sources/App/UpdateSafety.swift tests/test_updates.swift -o "$TASK_TMP/test_updates"
"$TASK_TMP/test_updates"
python3 tests/test_update_archive.py
echo "All regression suites passed."
