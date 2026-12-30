import Darwin
import Foundation
import Security

/// Opens a disk device through Apple's authopen(1), which asks for an
/// administrator and hands back the open descriptor.
///
/// Do not replace this with a root shell from `osascript … with administrator
/// privileges`. Raw access to a drive also needs a macOS privacy approval, even
/// for root, and macOS 27 charges that shell to its background authtrampoline
/// helper, which can neither ask nor use a permission granted to MNtfs.
/// authopen is checked against the app that started it.
enum DeviceAccess {
    enum Failure: Error, Equatable {
        case cancelled
        /// EPERM from open(2): the privacy approval is missing, not the password.
        case privacyDenied
        case failed(String)
    }

    static let tool = "/usr/libexec/authopen"

    /// Blocks while macOS shows its dialogs; call off the main thread. The
    /// caller owns the returned descriptor.
    static func open(_ device: String, writable: Bool, prompt: String) throws -> Int32 {
        let authorization = try authorize(
            right: "sys.openfile.\(writable ? "readwrite" : "readonly").\(device)", prompt: prompt)
        defer { AuthorizationFree(authorization, []) }
        var external = AuthorizationExternalForm()
        guard AuthorizationMakeExternalForm(authorization, &external) == errAuthorizationSuccess else {
            throw Failure.failed("The administrator authorization could not be used.")
        }

        var sockets: [Int32] = [-1, -1]
        guard socketpair(AF_UNIX, SOCK_STREAM, 0, &sockets) == 0 else {
            throw Failure.failed(String(cString: strerror(errno)))
        }
        defer { close(sockets[0]) }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = ["-stdoutpipe", "-extauth", "-o", String(writable ? O_RDWR : O_RDONLY), device]
        let input = Pipe(), errors = Pipe()
        process.standardInput = input
        process.standardOutput = FileHandle(fileDescriptor: sockets[1], closeOnDealloc: false)
        process.standardError = errors
        do { try process.run() } catch {
            close(sockets[1])
            throw Failure.failed(error.localizedDescription)
        }
        // Only authopen may hold this end, so its exit ends the wait below.
        close(sockets[1])
        // An early authopen exit must surface as an error, not kill the app.
        _ = fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1)
        try? input.fileHandleForWriting.write(contentsOf: withUnsafeBytes(of: &external) { Data($0) })
        try? input.fileHandleForWriting.close()

        let descriptor = receiveDescriptor(from: sockets[0])
        let message = String(decoding: errors.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        process.waitUntilExit()
        if let descriptor { return descriptor }
        throw failure(message: message, status: process.terminationStatus)
    }

    static func failure(message: String, status: Int32) -> Failure {
        if message.localizedCaseInsensitiveContains(String(cString: strerror(EPERM))) { return .privacyDenied }
        return .failed(message.isEmpty ? "authopen exited with status \(status)." : message)
    }

    /// False once the drive behind `descriptor` is gone or `device` names another.
    static func descriptor(_ descriptor: Int32, isStillAt device: String) -> Bool {
        var held = stat(), named = stat()
        guard fstat(descriptor, &held) == 0, stat(device, &named) == 0 else { return false }
        return held.st_mode & S_IFMT == S_IFBLK && named.st_mode & S_IFMT == S_IFBLK
            && held.st_rdev == named.st_rdev
    }

    private static func authorize(right: String, prompt: String) throws -> AuthorizationRef {
        var reference: AuthorizationRef?
        guard AuthorizationCreate(nil, nil, [], &reference) == errAuthorizationSuccess, let reference else {
            throw Failure.failed("The administrator authorization could not be started.")
        }
        let status = right.withCString { name in
            prompt.withCString { text in
                kAuthorizationEnvironmentPrompt.withCString { key in
                    var item = AuthorizationItem(name: name, valueLength: 0, value: nil, flags: 0)
                    var hint = AuthorizationItem(name: key, valueLength: strlen(text),
                                                 value: UnsafeMutableRawPointer(mutating: text), flags: 0)
                    return withUnsafeMutablePointer(to: &item) { item in
                        withUnsafeMutablePointer(to: &hint) { hint in
                            var rights = AuthorizationRights(count: 1, items: item)
                            var environment = AuthorizationEnvironment(count: 1, items: hint)
                            return AuthorizationCopyRights(
                                reference, &rights, &environment,
                                [.interactionAllowed, .extendRights, .preAuthorize], nil)
                        }
                    }
                }
            }
        }
        guard status == errAuthorizationSuccess else {
            AuthorizationFree(reference, [])
            if status == errAuthorizationCanceled { throw Failure.cancelled }
            throw Failure.failed(SecCopyErrorMessageString(status, nil) as String? ?? "Authorization error \(status).")
        }
        return reference
    }

    /// Receives one SCM_RIGHTS descriptor, or nil when the peer closed first.
    static func receiveDescriptor(from socket: Int32) -> Int32? {
        // Control messages are 4-byte aligned on macOS: header, then the Int32.
        let headerSize = MemoryLayout<cmsghdr>.size
        let controlSize = headerSize + MemoryLayout<Int32>.size
        let control = UnsafeMutableRawPointer.allocate(byteCount: controlSize, alignment: MemoryLayout<cmsghdr>.alignment)
        defer { control.deallocate() }
        var byte: UInt8 = 0
        return withUnsafeMutablePointer(to: &byte) { byte -> Int32? in
            var vector = iovec(iov_base: byte, iov_len: 1)
            return withUnsafeMutablePointer(to: &vector) { vector -> Int32? in
                var message = msghdr(msg_name: nil, msg_namelen: 0, msg_iov: vector, msg_iovlen: 1,
                                     msg_control: control, msg_controllen: socklen_t(controlSize), msg_flags: 0)
                var count: Int
                repeat { count = recvmsg(socket, &message, 0) } while count < 0 && errno == EINTR
                guard count >= 0, message.msg_controllen >= socklen_t(controlSize) else { return nil }
                let header = control.load(as: cmsghdr.self)
                guard header.cmsg_level == SOL_SOCKET, header.cmsg_type == SCM_RIGHTS,
                      header.cmsg_len >= socklen_t(controlSize) else { return nil }
                let descriptor = control.load(fromByteOffset: headerSize, as: Int32.self)
                guard descriptor >= 0 else { return nil }
                _ = fcntl(descriptor, F_SETFD, FD_CLOEXEC)
                return descriptor
            }
        }
    }
}
