// Regressions for the NTFS name support package. The package is only expanded
// into a disposable directory: nothing is installed or authorized, and no disk
// is touched. Usage: test_label_support NTFSNameSupport.pkg
import Foundation

@main
struct LabelSupportRegression {
    static func main() throws {
        let package = CommandLine.arguments[1]
        let fm = FileManager.default
        let scratch = fm.temporaryDirectory.appendingPathComponent("mntfs-label-test-\(UUID().uuidString)")
        try fm.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? fm.removeItem(at: scratch) }
        let expanded = scratch.appendingPathComponent("expanded")
        _ = try run("/usr/sbin/pkgutil", ["--expand-full", package, expanded.path])
        let component = expanded.appendingPathComponent("component.pkg")

        // The payload is the bundle the app looks for after Installer finishes.
        let bundle = component.appendingPathComponent("Payload/mntfs.fs")
        precondition(VolumeStore.labelSupportInstalled(at: bundle.path))
        precondition(!VolumeStore.labelSupportInstalled(at: scratch.appendingPathComponent("absent.fs").path))
        let plist = try PropertyListSerialization.propertyList(
            from: Data(contentsOf: bundle.appendingPathComponent("Contents/Info.plist")),
            options: [], format: nil) as! [String: Any]
        let personalities = plist["FSPersonalities"] as! [String: [String: String]]
        precondition(personalities["NTFS"]?["FSName"] == "Windows NT File System (NTFS)")
        // Name only: claiming media types would compete with the FSKit module.
        precondition(plist["FSMediaTypes"] == nil)

        // Installer must put it exactly where Finder and Disk Utility look.
        let info = try XMLDocument(contentsOf: component.appendingPathComponent("PackageInfo"))
        let root = info.rootElement()!
        func attribute(_ name: String) -> String? { root.attribute(forName: name)?.stringValue }
        let location = attribute("install-location")!
        precondition(location + "/mntfs.fs" == VolumeStore.labelBundlePath, location)
        precondition(attribute("auth") == "root")
        // Relocation would follow a stray copy of the bundle to another folder.
        precondition(attribute("relocatable") == "false")
        let relocated = try info.nodes(forXPath: "//relocate/bundle")
        precondition(relocated.isEmpty)
        // A version check would skip repairing a damaged bundle.
        let versionChecked = try info.nodes(forXPath: "//bundle-version/bundle")
        precondition(versionChecked.isEmpty)

        // Owned by root and readable by every user, whatever the build umask.
        let bom = try run("/usr/bin/lsbom", ["-p", "fMUG", component.appendingPathComponent("Bom").path])
        let entries = bom.split(separator: "\n")
            .map { $0.split(separator: "\t").map { $0.trimmingCharacters(in: .whitespaces) } }
            .filter { !$0[0].contains("/._") }
        let modes = Dictionary(uniqueKeysWithValues: entries.map { ($0[0], $0.dropFirst().joined(separator: " ")) })
        precondition(modes == [
            ".": "drwxr-xr-x root wheel",
            "./mntfs.fs": "drwxr-xr-x root wheel",
            "./mntfs.fs/Contents": "drwxr-xr-x root wheel",
            "./mntfs.fs/Contents/Info.plist": "-rw-r--r-- root wheel",
            "./mntfs.fs/Contents/Resources": "drwxr-xr-x root wheel",
        ], "\(modes)")
        print("NTFS name support tests passed (package payload, location, no relocation, ownership, permissions)")
    }

    static func run(_ tool: String, _ arguments: [String]) throws -> String {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = arguments
        let output = Pipe()
        process.standardOutput = output
        try process.run()
        let data = output.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        precondition(process.terminationStatus == 0, "\(tool) exited with \(process.terminationStatus)")
        return String(decoding: data, as: UTF8.self)
    }
}
