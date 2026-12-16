//
//  ContentView.swift
//  Devices and attached images come from Disk Arbitration. Direct image mounts on
//  macOS 27 come from the mount table because they have no BSD device.
//

import AppKit
import StoreKit
import SwiftUI
import UniformTypeIdentifiers

struct ContentView: View {
    let review: ReviewPrompt
    @Environment(AppModel.self) private var model
    @Environment(\.scenePhase) private var scenePhase
    @Environment(\.appearsActive) private var appearsActive
    @Environment(\.requestReview) private var requestReview
    @State private var extStatus = ExtensionStatus()
    @State private var selection: NTFSDevice.ID?
    @State private var showDiagnostics = false
    @State private var showError = false
    @State private var showAddImage = false
    @State private var pendingImage: PendingImage?
    @AppStorage("legacyExtensionGuidanceDismissed") private var legacyGuidanceDismissed = false

    private var readyForReview: Bool {
        review.isEligible && scenePhase == .active && appearsActive &&
        model.isIdleForReview && !showDiagnostics && !showError && !showAddImage && pendingImage == nil &&
        (extStatus.state == .enabled || extStatus.state == .bundled) && extStatus.queryError == nil
    }

    var body: some View {
        VStack(spacing: 0) {
            if extStatus.state == .disabled || extStatus.state == .notInstalled {
                ExtensionBanner(status: extStatus, onDiagnostics: { showDiagnostics = true })
            } else if extStatus.state.shouldShowLegacyGuidance(
                dismissed: legacyGuidanceDismissed, hasMountedVolume: model.hasMountedXntfsVolume
            ) {
                LegacyExtensionGuidance(
                    onDiagnostics: { showDiagnostics = true },
                    onDismiss: { legacyGuidanceDismissed = true }
                )
            }
            mainContent
        }
        .task { await extStatus.refresh() }
        .onChange(of: model.hasMountedXntfsVolume, initial: true) { _, mounted in
            if mounted { review.recordMount() }
            // Remember completed setup, without claiming the current switch state is known.
            if ExtensionStatus.needsLegacyCompatibility && mounted {
                legacyGuidanceDismissed = true
            }
        }
        .task(id: readyForReview) {
            guard readyForReview else { return }
            await review.requestIfReady {
                guard readyForReview, NSApp.isActive, NSApp.modalWindow == nil,
                      let window = NSApp.keyWindow, window.isMainWindow else { return false }
                return window.isVisible && !window.isMiniaturized && window.attachedSheet == nil && window.sheetParent == nil
            } request: {
                requestReview()
            }
        }
        .onReceive(NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.didMountNotification)) { _ in
            model.refreshDevices()
        }
        .onReceive(NSWorkspace.shared.notificationCenter.publisher(for: NSWorkspace.didUnmountNotification)) { _ in
            model.refreshDevices()
        }
        .onChange(of: scenePhase) { _, phase in
            if phase == .active {
                review.refreshMountHistory()
                model.refreshDevices()
                Task { await extStatus.refresh() }
            }
        }
    }

    private var physicalDevices: [NTFSDevice] { model.devices.filter { $0.kind != .diskImage } }
    private var imageDevices: [NTFSDevice] { model.devices.filter { $0.kind == .diskImage } }

    private var selectedDevice: NTFSDevice? {
        guard let id = selection else { return nil }
        return model.devices.first { $0.id == id }
    }

    private var mainContent: some View {
        NavigationSplitView {
            List(selection: $selection) {
                Section("Devices") {
                    ForEach(physicalDevices) { device in
                        DeviceRow(device: device, isSelected: selection == device.id).tag(device.id)
                    }
                }
                Section("Disk Images") {
                    ForEach(imageDevices) { device in
                        DeviceRow(device: device, isSelected: selection == device.id).tag(device.id)
                    }
                    ForEach(model.mountedImages) { image in
                        HStack(spacing: 10) {
                            Image(systemName: "opticaldiscdrive.fill").font(.title2)
                            VStack(alignment: .leading, spacing: 2) {
                                Text(image.name)
                                Text(image.readOnly ? LocalizedStringKey("Mounted · read-only") : "Mounted")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                            Spacer()
                            Text("xntfs").font(.caption2).fontWeight(.semibold)
                        }
                        .padding(.vertical, 2)
                        .tag(image.id)
                    }
                }
            }
            .navigationSplitViewColumnWidth(min: 240, ideal: 280)
            .overlay {
                if model.devices.isEmpty && model.mountedImages.isEmpty {
                    ContentUnavailableView("No NTFS volumes",
                                           systemImage: "externaldrive.badge.questionmark",
                                           description: Text(emptyDescription))
                }
            }
        } detail: {
            if let device = selectedDevice {
                DeviceDetailView(device: device)
            } else if let image = model.mountedImages.first(where: { $0.id == selection }) {
                ImageDetailView(image: image)
            } else {
                ContentUnavailableView("Select a volume", systemImage: "externaldrive")
            }
        }
        .toolbar {
            if #available(macOS 27.0, *) {
                ToolbarItem(placement: .primaryAction) {
                    Button { showAddImage = true } label: {
                        Label("Add Disk Image…", systemImage: "plus")
                    }
                    .help("Add Disk Image…")
                    .disabled(model.mountingImage)
                }
            }
            ToolbarItem(placement: .primaryAction) {
                Button { DiskUtility.open() } label: {
                    Label("Open Disk Utility", systemImage: "externaldrive")
                }
            }
            ToolbarItem(placement: .primaryAction) {
                Button { showDiagnostics = true } label: {
                    Label("Diagnostics…", systemImage: "stethoscope")
                }
            }
        }
        .fileImporter(isPresented: $showAddImage, allowedContentTypes: [.diskImage, .data]) { result in
            switch result {
            case .success(let url): pendingImage = PendingImage(url: url)
            case .failure(let error): model.lastError = ImageMountService.diagnosticMessage(error)
            }
        }
        .sheet(item: $pendingImage) { image in
            ImageMountSheet(source: image.url) { url in
                selection = "image:" + url.path
            }
        }
        .sheet(isPresented: $showDiagnostics) {
            DiagnosticsView(status: extStatus)
        }
        .onChange(of: model.lastError) { _, newValue in showError = (newValue != nil) }
        .alert("Operation failed", isPresented: $showError) {
            Button("OK") { model.clearError() }
        } message: {
            Text(model.lastError ?? "")
        }
    }

    private var emptyDescription: LocalizedStringKey {
        if #available(macOS 27.0, *) { return "Plug in an NTFS drive, or add a disk image." }
        return "Plug in an NTFS drive, or attach a disk image in Disk Utility."
    }

}

