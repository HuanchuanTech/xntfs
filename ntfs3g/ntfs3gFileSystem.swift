//
//  ntfs3gFileSystem.swift
//  FSUnaryFileSystem delegate: probes a resource (block device or image file),
//  loads it as an ntfs3gVolume (via libntfs-3g), and tears it down.
//

import Foundation
import FSKit
import DiskArbitration

extension nfsk_probe_diagnostic_t {
    func reportError(resourceError: Error?) -> NSError? {
        var error = read_error != 0 ? resourceError as NSError? : nil
        for code in [read_error, error_code] where code != 0 {
            if error?.domain == NSPOSIXErrorDomain && error?.code == Int(code) { continue }
            error = NSError(domain: NSPOSIXErrorDomain, code: Int(code),
                            userInfo: error.map { [NSUnderlyingErrorKey: $0] })
        }
        return error
    }
}

@available(macOS 15.4, *)
final class ntfs3gFileSystem: FSUnaryFileSystem, FSUnaryFileSystemOperations,
                              FSManageableResourceMaintenanceOperations {

    private var volume: ntfs3gVolume?
    private let resourceQueue = DispatchQueue(label: "com.huanchuan.xntfs.resource.io", qos: .userInitiated,
                                              autoreleaseFrequency: .workItem)
    private let lifecycleLock = NSLock()
    private var loading = false
    private var unloading = false
    private var generation: UUID?

    private func finishLoad(_ loaded: ntfs3gVolume?, generation expected: UUID, error: Error?) {
        lifecycleLock.withLock {
            guard generation == expected else { return }
            volume = loaded
            loading = false
            if loaded == nil { generation = nil }
            containerStatus = loaded == nil ? .notReady(status: (error as NSError?) ?? posixError(EIO)) : .ready
        }
    }

    private func updateContainerStatus(_ status: FSContainerStatus, generation expected: UUID) {
        lifecycleLock.withLock {
            guard generation == expected, !unloading, volume != nil else { return }
            containerStatus = status
        }
    }

    // MARK: read-only resolution (mount options + per-scenario app preference)

    /// App Group + keys shared with the host app's AppSettings (keep both in sync).
    /// macOS requires third-party group container identifiers to use the Team ID prefix.
    private static let appGroupID = "529LJDH392.group.com.huanchuan.xntfs"
    private static let deviceReadOnlyKey = "deviceReadOnly"
    private static let imageReadOnlyKey = "imageReadOnly"

    // Auto-mounts can happen while the app is closed. Publish just one bit
    // per user, off the mount path, at most once per extension process.
    static let recordFirstMount: Void = {
        DispatchQueue.global(qos: .utility).async {
            let key = "hasMountedXntfsVolume" // Shared with ReviewPrompt.
            guard let defaults = UserDefaults(suiteName: appGroupID),
                  !defaults.bool(forKey: key) else { return }
            defaults.set(true, forKey: key)
        }
    }()

    private struct ReadOnlyDecision {
        let readOnly: Bool
        let isImage: Bool
        let key: String?
        let storedPreference: Bool?
        let source: String
    }

    /// Read-only if the mount explicitly asks for it; otherwise (a system auto-mount,
    /// carrying no explicit ro/rw) fall back to the user's per-scenario default from the
    /// shared App Group container — keyed by whether this is a disk image (default
    /// read-only) or a physical drive (default read/write).
    private static func readOnlyDecision(_ opts: [String], resource: FSResource) -> ReadOnlyDecision {
        if requestsReadOnly(opts) {
            return ReadOnlyDecision(readOnly: true, isImage: false, key: nil, storedPreference: nil, source: "mount-option-ro")
        }
        if requestsReadWrite(opts) {
            return ReadOnlyDecision(readOnly: false, isImage: false, key: nil, storedPreference: nil, source: "mount-option-rw")
        }
        let isImage = isDiskImage(resource)
        let key = isImage ? imageReadOnlyKey : deviceReadOnlyKey
        let stored = storedPreference(forKey: key)
        return ReadOnlyDecision(readOnly: stored ?? isImage,
                                isImage: isImage,
                                key: key,
                                storedPreference: stored,
                                source: stored == nil ? "scenario-default" : "app-group")
    }

    private static func storedPreference(forKey key: String) -> Bool? {
        guard let container = FileManager.default.containerURL(forSecurityApplicationGroupIdentifier: appGroupID) else {
            return nil
        }
        let url = container.appendingPathComponent("Library/Preferences/\(appGroupID).plist")
        guard let data = try? Data(contentsOf: url),
              let plist = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] else {
            return nil
        }
        return plist[key] as? Bool
    }

    /// A disk image presents as a block device whose DiskArbitration device model is
    /// "Disk Image" or whose protocol is "Disk Image" (the same signal diskutil shows);
    /// anything else is a drive.
    private static func isDiskImage(_ resource: FSResource) -> Bool {
        if #available(macOS 26.0, *), resource is FSPathURLResource { return true }
        guard let block = resource as? FSBlockDeviceResource,
              let session = DASessionCreate(kCFAllocatorDefault) else { return false }
        let names = bsdNameCandidates(block.bsdName)
        for name in names {
            let disk = name.withCString { DADiskCreateFromBSDName(kCFAllocatorDefault, session, $0) }
            guard let disk, let desc = DADiskCopyDescription(disk) as? [String: Any] else { continue }
            let model = desc[kDADiskDescriptionDeviceModelKey as String] as? String
            let proto = desc[kDADiskDescriptionDeviceProtocolKey as String] as? String
            if model?.localizedCaseInsensitiveContains("disk image") == true ||
                proto?.localizedCaseInsensitiveContains("disk image") == true {
                return true
            }
        }
        return false
    }

    private static func bsdNameCandidates(_ name: String) -> [String] {
        if name.hasPrefix("/dev/") {
            return [name, String(name.dropFirst("/dev/".count))]
        }
        return [name, "/dev/\(name)"]
    }

    /// `-r`, `--rdonly`, `--read-only`, bare `ro`/`rdonly`, or `-o <list>` containing them.
    private static func requestsReadOnly(_ taskOptions: [String]) -> Bool {
        matchOptions(taskOptions, tokens: ["ro", "rdonly"], flags: ["-r", "--rdonly", "--read-only", "rdonly", "ro"])
    }
    /// `-w`, bare `rw`, or `-o <list>` containing `rw`.
    private static func requestsReadWrite(_ taskOptions: [String]) -> Bool {
        matchOptions(taskOptions, tokens: ["rw"], flags: ["-w", "rw"])
    }

    private static func matchOptions(_ taskOptions: [String], tokens: Set<String>, flags: Set<String>) -> Bool {
        var i = 0
        while i < taskOptions.count {
            let opt = taskOptions[i]
            if flags.contains(opt) { return true }
            var oArg: String? = nil
            if opt == "-o", i + 1 < taskOptions.count { oArg = taskOptions[i + 1]; i += 1 }
            else if opt.hasPrefix("-o"), opt.count > 2 { oArg = String(opt.dropFirst(2)) }
            if let oArg {
                for tok in oArg.split(separator: ",") where tokens.contains(tok.trimmingCharacters(in: .whitespaces)) { return true }
            }
            i += 1
        }
        return false
    }

    // MARK: probe / load / unload

    private static func diagnosticFields(_ resource: FSResource) -> [DiagnosticEvent.Field: String] {
        if let block = resource as? FSBlockDeviceResource {
            let name = block.bsdName.hasPrefix("/dev/") ? String(block.bsdName.dropFirst(5)) : block.bsdName
            return [.device: name, .kind: "block", .mediaWritable: String(block.isWritable)]
        }
        if #available(macOS 26.0, *), let image = resource as? FSPathURLResource {
            return [.kind: "directImage", .mediaWritable: String(image.isWritable)]
        }
        return [.kind: "unknown"]
    }

    func probeResource(resource: FSResource, replyHandler: @escaping (FSProbeResult?, (any Error)?) -> Void) {
        resourceQueue.async(execute: DispatchWorkItem { [self] in
            probeResourceOnQueue(resource: resource, replyHandler: replyHandler)
        })
    }

    private func probeResourceOnQueue(resource: FSResource, replyHandler: @escaping (FSProbeResult?, (any Error)?) -> Void) {
        var fields = Self.diagnosticFields(resource)
        debugLog("probeResource resource=\(resourceTypeDescription(resource))")
        var e: Int32 = 0
        guard let made = Self.makeBackend(resource, allowWrite: false, out: &e) else {   // probe never writes
            fields[.reason] = "backendOpen"
            DiagnosticRecorder.shared.record(.probe, .failed, fields: fields, error: posixError(e))
            debugLog("probeResource makeBackend failed errno=\(e)")
            replyHandler(.notRecognized, nil)
            return
        }
        var name: UnsafeMutablePointer<CChar>?
        defer { free(name) }
        var serial: UInt64 = 0
        var diagnostic = nfsk_probe_diagnostic_t()
        var recognized: Int32 = 0
        let resourceError = nfsk_backend_capture_read_error(made.backend) {
            recognized = nfsk_probe_with_diagnostics(made.backend, &name, &serial, &diagnostic)
        }
        let totalBytes = nfsk_block_total_bytes(made.backend)
        made.cleanup()
        nfsk_backend_free(made.backend)
        guard recognized == 1, let name else {
            let reason = diagnostic.reason.map { String(cString: $0) } ?? "notRecognized"
            fields[.reason] = reason
            if let function = diagnostic.function {
                fields[.source] = "\(String(cString: function)).\(diagnostic.line)"
            }
            let error = diagnostic.reportError(resourceError: resourceError)
            DiagnosticRecorder.shared.record(.probe, reason == "missingNTFSSignature" ? .observed : .failed,
                                             fields: fields, error: error)
            let codes = DiagnosticError.chain(error).map { "\($0.domain)=\($0.code)" }.joined(separator: ",")
            debugLog("probeResource not recognized reason=\(reason) source=\(fields[.source] ?? "-") errno=\(diagnostic.error_code) errors=\(codes)")
            replyHandler(.notRecognized, nil)
            return
        }
        let label = String(cString: name)
        DiagnosticRecorder.shared.record(.probe, .succeeded, fields: fields)
        let uuid = NTFSVolumeSupport.volumeUUID(serial: serial, label: label, sizeBytes: totalBytes)
        let container = FSContainerIdentifier(uuid: uuid)
        debugLog("probeResource usable label=\(label) totalBytes=\(totalBytes) uuid=\(uuid.uuidString)")
        replyHandler(.usable(name: label, containerID: container), nil)
    }

    func loadResource(resource: FSResource, options: FSTaskOptions,
                      replyHandler: @escaping (FSVolume?, (any Error)?) -> Void) {
        loadResource(resource: resource, mountOptions: options.taskOptions, replyHandler: replyHandler)
    }

    // The array is a value snapshot: a queued load never borrows mutable task options.
    func loadResource(resource: FSResource, mountOptions: [String],
                      replyHandler: @escaping (FSVolume?, (any Error)?) -> Void) {
        let id = UUID()
        let accepted = lifecycleLock.withLock {
            guard volume == nil, !loading, !unloading else { return false }
            loading = true
            generation = id
            return true
        }
        guard accepted else { replyHandler(nil, posixError(EBUSY)); return }
        resourceQueue.async(execute: DispatchWorkItem { [self] in
            loadResourceOnQueue(resource: resource, options: mountOptions, generation: id, replyHandler: replyHandler)
        })
    }

    private func loadResourceOnQueue(resource: FSResource, options: [String], generation id: UUID,
                                     replyHandler: @escaping (FSVolume?, (any Error)?) -> Void) {
        debugLog("loadResource start resource=\(resourceTypeDescription(resource)) options=\(options)")
        let decision = Self.readOnlyDecision(options, resource: resource)
        var fields = Self.diagnosticFields(resource)
        fields[.attempt] = UUID().uuidString
        fields[.requestedReadOnly] = String(decision.readOnly)
        fields[.source] = decision.source
        let diagnosticContext = fields
        DiagnosticRecorder.shared.record(.load, .started, fields: fields)
        var e: Int32 = 0
        // Block-device mount options arrive at activate, not load. Inspect metadata
        // read-only first, including when the user's default is read/write.
        guard let made = Self.makeBackend(resource, allowWrite: false, out: &e) else {
            let error = posixError(e)
            DiagnosticRecorder.shared.record(.load, .failed, fields: fields, error: error)
            finishLoad(nil, generation: id, error: error)
            debugLog("loadResource makeBackend failed errno=\(e)")
            replyHandler(nil, error)
            return
        }
        do {
            // ntfs3gVolume takes ownership of the backend; on failure its init frees
            // the backend and runs cleanup itself.
            let vol = try ntfs3gVolume(backend: made,
                                       activationBackend: { activationOptions, currentReadOnly in
                                           let explicitOptions = options + activationOptions
                                           let readOnly = Self.requestsReadOnly(explicitOptions) ? true
                                               : Self.requestsReadWrite(explicitOptions) ? false : decision.readOnly
                                           DiagnosticRecorder.shared.record(.activate, .observed,
                                               fields: diagnosticContext.merging([
                                                   .requestedReadOnly: String(readOnly),
                                                   .source: Self.requestsReadOnly(explicitOptions) ? "mount-option-ro"
                                                       : Self.requestsReadWrite(explicitOptions) ? "mount-option-rw" : decision.source
                                               ]) { _, new in new })
                                           guard readOnly != currentReadOnly else { return nil }
                                           var error: Int32 = 0
                                           guard let backend = Self.makeBackend(resource, allowWrite: !readOnly, out: &error) else {
                                               throw posixError(error)
                                           }
                                           return backend
                                       },
                                       onContainerStatusChange: { [weak self] status in
                                           self?.updateContainerStatus(status, generation: id)
                                       })
            guard !resource.isRevoked else {
                // The resource went away while synchronous mount was running.
                // Keep the load reservation until its unpublished volume is freed.
                Task { [self] in
                    await vol.teardown()
                    let error = posixError(ENXIO)
                    finishLoad(nil, generation: id, error: error)
                    replyHandler(nil, error)
                }
                return
            }
            vol.diagnosticContext = diagnosticContext
            // Load-time preferences are not necessarily the activation request.
            vol.diagnosticContext.removeValue(forKey: .requestedReadOnly)
            vol.diagnosticContext.removeValue(forKey: .source)
            DiagnosticRecorder.shared.record(.load, .succeeded,
                fields: diagnosticContext.merging([.effectiveReadOnly: "true"]) { _, new in new })
            finishLoad(vol, generation: id, error: nil)
            debugLog("loadResource success name=\(vol.name.string ?? "") uuid=\(vol.volumeID.uuid.uuidString) initialReadOnly=true defaultReadOnly=\(decision.readOnly) decisionSource=\(decision.source) isImage=\(decision.isImage) key=\(decision.key ?? "none") storedPreference=\(String(describing: decision.storedPreference))")
            replyHandler(vol, nil)
        } catch {
            DiagnosticRecorder.shared.record(.load, .failed, fields: diagnosticContext, error: error)
            finishLoad(nil, generation: id, error: error)
            debugLog("loadResource failed error=\(error)")
            replyHandler(nil, error)
        }
    }

    func unloadResource(resource: FSResource, options: FSTaskOptions) async throws {
        try await unloadResource(resource: resource)
    }

    func unloadResource(resource: FSResource) async throws {
        DiagnosticRecorder.shared.record(.unload, .observed, fields: Self.diagnosticFields(resource))
        debugLog("unloadResource resource=\(resourceTypeDescription(resource))")
        let expected = lifecycleLock.withLock { generation }
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            // Runs after the load reply returns, even if unload arrives while
            // mount is still doing I/O. It suspends its caller instead of waiting
            // on the resource thread for the volume's own I/O queue.
            resourceQueue.async(execute: DispatchWorkItem { [self] in
                do {
                    let retiring = try lifecycleLock.withLock {
                        guard generation == expected, !loading, !unloading else { throw posixError(EBUSY) }
                        unloading = true
                        return volume
                    }
                    Task { [self] in
                        let result = await retiring?.teardown() ?? 0
                        self.lifecycleLock.withLock {
                            self.volume = nil
                            self.generation = nil
                            self.unloading = false
                            self.containerStatus = .notReady(status: posixError(result == 0 ? EAGAIN : -result))
                        }
                        if result != 0 { continuation.resume(throwing: posixError(-result)) }
                        else { continuation.resume() }
                    }
                } catch { continuation.resume(throwing: error) }
            })
        }
    }

    // MARK: backend construction

    /// Build an I/O backend for either a block device or an image file
    /// (`FSPathURLResource`, macOS 26+). `allowWrite` gates write access at the lowest
    /// level: probe/load pass false, activation passes the resolved write policy. The
    /// backend is opened writable only when the operation allows it AND the resource itself
    /// is writable — so a probe never holds a writable handle, and a read-only mount can't
    /// write to the underlying file/device even if the media is writable. Returns nil if the
    /// resource type is unsupported or the backend couldn't be opened (`err` set).
    private static func makeBackend(_ resource: FSResource, allowWrite: Bool, out err: inout Int32) -> NTFSBackend? {
        if let block = resource as? FSBlockDeviceResource {
            guard let b = nfsk_backend_from_block(Unmanaged.passUnretained(block).toOpaque(), allowWrite ? 1 : 0) else {
                err = ENOMEM; return nil
            }
            return NTFSBackend(backend: b, retain: block, cleanup: {}, writable: allowWrite && block.isWritable)
        }
        if #available(macOS 26.0, *), let pathRes = resource as? FSPathURLResource {
            let url = pathRes.url
            let writable = allowWrite && pathRes.isWritable   // O_RDONLY unless writing is allowed
            let access = url.startAccessingSecurityScopedResource()
            var e: Int32 = 0
            let b = url.path.withCString { nfsk_backend_from_file($0, writable ? 1 : 0, &e) }
            guard let b else {
                if access { url.stopAccessingSecurityScopedResource() }
                err = (e != 0 ? e : EIO); return nil
            }
            return NTFSBackend(backend: b, retain: pathRes,
                           cleanup: { if access { url.stopAccessingSecurityScopedResource() } },
                           writable: writable)
        }
        err = EINVAL
        return nil
    }

    private func resourceTypeDescription(_ resource: FSResource) -> String {
        if let block = resource as? FSBlockDeviceResource {
            return "block(writable=\(block.isWritable))"
        }
        if #available(macOS 26.0, *), let path = resource as? FSPathURLResource {
            return "path(url=\(path.url.path), writable=\(path.isWritable))"
        }
        return String(describing: type(of: resource))
    }

    private func debugLog(_ message: String) {
        NSLog("[xntfs] \(message)")
    }

    // MARK: maintenance (required for block-device unary file systems)

    enum CheckMode {
        case quick, verify, repair

        init(options: [String]) throws {
            var flags = Set<Character>()
            for option in options {
                guard option.hasPrefix("-"), option.count > 1 else { throw posixError(EINVAL) }
                for flag in option.dropFirst() {
                    guard "nqy".contains(flag) else { throw posixError(EINVAL) }
                    flags.insert(flag)
                }
            }
            guard !(flags.contains("y") && (flags.contains("n") || flags.contains("q"))) else {
                throw posixError(EINVAL)
            }
            self = flags.contains("y") ? .repair : flags.contains("q") ? .quick : .verify
        }
    }

    func startCheck(task: FSTask, options: FSTaskOptions) throws -> Progress {
        let mode = try CheckMode(options: options.taskOptions)
        guard mode == .quick else {
            let message = mode == .repair
                ? "xntfs does not repair NTFS volumes. Use Windows disk checking; no changes were made."
                : "xntfs supports mount preflight (-q), not full filesystem verification. No changes were made."
            task.logMessage(message)
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(ENOTSUP),
                          userInfo: [NSLocalizedDescriptionKey: message])
        }
        let volume = try lifecycleLock.withLock {
            guard !loading, !unloading, let volume else { throw posixError(ENXIO) }
            return volume
        }
        let progress = Progress(totalUnitCount: 1)
        let work = DispatchGroup()
        work.enter()
        if #available(macOS 26.0, *) {
            task.cancellationHandler = {
                progress.cancel()
                work.wait()
                return nil
            }
        }
        debugLog("startCheck options=\(options.taskOptions)")
        Task {
            defer { work.leave() }
            var result: Error?
            do {
                guard !progress.isCancelled else { throw posixError(ECANCELED) }
                task.logMessage("Checking NTFS mount prerequisites read-only; this is not a full filesystem scan.")
                try await volume.quickCheck()
                guard !progress.isCancelled else { throw posixError(ECANCELED) }
                task.logMessage("NTFS mount preflight passed. No repairs or disk writes were performed.")
            } catch {
                result = error
                task.logMessage(error.localizedDescription)
            }
            progress.completedUnitCount = 1
            task.didComplete(error: result)
        }
        return progress
    }

    func startFormat(task: FSTask, options: FSTaskOptions) throws -> Progress {
        throw posixError(ENOTSUP)
    }
}
