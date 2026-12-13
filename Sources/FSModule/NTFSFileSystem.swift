//
//  NTFSFileSystem.swift
//  FastNTFS — FSUnaryFileSystem: probe, load, and check NTFS block devices.
//

import Foundation
import FSKit
import os

let log = Logger(subsystem: "com.fastntfs.FSModule", category: "fs")

private func posixError(_ code: Int32) -> NSError {
    NSError(domain: NSPOSIXErrorDomain, code: Int(code))
}

final class NTFSFileSystem: FSUnaryFileSystem, FSUnaryFileSystemOperations {

    static let shared = NTFSFileSystem()

    private var activeVolume: NTFSVolume?
    private var activeDevice: BlockDevice?

    /// The block resource this module instance is working with. FSKit runs a
    /// separate extension process per resource, so within a process this
    /// identifies the one device being probed/loaded/checked. Guarded by a lock
    /// because probe and the check task can run on different threads.
    private let resourceLock = NSLock()
    private var _lastResource: FSBlockDeviceResource?
    fileprivate var lastResource: FSBlockDeviceResource? {
        get { resourceLock.lock(); defer { resourceLock.unlock() }; return _lastResource }
        set { resourceLock.lock(); defer { resourceLock.unlock() }; _lastResource = newValue }
    }

    func probeResource(resource: FSResource,
                       replyHandler reply: @escaping (FSProbeResult?, Error?) -> Void) {
        guard let block = resource as? FSBlockDeviceResource else {
            reply(FSProbeResult.notRecognized, nil)
            return
        }
        lastResource = block
        let dev = BlockDevice(resource: block)
        var name = [CChar](repeating: 0, count: 256)
        var serial: UInt64 = 0
        let pr = fntfs_probe(dev.opaque, devPread, dev.sizeBytes,
                             dev.sectorSize, &name, &serial)
        withExtendedLifetime(dev) {}

        switch Int(pr) {
        case FNTFS_PROBE_USABLE:
            let label = String(cString: name)
            log.info("probe \(block.bsdName, privacy: .public): NTFS '\(label, privacy: .public)'")
            reply(FSProbeResult.usable(
                name: label,
                containerID: FSContainerIdentifier(
                    uuid: NTFSVolume.uuid(fromSerial: serial))), nil)
        case FNTFS_PROBE_RECOGNIZED:
            log.info("probe \(block.bsdName, privacy: .public): NTFS but not mountable")
            reply(FSProbeResult.usableButLimited(
                name: String(cString: name),
                containerID: FSContainerIdentifier(
                    uuid: NTFSVolume.uuid(fromSerial: serial))), nil)
        default:
            reply(FSProbeResult.notRecognized, nil)
        }
    }

    func loadResource(resource: FSResource, options: FSTaskOptions,
                      replyHandler reply: @escaping (FSVolume?, Error?) -> Void) {
        guard let block = resource as? FSBlockDeviceResource else {
            reply(nil, posixError(ENOTSUP))
            return
        }
        lastResource = block
        let taskOptions = options.taskOptions
        let readOnly = NTFSVolume.requestsReadOnly(taskOptions)
            || !block.isWritable
        // Defer dirty and Windows state handling until mount, when we have
        // the final read-only options and FSKit's resource flush works.
        log.notice("load \(block.bsdName, privacy: .public) options=\(taskOptions, privacy: .public) writableResource=\(block.isWritable)")

        let dev = BlockDevice(resource: block)
        var name = [CChar](repeating: 0, count: 256)
        var serial: UInt64 = 0
        var err: Int32 = 0
        guard let v = fntfs_mount(dev.opaque, devPread,
                                  readOnly ? nil : devPwrite,
                                  devFlush, dev.sizeBytes, dev.sectorSize,
                                  readOnly, &name, &serial, &err) else {
            NSLog("FastNTFS: fntfs_mount FAILED errno=\(err)")
            log.error("mount \(block.bsdName, privacy: .public) failed: errno \(err)")
            reply(nil, posixError(err == 0 ? EIO : err))
            return
        }

        let label = String(cString: name)
        let effectiveReadOnly = fntfs_is_readonly(v)
        log.notice("mounted \(block.bsdName, privacy: .public) readOnly=\(effectiveReadOnly) safetyState=\(fntfs_mount_state(v))")
        let volume = NTFSVolume(device: dev, readOnly: effectiveReadOnly, vol: v,
                                name: label, serial: serial)
        activeVolume = volume
        activeDevice = dev
        containerStatus = .ready   // FSKit itself transitions .ready → .active
        reply(volume, nil)
    }

