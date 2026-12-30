import Darwin
import Foundation

@main
struct EraseRegression {
    static func main() throws {
        let selected = VolumeStore.eraseIdentity(volumeUUID: "A", diskUUID: "P1")
        let original: [String: Any] = ["VolumeUUID": "A", "DiskUUID": "P1",
                                      "TotalSize": 1_000_000, "Content": "Windows_NTFS"]
        // A second drive can reuse the same /dev/disk node, size and type.
        let replacement: [String: Any] = ["VolumeUUID": "B", "DiskUUID": "P2",
                                         "TotalSize": 1_000_000, "Content": "Windows_NTFS"]
        precondition(VolumeStore.matchesEraseIdentity(original, expected: selected))
        precondition(!VolumeStore.matchesEraseIdentity(replacement, expected: selected))
        precondition(!VolumeStore.matchesEraseIdentity(["VolumeUUID": "A"], expected: selected))
        precondition(!VolumeStore.matchesEraseIdentity(original, expected: [:]))
        precondition(VolumeStore.eraseIdentity(volumeUUID: "", diskUUID: nil).isEmpty)
        let mbr = VolumeStore.eraseIdentity(volumeUUID: "A", diskUUID: nil)
        precondition(VolumeStore.matchesEraseIdentity(original, expected: mbr))
        precondition(!VolumeStore.matchesEraseIdentity(replacement, expected: mbr))

        try checkTarget()
        checkDeviceAccess()
        try checkFormat(mkntfs: CommandLine.arguments[2])
        print("erase tests passed (identity, target changes, descriptor passing, formatting an image file; no disk touched)")
    }

    /// The same checks run before the password and again once the drive is held.
    static func checkTarget() throws {
        let good: [String: Any] = ["VolumeUUID": "A", "TotalSize": 1_000_000, "Content": "Windows_NTFS",
                                   "MountPoint": "", "Ejectable": true]
        func problem(_ changes: [String: Any], status: Int32 = 0) throws -> String? {
            let info = try PropertyListSerialization.data(
                fromPropertyList: good.merging(changes) { $1 }, format: .xml, options: 0)
            return VolumeStore.eraseTargetProblem(
                device: "/dev/disk99", info: .init(status: status, out: info), identity: ["VolumeUUID": "A"],
                expectedSize: 1_000_000, expectedContent: "Windows_NTFS", unmountDetail: "")
        }
        precondition(try! problem([:]) == nil)
        precondition(try! problem([:], status: 1)!.contains("no longer readable"))
        precondition(try! problem(["MountPoint": "/Volumes/X"])!.contains("could not be unmounted"))
        precondition(try! problem(["VolumeUUID": "B"])!.contains("UUID changed"))
        precondition(try! problem(["Content": "Apple_APFS"])!.contains("type changed"))
        precondition(try! problem(["TotalSize": 2_000_000])!.contains("size changed"))
        precondition(try! problem(["Ejectable": false])!.contains("not a removable drive"))
    }

    static func checkDeviceAccess() {
        var sockets: [Int32] = [-1, -1]
        precondition(socketpair(AF_UNIX, SOCK_STREAM, 0, &sockets) == 0)
        var pipeEnds: [Int32] = [-1, -1]
        precondition(pipe(&pipeEnds) == 0)
        send(pipeEnds[1], over: sockets[1])
        let received = DeviceAccess.receiveDescriptor(from: sockets[0])!
        precondition(received != pipeEnds[1])
        precondition(fcntl(received, F_GETFD) & FD_CLOEXEC != 0)
        precondition(write(received, "x", 1) == 1)
        var byte: UInt8 = 0
        precondition(read(pipeEnds[0], &byte, 1) == 1 && byte == UInt8(ascii: "x"))
        // authopen exits without sending anything when it cannot open the drive.
        close(sockets[1])
        precondition(DeviceAccess.receiveDescriptor(from: sockets[0]) == nil)
        // Only a block device can be formatted, and only the one that was named.
        precondition(!DeviceAccess.descriptor(received, isStillAt: "/dev/disk0"))
        precondition(!DeviceAccess.descriptor(received, isStillAt: "/dev/disk-missing"))
        for descriptor in [sockets[0], received] + pipeEnds { close(descriptor) }

        precondition(DeviceAccess.failure(message: "authopen: /dev/disk9: Operation not permitted", status: 1)
                     == .privacyDenied)
        precondition(DeviceAccess.failure(message: "Resource busy", status: 1) == .failed("Resource busy"))
        precondition(DeviceAccess.failure(message: "", status: 3) == .failed("authopen exited with status 3."))
    }

    static func checkFormat(mkntfs: String) throws {
        let image = FileManager.default.temporaryDirectory.appendingPathComponent("mntfs-erase-\(UUID().uuidString).img")
        defer { try? FileManager.default.removeItem(at: image) }
        let descriptor = open(image.path, O_RDWR | O_CREAT | O_EXCL, 0o600)
        precondition(descriptor >= 0 && ftruncate(descriptor, 64 << 20) == 0)
        defer { close(descriptor) }
        let result = VolumeStore.formatNTFS(mkntfs: mkntfs, descriptor: descriptor, label: "Dữ liệu 'A'")
        precondition(result.ok, result.text)
        var magic = [UInt8](repeating: 0, count: 8)
        precondition(pread(descriptor, &magic, 8, 3) == 8 && String(decoding: magic, as: UTF8.self) == "NTFS    ")
        // A drive that cannot be written reports failure instead of success.
        let readOnly = open(image.path, O_RDONLY)
        defer { close(readOnly) }
        precondition(!VolumeStore.formatNTFS(mkntfs: mkntfs, descriptor: readOnly, label: "X").ok)
    }

    static func send(_ descriptor: Int32, over socket: Int32) {
        let size = MemoryLayout<cmsghdr>.size + MemoryLayout<Int32>.size
        let control = UnsafeMutableRawPointer.allocate(byteCount: size, alignment: 4)
        defer { control.deallocate() }
        control.storeBytes(of: cmsghdr(cmsg_len: socklen_t(size), cmsg_level: SOL_SOCKET, cmsg_type: SCM_RIGHTS),
                           as: cmsghdr.self)
        control.storeBytes(of: descriptor, toByteOffset: MemoryLayout<cmsghdr>.size, as: Int32.self)
        var byte: UInt8 = 0
        withUnsafeMutablePointer(to: &byte) { byte in
            var vector = iovec(iov_base: byte, iov_len: 1)
            withUnsafeMutablePointer(to: &vector) { vector in
                var message = msghdr(msg_name: nil, msg_namelen: 0, msg_iov: vector, msg_iovlen: 1,
                                     msg_control: control, msg_controllen: socklen_t(size), msg_flags: 0)
                precondition(sendmsg(socket, &message, 0) == 1)
            }
        }
    }
}