struct ExtensionBanner: View {
    let status: ExtensionStatus
    var onDiagnostics: () -> Void

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: "exclamationmark.triangle.fill")
                .foregroundStyle(.orange)
                .font(.title3)
            VStack(alignment: .leading, spacing: 2) {
                Text(title).font(.callout).fontWeight(.semibold)
                ExtensionEnablementInstructions()
                Text("Can't enable it? Open Diagnostics to troubleshoot.")
                    .font(.caption).foregroundStyle(.secondary)
            }
            Spacer(minLength: 8)
            Button("Diagnostics…") { onDiagnostics() }
            Button("Open Settings…") { ExtensionStatus.openSettings() }
                .buttonStyle(.borderedProminent)
            Button {
                Task { await status.refresh() }
            } label: {
                Image(systemName: "arrow.clockwise")
            }
            .buttonStyle(.borderless)
            .help("Re-check")
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .background(Color.orange.opacity(0.12))
        .overlay(alignment: .bottom) { Divider() }
    }

    private var title: LocalizedStringKey {
        status.state == .notInstalled ? "NTFS extension not installed" : "NTFS extension not enabled"
    }
}

struct DeviceRow: View {
    let device: NTFSDevice
    var isSelected: Bool = false

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: icon)
                .font(.title2)
                .foregroundStyle(iconColor)
            VStack(alignment: .leading, spacing: 2) {
                Text(device.displayName).font(.body).lineLimit(1)
                    .foregroundStyle(isSelected ? Color.white : .primary)
                Text(device.sizeBytes.humanSize)
                    .font(.caption)
                    .foregroundStyle(isSelected ? Color.white.opacity(0.8) : .secondary)
                Text(statusText)
                    .font(.caption)
                    .foregroundStyle(statusColor)
                    .lineLimit(nil)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Spacer()
            if device.state.isMounted {
                HStack(spacing: 3) {
                    if device.needsXntfsMountGuidance {
                        Image(systemName: "exclamationmark.triangle.fill")
                    }
                    Text(device.mountDriver.label)
                }
                    .font(.caption2).fontWeight(.semibold)
                    .padding(.horizontal, 6).padding(.vertical, 2)
                    .background(badgeColor.opacity(0.18))
                    .foregroundStyle(badgeColor)
                    .clipShape(Capsule())
                    .fixedSize()
            }
        }
        .padding(.vertical, 2)
    }

    // When the row is selected the List paints an accent background, so accent-colored
    // content (the icon, the badge) blends in and vanishes — use white instead.
    private var iconColor: Color {
        if isSelected { return .white }
        return device.state.isMounted ? .accentColor : .secondary
    }
    private var badgeColor: Color {
        if isSelected { return .white }
        if device.needsXntfsMountGuidance { return .orange }
        return device.mountedByXntfs ? .accentColor : .secondary
    }
    private var statusColor: Color {
        if isSelected { return .white }
        return device.needsXntfsMountGuidance ? .orange : .secondary
    }

    private var icon: String {
        switch device.kind {
        case .diskImage: return "opticaldiscdrive.fill"
        case .removable: return "externaldrive.fill"
        case .fixed: return "internaldrive.fill"
        }
    }

    private var statusText: LocalizedStringKey {
        switch device.state {
        case .unmounted: return "Not mounted"
        case .mounting: return "Mounting…"
        case .mounted:
            if device.mountDriver == .unknown { return "Mounted" }
            return device.readOnly ? "Read-only" : "Read/write"
        case .unmounting: return "Ejecting…"
        case .failed: return "Failed"
        }
    }
}

