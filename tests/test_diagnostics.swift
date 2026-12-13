import Foundation

@main
struct DiagnosticRegression {
    static func main() throws {
        let clean = NTFSMountStatus(readOnly: false, safetyFlags: 0, io: NTFSIOStatistics())
        let hibernated = NTFSMountStatus(readOnly: true, safetyFlags: 2, io: NTFSIOStatistics())
        precondition(clean.isConsistent && hibernated.isConsistent)
        precondition(!NTFSMountStatus(readOnly: false, safetyFlags: 2, io: NTFSIOStatistics()).isConsistent)
        precondition(!NTFSMountStatus(readOnly: true, safetyFlags: 32, io: NTFSIOStatistics()).isConsistent)
        // A read-only request (write-protected device, `diskutil mount
        // readOnly`, or DA after a failed check) names that cause first, then
        // what the read-only inspection found.
        let forced = NTFSMountStatus(readOnly: true, safetyFlags: 16 | 4, io: NTFSIOStatistics())
        precondition(forced.isConsistent && forced.readOnlyExplanation.hasPrefix("Read-only access was requested"))
        precondition(forced.readOnlyExplanation.contains("Fast Startup"))
        let requested = NTFSMountStatus(readOnly: true, safetyFlags: 16, io: NTFSIOStatistics())
        precondition(requested.isConsistent && requested.readOnlyExplanation.contains("requested"))
        precondition(!NTFSMountStatus(readOnly: false, safetyFlags: 16, io: NTFSIOStatistics()).isConsistent)
        let dirtyRW = NTFSMountStatus(readOnly: false, safetyFlags: 1, io: NTFSIOStatistics())
        precondition(dirtyRW.isConsistent && dirtyRW.writableWithDirtyFlag)
        for flags: UInt32 in [3, 5, 7, 9, 17, 33] {
            precondition(!NTFSMountStatus(readOnly: false, safetyFlags: flags, io: NTFSIOStatistics()).isConsistent)
        }
        precondition(!NTFSMountStatus(readOnly: false, safetyFlags: 1, io: NTFSIOStatistics(),
                                      discardedWindowState: 4).isConsistent)
        let dirtyReport = DiagnosticReport.make(appVersion: "regression", extensionPresent: true,
            registered: true, signatureValid: true, extensionState: .enabled,
            volumes: [DiagnosticVolume(index: 1, mounted: true, kernelReadOnly: false,
                                       filesystem: "mntfs", module: dirtyRW)])
        precondition(dirtyReport.volumes.first?.readOnly == false)
        precondition(dirtyReport.checks.contains {
            $0.name == "NTFS volume 1" && $0.status == .warning && $0.detail.contains("dirty flag")
        })
        precondition(hibernated.readOnlyExplanation.contains("hibernation"))
        precondition(!hibernated.readOnlyExplanation.contains("preserves"))
        for flags: UInt32 in [1, 1 | 16] {
            let dirty = NTFSMountStatus(readOnly: true, safetyFlags: flags, io: NTFSIOStatistics())
            let reason = dirty.readOnlyExplanation
            precondition(reason.contains("dirty flag") && reason.contains("Back up") && reason.contains("chkdsk"))
        }
        // A failed automatic pass: what is already gone is reported too.
        let partial = NTFSMountStatus(readOnly: true, safetyFlags: 2 | 8, io: NTFSIOStatistics(),
                                      discardedWindowState: 4)
        precondition(partial.isConsistent && partial.readOnlyExplanation.contains("reset the NTFS journal"))
        let reset = NTFSMountStatus(readOnly: false, safetyFlags: 0, io: NTFSIOStatistics(),
                                    discardedWindowState: 6)
        precondition(reset.isConsistent && reset.discardedExplanation!.contains("hiberfil.sys"))
        precondition(clean.discardedExplanation == nil)
        precondition(!NTFSMountStatus(readOnly: false, safetyFlags: 0, io: NTFSIOStatistics(),
                                      discardedWindowState: 1).isConsistent)
        let encoded = try JSONEncoder().encode(reset)
        let decodedStatus = try JSONDecoder().decode(NTFSMountStatus.self, from: encoded)
        precondition(decodedStatus == reset)
        // Older extensions omit the field.
        let legacy = try JSONDecoder().decode(NTFSMountStatus.self,
            from: JSONEncoder().encode(clean))
        precondition(legacy.discardedWindowState == nil && legacy.isConsistent)
        let failed = NTFSMountStatus(readOnly: true, safetyFlags: 0, io: NTFSIOStatistics(), failureError: EIO)
        precondition(failed.isConsistent && failed.readOnlyExplanation.contains("Writing stopped"))
        precondition(!NTFSMountStatus(readOnly: false, safetyFlags: 0, io: NTFSIOStatistics(), failureError: EIO).isConsistent)

        let input = DiagnosticVolume(index: 1, mounted: true, kernelReadOnly: false,
            filesystem: "mntfs", module: hibernated)
        precondition(input.readOnly == true)
        let report = DiagnosticReport.make(appVersion: "regression", extensionPresent: true,
            registered: true, signatureValid: true, volumes: [input])
        let decoded = try JSONDecoder().decode(DiagnosticReport.self, from: report.json)
        precondition(decoded.volumes == [input] && decoded.schemaVersion == 2)
        precondition(decoded.volumes[0].module?.schemaVersion == 1)
        precondition(decoded.checks.contains { $0.name == "Extension activation" && $0.status == .ok })
        precondition(decoded.checks.contains { $0.name == "NTFS volume 1" && $0.status == .warning })
        let noMount = DiagnosticReport.make(appVersion: "regression", extensionPresent: true,
            registered: true, signatureValid: nil, extensionState: .enabled, volumes: [])
        precondition(noMount.checks.contains { $0.name == "Extension activation" && $0.status == .unknown })
        precondition(noMount.checks.contains { $0.name == "Extension enablement" && $0.status == .ok })
        let offline = DiagnosticVolume(index: 1, mounted: false, kernelReadOnly: true,
            filesystem: "mntfs", module: clean)
        let failedMount = DiagnosticVolume(index: 2, mounted: false, kernelReadOnly: nil,
            filesystem: "", module: nil, mountErrorCode: 49244)
        let apple = DiagnosticVolume(index: 3, mounted: true, kernelReadOnly: true,
            filesystem: "ntfs", module: nil, mountErrorCode: Int(EIO))
        let unverified = DiagnosticVolume(index: 4, mounted: true, kernelReadOnly: false,
            filesystem: "mntfs", module: nil)
        precondition(offline.readOnly == nil && offline.module == nil && offline.filesystem == "unknown")
        precondition(unverified.readOnly == nil && failedMount.readOnly == nil)
        precondition(apple.readOnly == true && apple.mountErrorCode == nil)
        let driveReport = DiagnosticReport.make(appVersion: "regression", extensionPresent: true,
            registered: true, signatureValid: true, extensionState: .enabled,
            volumes: [offline, failedMount, apple, unverified])
        let driveRoundTrip = try JSONDecoder().decode(DiagnosticReport.self, from: driveReport.json)
        precondition(driveRoundTrip.volumes == [offline, failedMount, apple, unverified])
        precondition(driveReport.checks.contains { $0.name == "NTFS volume 1" && $0.status == .unknown && $0.detail.contains("Not mounted") })
        precondition(driveReport.checks.contains {
            $0.name == "NTFS volume 2" && $0.status == .error &&
            $0.detail.contains("code 49244") && $0.detail.contains("Verify")
        })
        precondition(driveReport.checks.contains { $0.name == "NTFS volume 3" && $0.detail.contains("macOS read-only NTFS driver") })
        precondition(driveReport.checks.contains { $0.name == "Extension activation" && $0.status == .unknown })
        let disabled = DiagnosticReport.make(appVersion: "regression", extensionPresent: true,
            registered: true, signatureValid: true, extensionState: .disabled, volumes: [input])
        precondition(disabled.checks.contains { $0.name == "Extension enablement" && $0.status == .warning })
        precondition(disabled.checks.contains { $0.name == "Extension activation" && $0.status == .ok })
        let unknown = DiagnosticVolume(index: 2, mounted: true, kernelReadOnly: true,
            filesystem: "/Volumes/Private Drive", module: nil)
        let missing = DiagnosticReport.make(appVersion: "regression", extensionPresent: false,
            registered: nil, signatureValid: nil, volumes: [unknown])
        precondition(missing.checks.contains { $0.name == "NTFS volume 2" && $0.status == .unknown })
        precondition(missing.checks.contains { $0.name == "Extension bundle" && $0.status == .error })
        precondition(!String(decoding: missing.json, as: UTF8.self).contains("Private Drive"))
        precondition(!String(decoding: missing.json, as: UTF8.self).contains("/Volumes/"))

        // Raw command output is bounded, and hung child processes cannot keep
        // the diagnostics worker blocked indefinitely.
        let bounded = DiagnosticCommand.run("/usr/bin/printf", ["%s", String(repeating: "x", count: 10000)], outputLimit: 128)
        precondition(bounded.status == 0 && bounded.output.count == 128)
        let start = Date()
        let timeout = DiagnosticCommand.run("/bin/sleep", ["5"], timeout: 0.05)
        precondition(timeout.status == nil && Date().timeIntervalSince(start) < 2)
        precondition(DiagnosticCommand.run("/no/such/tool", []).status == nil)
        print("Diagnostics tests passed (live evidence, unknown states, read-only reasons, JSON round trip, privacy, command limits)")
    }
}
