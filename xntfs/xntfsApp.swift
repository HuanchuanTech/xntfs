//
//  xntfsApp.swift
//  NTFS for macOS — reads/writes NTFS volumes via ntfs-3g + FSKit.
//

import AppKit
import SwiftUI

@main
struct xntfsApp: App {
    @Environment(\.openWindow) private var openWindow
    @State private var model = AppModel()
    @State private var review = ReviewPrompt()

    var body: some Scene {
        WindowGroup {
            ContentView(review: review)
                .environment(model)
                .task {
                    review.start()
                    model.start()
                }
                .frame(minWidth: 720, minHeight: 460)
        }
        .windowResizability(.contentMinSize)
        .commands {
            CommandGroup(replacing: .appInfo) {
                Button("About xntfs") {
                    AboutPanel.show()
                }
            }
            CommandGroup(replacing: .help) {
                Button("Report a Problem...") { openWindow(id: "problem-report") }
                Button("Rate xntfs") {
                    let url = URL(string: "https://apps.apple.com/app/id6782636021?action=write-review")!
                    if NSWorkspace.shared.open(url) { review.markRequested() }
                }
                Divider()
                Link("GitHub", destination: URL(string: "https://github.com/HuanchuanTech/xntfs")!)
                Link("GitHub Issues", destination: URL(string: "https://github.com/HuanchuanTech/xntfs/issues")!)
            }
        }

        Window("Report a Problem", id: "problem-report") {
            ProblemReportView().environment(model)
        }
        .windowResizability(.contentMinSize)

        Settings {
            SettingsView()
                .environment(model)
        }
    }
}