private extension MountDriver {
    var label: LocalizedStringKey {
        switch self {
        case .xntfs: return "xntfs"
        case .system: return "System"
        case .other: return "Other"
        case .unknown: return "Unknown"
        }
    }
}

struct SystemMountGuidance: View {
    let device: NTFSDevice
    var needsLegacyCompatibility = ExtensionStatus.needsLegacyCompatibility
    var onLegacyMount: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Label("This volume is not using xntfs", systemImage: "exclamationmark.triangle.fill")
                .font(.headline)
                .foregroundStyle(.orange)
            Text("macOS has mounted this volume read-only. Enabling xntfs does not change an existing mount.")
            if needsLegacyCompatibility {
                Text("Enable ntfs3g, then choose Mount with xntfs. Reconnecting alone does not switch drivers on macOS 15.")
                Button(action: onLegacyMount) {
                    Label("Mount with xntfs…", systemImage: "externaldrive.badge.plus")
                }
            } else {
                if device.kind == .removable {
                    Text("After enabling ntfs3g, safely eject and reconnect the drive, or unmount and mount this volume in Disk Utility.")
                } else {
                    Text("After enabling ntfs3g, unmount this volume in Disk Utility, then mount it again.")
                }
                Button { DiskUtility.open() } label: {
                    Label("Open Disk Utility", systemImage: "externaldrive")
                }
            }
            if !device.mediaWritable {
                Text("The underlying media is read-only. Switching to xntfs alone cannot make it writable.")
                    .foregroundStyle(.secondary)
            }
        }
        .fixedSize(horizontal: false, vertical: true)
    }
}

struct DeviceDetailView: View {
    @Environment(AppModel.self) private var model
    let device: NTFSDevice
    @State private var showMountSheet = false
    @State private var showLegacyMountSheet = false

    var body: some View {
        Form {
            if device.needsXntfsMountGuidance {
                Section {
                    SystemMountGuidance(device: device) { showLegacyMountSheet = true }
                }
            }
            Section("Volume") {
                LabeledContent("Name", value: device.displayName)
                LabeledContent("BSD device", value: device.devicePath)
                LabeledContent("Capacity", value: device.sizeBytes.humanSize)
                LabeledContent("Format", value: "NTFS")
                if case .mounted(let url) = device.state {
                    LabeledContent("Mounted at", value: url.path)
                    LabeledContent("Driver") {
                        HStack {
                            Text(device.mountDriver.label)
                            if case .other(let name) = device.mountDriver {
                                Text(verbatim: "(\(name))").foregroundStyle(.secondary)
                            }
                        }
                    }
                    LabeledContent("Access") {
                        if device.mountDriver == .unknown {
                            Text("Unknown")
                        } else {
                            Text(device.readOnly ? LocalizedStringKey("Read-only") : "Read/write")
                        }
                    }
                }
            }

            Section {
                if ExtensionStatus.needsLegacyCompatibility && !device.needsXntfsMountGuidance {
                    Button { showLegacyMountSheet = true } label: {
                        Label("Mount with xntfs…", systemImage: "externaldrive.badge.plus")
                    }
                    .disabled(device.state == .mounting || device.state == .unmounting)
                    Text("macOS 15 uses Apple's NTFS driver by default. Mount with xntfs requires a one-time command in Terminal, also for images attached in Disk Utility.")
                        .font(.caption).foregroundStyle(.secondary)
                }
                if device.state.isMounted {
                    Button {
                        Task { await model.unmount(device) }
                    } label: { Label("Eject", systemImage: "eject.fill") }

                    if let url = device.state.mountPoint, device.mountDriver != .unknown {
                        Button {
                            NSWorkspace.shared.activateFileViewerSelecting([url])
                        } label: { Label("Reveal in Finder", systemImage: "folder") }
                    }
                } else if !ExtensionStatus.needsLegacyCompatibility {
                    if #available(macOS 27.0, *) {
                        Button { showMountSheet = true } label: {
                            Label("Mount…", systemImage: "play.fill")
                        }
                        .disabled(device.state == .mounting || device.state == .unmounting)
                    } else {
                        Button {
                            DiskUtility.open()
                        } label: { Label("Mount in Disk Utility…", systemImage: "externaldrive") }
                        Text("Select this volume in Disk Utility and click Mount.")
                            .font(.caption).foregroundStyle(.secondary)
                    }
                }
            }

            if case .failed(let message) = device.state {
                Section { Text(message).foregroundStyle(.red) }
            }
        }
        .formStyle(.grouped)
        .navigationTitle(device.displayName)
        .sheet(isPresented: $showMountSheet) {
            MountSheet(device: device).environment(model)
        }
        .sheet(isPresented: $showLegacyMountSheet) {
            LegacyMountSheet(device: device).environment(model)
        }
    }
}
