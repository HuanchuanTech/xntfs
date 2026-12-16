import Foundation
import Observation

/// One instance for all main windows. Only the successful mount flag is
/// shared with the extension, which can mount disks without launching the app.
@MainActor
@Observable
final class ReviewPrompt {
    private enum Key {
        static let launched = "hasLaunchedForReview"
        static let mounted = "hasMountedXntfsVolume" // Shared with ntfs3gFileSystem.
        static let requested = "hasRequestedAppStoreReview"
    }

    private let local: UserDefaults
    private let shared: UserDefaults
    private var started = false
    private var returning = false
    private var mounted = false
    private var requested = false

    convenience init() {
        self.init(local: .standard, shared: UserDefaults(suiteName: AppSettings.appGroupID) ?? .standard)
    }

    init(local: UserDefaults, shared: UserDefaults) {
        self.local = local
        self.shared = shared
    }

    func start() {
        refreshMountHistory()
        guard !started else { return }
        started = true
        returning = local.bool(forKey: Key.launched)
        if !returning { local.set(true, forKey: Key.launched) }
        requested = local.bool(forKey: Key.requested)
    }

    func refreshMountHistory() {
        if !mounted { mounted = shared.bool(forKey: Key.mounted) }
    }

    func recordMount() {
        guard !mounted else { return }
        mounted = true
        shared.set(true, forKey: Key.mounted)
    }

    var isEligible: Bool { returning && mounted && !requested }

    // StoreKit doesn't report whether it displayed the prompt. Count the
    // attempt, including a voluntary visit via Help, across app updates.
    func markRequested() {
        requested = true
        local.set(true, forKey: Key.requested)
    }

    func requestIfReady(after delay: Duration = .seconds(5),
                        isReady: () -> Bool, request: () -> Void) async {
        guard isEligible, isReady() else { return }
        do { try await Task.sleep(for: delay) } catch { return }
        guard !Task.isCancelled, isEligible, isReady() else { return }
        // Claim the request on the main actor before another window can do so.
        markRequested()
        request()
    }
}