    func unloadResource(resource: FSResource, options: FSTaskOptions,
                        replyHandler reply: @escaping (Error?) -> Void) {
        let err = activeVolume?.shutdownVolume() ?? 0
        activeVolume = nil
        activeDevice = nil
        reply(err == 0 ? nil : posixError(-err))
    }

    func didFinishLoading() {
        log.info("FastNTFS module loaded")
    }
}

// MARK: - fsck / format entry points

extension NTFSFileSystem: FSManageableResourceMaintenanceOperations {

    func startCheck(task: FSTask, options: FSTaskOptions) throws -> Progress {
        guard let block = lastResource else {
            log.error("NTFS check could not start because FSKit supplied no block resource")
            throw posixError(EINVAL)
        }
        let progress = Progress(totalUnitCount: 100)
        DispatchQueue.global().async {
            // Honest scope: this inspects the volume's consistency *state*
            // (dirty flag, hibernation image, unreplayed $LogFile) without
            // modifying anything. It is not a full chkdsk-style repair.
            let dev = BlockDevice(resource: block)
            var state: UInt32 = 0
            let rc = fntfs_check_state(dev.opaque, devPread, dev.sizeBytes,
                                       dev.sectorSize, &state)
            log.notice("NTFS check returned \(rc, privacy: .public), safety flags \(state, privacy: .public), read errors \(dev.ioStatistics.readErrors, privacy: .public)")
            withExtendedLifetime(dev) {}
            progress.completedUnitCount = 100
            guard rc == 0 else {
                task.logMessage("MNtfs: cannot read the volume as NTFS (errno \(-rc))")
                task.didComplete(error: posixError(-rc))
                return
            }
            if state == 0 {
                task.logMessage("MNtfs: the dirty flag, hibernation state and NTFS journal look clean. This limited check does not verify all files or metadata.")
                task.didComplete(error: nil)
                return
            }
            if state & UInt32(FNTFS_VSTATE_DIRTY) != 0 {
                task.logMessage("MNtfs: the NTFS dirty flag is set. Check this volume in Windows.")
            }
            if state & UInt32(FNTFS_VSTATE_HIBERNATED) != 0 {
                task.logMessage("MNtfs: a Windows hibernation / Fast Startup image is present")
            }
            if state & UInt32(FNTFS_VSTATE_LOG_DIRTY) != 0 {
                task.logMessage("MNtfs: the NTFS journal ($LogFile) has unreplayed state")
            }
            if state & UInt32(FNTFS_VSTATE_UNKNOWN) != 0 {
                task.logMessage("MNtfs: one or more safety checks could not complete")
            }
            // Disk Arbitration may fall back to read-only for automatic mounts.
            // A manual mount can instead report 49244 before loadResource.
            if NTFSVolume.canEnableWriting(state: state) {
                if state == UInt32(FNTFS_VSTATE_DIRTY) {
                    task.logMessage("MNtfs allows writing with the dirty flag still set. Writing may cause data loss. This check did not repair the volume.")
                } else {
                    task.logMessage("A read-write mount can reset the NTFS journal and delete hiberfil.sys, losing the saved Windows session. Resume Windows and shut it down fully before mounting to preserve your work.")
                }
                task.didComplete(error: nil)
                return
            }
            task.logMessage("MNtfs cannot allow writes. Back up important files before repairing this drive in Windows.")
            task.didComplete(error: posixError(EBUSY))
        }
        return progress
    }

    func startFormat(task: FSTask, options: FSTaskOptions) throws -> Progress {
        throw posixError(ENOTSUP)
    }
}
