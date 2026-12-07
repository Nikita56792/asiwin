import SwiftUI
import AppKit
import AsiWinInstallerCore

final class AsiWinAppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApplication.shared.setActivationPolicy(.regular)
        NSApplication.shared.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }
}

@main
struct AsiWinInstallerApp: App {
    @NSApplicationDelegateAdaptor(AsiWinAppDelegate.self) private var appDelegate
    @StateObject private var controller = InstallerController()

    var body: some Scene {
        WindowGroup("AsiWin Installer") {
            MainWindowView(controller: controller)
                .frame(minWidth: 840, idealWidth: 900, minHeight: 580, idealHeight: 640)
        }
        .windowStyle(.hiddenTitleBar)
        .defaultSize(width: 900, height: 640)
    }
}
