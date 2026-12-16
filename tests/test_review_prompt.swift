import Foundation

@main
@MainActor
struct ReviewPromptTests {
    static func main() async {
        let localID = "xntfs.review.local." + UUID().uuidString
        let sharedID = "xntfs.review.group." + UUID().uuidString
        let local = UserDefaults(suiteName: localID)!
        let shared = UserDefaults(suiteName: sharedID)!
        defer {
            local.removePersistentDomain(forName: localID)
            shared.removePersistentDomain(forName: sharedID)
        }
        func launch() -> ReviewPrompt {
            let prompt = ReviewPrompt(local: local, shared: shared)
            prompt.start()
            return prompt
        }

        let first = launch()
        first.start()
        first.recordMount()
        precondition(!first.isEligible, "A second window is not a second launch")
        let second = launch()
        precondition(second.isEligible, "A past mount still counts after ejecting the disk")

        var requests = 0
        func request() { requests += 1 }
        var checks = 0
        await second.requestIfReady(after: .zero, isReady: {
            checks += 1
            return checks == 1
        }, request: request)
        precondition(checks == 2 && requests == 0 && second.isEligible, "Recheck before presenting")
        let cancelled = Task {
            await second.requestIfReady(isReady: { true }, request: request)
        }
        cancelled.cancel()
        await cancelled.value
        precondition(requests == 0 && second.isEligible, "Cancellation must not consume the request")
        let windows = (0..<2).map { _ in
            Task { await second.requestIfReady(after: .milliseconds(10), isReady: { true }, request: request) }
        }
        for window in windows { await window.value }
        precondition(requests == 1 && !launch().isEligible, "Share a single request across windows and launches")

        local.removePersistentDomain(forName: localID)
        shared.removePersistentDomain(forName: sharedID)
        _ = launch()
        let unused = launch()
        await unused.requestIfReady(after: .zero, isReady: { true }, request: request)
        precondition(!unused.isEligible && requests == 1, "Repeated launches alone do not qualify")
        unused.recordMount()
        precondition(unused.isEligible, "First successful mount on a later launch")
        unused.markRequested()
        precondition(!launch().isEligible, "A manual rating visit suppresses automatic requests")

        local.removePersistentDomain(forName: localID)
        shared.removePersistentDomain(forName: sharedID)
        _ = launch()
        let background = launch()
        precondition(!background.isEligible)
        // Simulate the extension completing an automatic mount while the host is closed.
        UserDefaults(suiteName: sharedID)!.set(true, forKey: "hasMountedXntfsVolume")
        background.refreshMountHistory()
        precondition(background.isEligible, "A mount while the host was inactive must count")
        precondition(launch().isEligible, "An offline auto-mount must count")

        let model = AppModel(monitor: nil, settings: AppSettings(defaults: shared))
        let mounted = MountState.mounted(URL(fileURLWithPath: "/Volumes/Fixture"))
        var disk = NTFSDevice(id: "disk99s1", volumeName: "", sizeBytes: 0, kind: .removable,
                              contentHint: "Windows_NTFS", isRemovable: true, devicePath: "/dev/disk99s1")
        for state in [MountState.unmounted, .mounting, .unmounting, .failed("error")] {
            disk.state = state
            disk.mountedFileSystemType = "xntfs"
            model.receiveDevices([disk])
            precondition(!model.hasMountedXntfsVolume, "A stale file system type cannot prove a mount")
            precondition(model.isIdleForReview == (state == .unmounted))
            model.receiveDevices([])
        }
        disk.state = mounted
        disk.readOnly = true
        for driver in ["ntfs", "other", nil, "xntfs"] {
            disk.mountedFileSystemType = driver
            model.receiveDevices([disk])
            precondition(model.hasMountedXntfsVolume == (driver == "xntfs"))
        }
        model.lastError = "failed"
        precondition(!model.isIdleForReview)
        print("PASS review prompts: launches, mounts, cancellation, multiple windows, manual rating and persistence")
    }
}
