// No disk operations. Exercise the same model the detail pane and sidebar use.
import Foundation

@main
struct VolumeAccessRegression {
    static func main() {
        var drive = VolumeItem(id: "test", name: "Test NTFS", sizeBytes: 4_000_000_000_000,
            device: "", fileSystem: "Windows NTFS", content: "Windows_NTFS",
            mountPoint: nil, kernelReadOnly: nil, ejectable: true, isNTFS: true,
            nobrowse: false, usedBytes: 0, freeBytes: 0, isSample: true)
        precondition(drive.access == .unmounted && drive.usedFraction == nil)
        precondition(drive.accessText == "Mount to check" && drive.accessNote?.contains("Mount") == true)
        drive.mountErrorCode = 49244
        precondition(drive.accessText == "Unavailable")
        precondition(drive.access == .unmounted && drive.accessNote?.contains("49244") == true)
        precondition(drive.accessNote?.contains("Verify") == true && drive.accessNote?.contains("Back up") == true)
        checkVerification(drive)
        drive.mountErrorCode = nil

        drive.mountPoint = "/Volumes/Test"
        drive.mountedFileSystem = "ntfs"
        drive.kernelReadOnly = true
        precondition(drive.access == .readOnly && drive.accessNote?.contains("macOS") == true)
        drive.mountedFileSystem = "mntfs"
        drive.kernelReadOnly = false
        precondition(drive.access == .unverified)
        drive.driverStatus = NTFSMountStatus(readOnly: false, safetyFlags: 0, io: NTFSIOStatistics())
        drive.freeBytes = drive.sizeBytes
        precondition(drive.access == .readWrite && drive.usedFraction == 0)
        drive.kernelReadOnly = nil
        precondition(drive.access == .unverified)
        drive.kernelReadOnly = true
        precondition(drive.access == .readOnly)
        drive.kernelReadOnly = false
        drive.driverStatus = NTFSMountStatus(readOnly: false, safetyFlags: 1, io: NTFSIOStatistics())
        precondition(drive.access == .readWrite && drive.accessNote?.contains("dirty flag") == true)
        drive.driverStatus = NTFSMountStatus(readOnly: false, safetyFlags: 3, io: NTFSIOStatistics())
        precondition(drive.access == .unverified)
        drive.driverStatus = NTFSMountStatus(readOnly: true, safetyFlags: 1, io: NTFSIOStatistics())
        precondition(drive.access == .readOnly && drive.accessNote?.contains("repair") == true)
        drive.driverStatus = NTFSMountStatus(readOnly: true, safetyFlags: 0, io: NTFSIOStatistics(), failureError: EIO)
        precondition(drive.access == .readOnly && drive.accessNote?.contains("Writing stopped") == true)

        // Unmount takes precedence over stale flags, capacity and live status.
        drive.mountPoint = nil
        precondition(drive.access == .unmounted && drive.usedFraction == nil)
        drive.mountPoint = ""
        precondition(drive.access == .unmounted && drive.usedFraction == nil)
        print("Volume access tests passed (unmounted, unknown, Apple NTFS, MNtfs, safety and I/O failure)")
    }

    static func checkVerification(_ sample: VolumeItem) {
        var drive = sample
        let identity = VolumeAttachmentIdentity(device: "/dev/disk999s1", registryID: 23,
            mediaUUID: nil, volumeUUID: nil, writable: true)
        drive.device = identity.device
        drive.attachmentIdentity = identity
        var current: VolumeAttachmentIdentity? = identity
        var attempts = 0
        func outcome(_ status: Int32?, _ message: String, state: FilesystemExtensionState = .enabled) -> NTFSVerification.Outcome {
            NTFSVerification.check(drive, extensionState: state, unmountedIdentity: { device in
                precondition(device == identity.device)
                return current
            }, execute: { path, arguments in
                attempts += 1
                precondition(path == "/sbin/fsck_fskit")
                precondition(arguments == ["-t", "mntfs", "-n", identity.device])
                return .init(status: status, output: Data(message.utf8))
            })
        }
        func check(_ status: Int32?, _ message: String, state: FilesystemExtensionState = .enabled) -> String {
            guard case .message(let text) = outcome(status, message, state: state) else {
                preconditionFailure("Unexpected administrator suggestion")
            }
            return text
        }
        // A sample, disabled copy, mounted drive or reused device must never run fsck.
        _ = check(0, "")
        drive.isSample = false
        precondition(check(0, "", state: .disabled).contains("Enable"))
        drive.mountPoint = "/Volumes/Mounted"
        _ = check(0, "")
        drive.mountPoint = nil
        current = nil
        _ = check(0, "")
        current = VolumeAttachmentIdentity(device: identity.device, registryID: 24,
            mediaUUID: nil, volumeUUID: nil, writable: true)
        _ = check(0, "")
        precondition(attempts == 0)

        current = identity
        precondition(check(0, "MNtfs: volume state is clean\n") == "MNtfs: volume state is clean")
        precondition(check(0, "MNtfs: Fast Startup image is present").contains("Fast Startup"))
        let busy = "fsck_fskit: Resource busy"
        let dirty = check(16, busy + "\nMNtfs: the volume dirty flag is set")
        precondition(dirty.contains("code 16") && dirty.contains("dirty flag") && !dirty.contains(busy))
        precondition(check(16, busy).contains(busy))
        precondition(check(0, "").contains("unknown"))
        precondition(check(nil, "partial output").contains("timed out"))
        precondition(attempts == 6)

        let denied = #"fsck_fskit: operation exiting with error Error Domain=NSPOSIXErrorDomain Code=13 "Permission denied""#
        precondition(outcome(1, denied) == .permissionDenied(identity))
        precondition(outcome(EACCES, "") == .permissionDenied(identity))
        precondition(attempts == 8, "No automatic elevated retry")
        precondition(check(1, "Domain=NSPOSIXErrorDomain Code=130").contains("Code=130"))
        precondition(check(EACCES, "MNtfs: cannot read the volume as NTFS (errno 13)").contains("errno 13"))
        precondition(NTFSVerification.terminalCommand(for: identity) == "sudo /sbin/fsck_fskit -t mntfs -n /dev/disk999s1")
        for invalid in ["/dev/disk1s2\n", "/dev/disk1s2 -y", "/dev/disk1; echo", "/dev/other", "/dev/disk"] {
            let invalidTarget = VolumeAttachmentIdentity(device: invalid, registryID: 23,
                mediaUUID: nil, volumeUUID: nil, writable: true)
            precondition(NTFSVerification.terminalCommand(for: invalidTarget) == nil)
        }
        print("Read-only NTFS verification tests passed")
    }
}
