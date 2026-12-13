import DiskArbitration
import Foundation

@MainActor private final class MockDiskBackend: DiskMountBackend {
    var current: VolumeAttachmentIdentity?
    var afterUnmount: (() -> Void)?
    var unmountError: Error?
    var mountError: Error?
    var pauseUnmount = false
    var pending: CheckedContinuation<Void, Never>?
    var mounts = 0
    var unmounts = 0
    init(_ current: VolumeAttachmentIdentity) { self.current = current }
    func identity(for device: String) -> VolumeAttachmentIdentity? { current }
    func mount(_ expected: VolumeAttachmentIdentity) async throws {
        mounts += 1
        if let mountError { throw mountError }
    }
    func unmount(_ expected: VolumeAttachmentIdentity) async throws {
        unmounts += 1
        if let unmountError { throw unmountError }
        if pauseUnmount { await withCheckedContinuation { pending = $0 } }
        afterUnmount?()
    }
}

@main @MainActor struct DiskMountRegression {
    static func main() async throws {
        func identity(_ id: UInt64, writable: Bool = true) -> VolumeAttachmentIdentity {
            VolumeAttachmentIdentity(device: "/dev/disk99s1", registryID: id,
                mediaUUID: "MEDIA", volumeUUID: "VOLUME", writable: writable)
        }
        let selected = identity(10)
        precondition(!selected.matches(identity(11))) // same BSD name + UUIDs, different attachment
        precondition(!identity(0).matches(identity(0)))

        let backend = MockDiskBackend(selected)
        let service = DiskMountService(backend: backend)
        try await service.remount(selected, requireWritable: true)
        precondition(backend.unmounts == 1 && backend.mounts == 1)

        backend.current = identity(11)
        do { try await service.remount(selected); preconditionFailure("Reused disk node accepted") }
        catch DiskMountError.targetChanged {}
        precondition(backend.unmounts == 1 && backend.mounts == 1)

        backend.current = selected
        backend.afterUnmount = { backend.current = identity(11) }
        do { try await service.remount(selected); preconditionFailure("Replacement disk mounted") }
        catch DiskMountError.targetChanged {}
        precondition(backend.unmounts == 2 && backend.mounts == 1)
        backend.afterUnmount = nil

        backend.current = selected
        backend.unmountError = POSIXError(.EBUSY)
        do { try await service.remount(selected); preconditionFailure("Busy unmount ignored") }
        catch { precondition((error as NSError).code == Int(EBUSY)) }
        precondition(backend.mounts == 1)
        backend.unmountError = nil

        backend.current = identity(10, writable: false)
        let before = backend.unmounts
        do { try await service.remount(selected, requireWritable: true); preconditionFailure("Write-protected drive unmounted") }
        catch DiskMountError.writeProtected {}
        precondition(backend.unmounts == before)

        backend.current = selected
        backend.pauseUnmount = true
        let first = Task { try await service.remount(selected) }
        for _ in 0..<10000 { if backend.pending != nil { break }; await Task.yield() }
        precondition(backend.pending != nil)
        do { try await service.setMounted(true, identity: selected); preconditionFailure("Concurrent mount accepted") }
        catch DiskMountError.busy {}
        backend.pending?.resume(); backend.pending = nil
        try await first.value
        precondition(backend.mounts == 2)

        // An automatic takeover can finish unmounting and then fail to mount.
        // Keep the code through rescans but never attribute it to a new disk.
        backend.pauseUnmount = false
        precondition(DiskMountError.volumeCheckFailed == 49244)
        backend.mountError = NSError(domain: NSOSStatusErrorDomain, code: 49244)
        let attempts = backend.mounts
        do { try await service.remount(selected, requireWritable: true); preconditionFailure("Mount error suppressed") }
        catch { precondition((error as NSError).code == 49244) }
        precondition(backend.mounts == attempts + 1, "A failed check must not trigger a forced retry")
        precondition(service.mountErrors(forUnmounted: [selected])[selected.device] == 49244)
        precondition(service.mountErrors(forUnmounted: [identity(11)]).isEmpty)
        precondition(service.mountErrors(forUnmounted: [selected]).isEmpty)

        backend.mountError = NSError(domain: NSOSStatusErrorDomain, code: kDAReturnBusy,
            userInfo: [NSLocalizedDescriptionKey: "Busy /Volumes/Private Drive"])
        do { try await service.setMounted(true, identity: selected); preconditionFailure("Mount error suppressed") }
        catch { precondition((error as NSError).code == kDAReturnBusy) }
        let code = service.mountErrors(forUnmounted: [selected])[selected.device]!
        let message = DiskMountError.mountFailureMessage(code, isNTFS: true)
        precondition(code == kDAReturnBusy && message.contains("busy"))
        precondition(!message.contains("Private Drive"))
        precondition(DiskMountError.mountFailureMessage(kDAReturnNotWritable, isNTFS: true).contains("write protection"))
        precondition(!DiskMountError.mountFailureMessage(49244, isNTFS: false).contains("Windows"))
        backend.mountError = nil
        try await service.setMounted(true, identity: selected)
        precondition(service.mountErrors(forUnmounted: [selected]).isEmpty)
        print("Disk mount tests passed (attachment replacement, busy, write protection, serialization, mount errors and retry; no real disks)")
    }
}
