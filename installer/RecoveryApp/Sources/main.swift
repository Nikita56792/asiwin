// main.swift - CLI argument handling and pure AppKit application entrypoint for AsiWin Recovery.
// SPDX-License-Identifier: MIT

import AppKit
import Darwin
import Foundation

private enum LaunchTrace {
    static func mark(_ milestone: String) {
        let ts = String(format: "%.3f", Date().timeIntervalSince1970)
        let line = "\(ts) pid=\(getpid()) ppid=\(getppid()) \(milestone)\n"
        let bytes = Array(line.utf8)
        let fd = Darwin.open(
            "/tmp/asiwin-recovery-startup.log",
            O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_NONBLOCK,
            0o600
        )
        guard fd >= 0 else { return }
        defer { Darwin.close(fd) }
        bytes.withUnsafeBytes { raw in
            if let base = raw.baseAddress {
                _ = Darwin.write(fd, base, raw.count)
            }
        }
    }
}

private final class AppDelegate: NSObject, NSApplicationDelegate {
    private let options: LaunchOptions
    private var windowController: MainWindowController?

    init(options: LaunchOptions) {
        self.options = options
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        LaunchTrace.mark("delegate.didFinishLaunching")
        installMainMenu()
        let wc = MainWindowController(options: options)
        self.windowController = wc
        wc.showWindow(nil)
        wc.window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        LaunchTrace.mark("window.orderedFront")
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    private func installMainMenu() {
        let mainMenu = NSMenu()

        func addSubmenu(_ title: String) -> NSMenu {
            let item = NSMenuItem(title: title, action: nil, keyEquivalent: "")
            let sub = NSMenu(title: title)
            item.submenu = sub
            mainMenu.addItem(item)
            return sub
        }

        let appMenu = addSubmenu("AsiWin Recovery")
        appMenu.addItem(
            withTitle: "About AsiWin Recovery",
            action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)),
            keyEquivalent: ""
        )
        appMenu.addItem(.separator())
        appMenu.addItem(
            withTitle: "Quit AsiWin Recovery",
            action: #selector(NSApplication.terminate(_:)),
            keyEquivalent: "q"
        )

        let editMenu = addSubmenu("Edit")
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")

        let utilMenu = addSubmenu("Utilities")
        let termItem = utilMenu.addItem(
            withTitle: "Terminal",
            action: #selector(openTerminalFromMenu(_:)),
            keyEquivalent: "t"
        )
        termItem.keyEquivalentModifierMask = [.command, .option]
        termItem.target = self

        let winMenu = addSubmenu("Window")
        winMenu.addItem(
            withTitle: "Bring All to Front",
            action: #selector(NSApplication.arrangeInFront(_:)),
            keyEquivalent: ""
        )
        NSApp.windowsMenu = winMenu
        NSApp.mainMenu = mainMenu
    }

    @objc private func openTerminalFromMenu(_ sender: Any?) {
        RecoveryActions.openTerminal { _ in }
    }
}

private func printHelp() {
    let text = """
    AsiWin Recovery 1.0 (org.asiwin.recovery)
    Native macOS AppKit 1TR RecoveryOS GUI for Apple Silicon AsiWin / Windows 11 enrollment.

    USAGE:
      AsiWinRecovery [OPTIONS]

    OPTIONS:
      -h, --help                         Show this help message and exit.
      --preview                          Launch GUI in safe preview/simulation mode (no disk writes).
      --check-config [path]              Validate install-config.json and payload SHA-256, then exit.
      --volume <path>                    Override target volume path (used with --check-config / --preview).
      --expand-macho <in> <out>          Run pure-Swift sparse Mach-O __TEXT_EXEC expansion and exit.
      --slot-mib <MiB>                   Stage 1 slot size in MiB for --expand-macho (default: 16).
      --window-mib <MiB>                 Execute window size in MiB for --expand-macho (default: 128).

    RECOVERYOS AUTO-LAUNCH:
      Place "AsiWin Recovery.app" on the target APFS System volume with .IAPhysicalMedia pointing to
      "AsiWin Recovery.app" and config at "<volume>/AsiWinRecovery/install-config.json".
    """
    print(text)
}

private func runCheckConfigCLI(_ options: LaunchOptions) -> Int32 {
    do {
        let report = try RecoveryActions.checkConfig(
            configPath: options.checkConfigPath,
            volumeOverridePath: options.volumeOverridePath
        )
        print("AsiWin Recovery Config Check: VALID")
        print("  configPath      : \(report.configURL.path)")
        print("  volumeRoot      : \(report.volumeURL.path)")
        print("  volumeName      : \(report.config.volumeName)")
        print("  systemUUID      : \(report.config.normalizedSystemUUID)")
        print("  groupUUID       : \(report.config.normalizedGroupUUID)")
        print("  protectedGroup  : \(report.config.normalizedProtectedMacOSGroupUUID.isEmpty ? "(none)" : report.config.normalizedProtectedMacOSGroupUUID)")
        print("  espUUID         : \(report.config.normalizedEspUUID.isEmpty ? "(none)" : report.config.normalizedEspUUID)")
        print("  bootMode        : \(report.config.bootMode.rawValue)")
        print("  stage1SlotMiB   : \(report.config.resolvedStage1SlotMiB)")
        print("  executeWindowMiB: \(report.config.resolvedExecuteWindowMiB)")
        print("  ownerShortName  : \(report.detectedAdminShortName ?? "(not detected)")")
        print("  stage1Path      : \(report.stage1URL.path) (exists=\(report.stage1Exists))")
        if let actual = report.stage1Sha256Actual, let ok = report.stage1Sha256Matches {
            print("  stage1Sha256    : \(actual) (match=\(ok))")
            if !ok {
                fputs("ERROR: stage1Sha256 mismatch!\n", stderr)
                return 2
            }
        }
        if let expURL = report.expandedURL {
            print("  expandedPath    : \(expURL.path) (exists=\(report.expandedExists))")
            if let actual = report.expandedSha256Actual {
                let matchStr = report.expandedSha256Matches.map(String.init) ?? "unchecked"
                print("  expandedSha256  : \(actual) (match=\(matchStr))")
                if report.expandedSha256Matches == false {
                    fputs("ERROR: stage1ExpandedSha256 mismatch!\n", stderr)
                    return 3
                }
            }
        }
        return 0
    } catch {
        fputs("AsiWin Recovery Config Check: FAILED\n\(error.localizedDescription)\n", stderr)
        return 1
    }
}

private func runExpandMachOCLI(_ options: LaunchOptions) -> Int32 {
    guard let inputPath = options.expandMachOInput, let outputPath = options.expandMachOOutput else {
        return 1
    }
    do {
        let report = try MachOExpander.expandSparse(
            inputURL: URL(fileURLWithPath: inputPath),
            outputURL: URL(fileURLWithPath: outputPath),
            stage1SlotMiB: options.expandSlotMiB,
            executeWindowMiB: options.expandWindowMiB
        )
        print("AsiWin Mach-O Sparse Expansion: OK")
        print("  input               : \(report.inputPath)")
        print("  output              : \(report.outputPath)")
        print("  old __TEXT_EXEC     : vm=\(report.oldTextExecVmSize) file=\(report.oldTextExecFileSize)")
        print("  new __TEXT_EXEC     : \(report.newTextExecSize)")
        print("  deltaFileBytes      : \(report.deltaFileBytes)")
        print("  outputLogicalBytes  : \(report.outputLogicalBytes)")
        print("  outputPhysicalBytes : \(report.outputPhysicalBytes)")
        print("  wasAlreadyExpanded  : \(report.wasAlreadyExpanded)")
        return 0
    } catch {
        fputs("AsiWin Mach-O Sparse Expansion: FAILED\n\(error.localizedDescription)\n", stderr)
        return 1
    }
}

// MARK: - Main Entrypoint

LaunchTrace.mark("entry.start argc=\(CommandLine.arguments.count) argv=\(CommandLine.arguments.dropFirst().joined(separator: " "))")

let (options, parseError) = LaunchOptions.parseArguments(CommandLine.arguments)
if let parseError {
    LaunchTrace.mark("entry.cliError=\(parseError)")
    fputs("Error: \(parseError)\nUse --help for usage.\n", stderr)
    exit(64)
}

if options.showHelp {
    printHelp()
    exit(0)
}

if options.expandMachOInput != nil {
    exit(runExpandMachOCLI(options))
}

if options.checkConfigRequested {
    exit(runCheckConfigCLI(options))
}

LaunchTrace.mark("entry.beforeNSApplication")
private let app = NSApplication.shared
private let delegate = AppDelegate(options: options)
app.delegate = delegate
app.setActivationPolicy(.regular)
LaunchTrace.mark("entry.beforeRun")
app.run()
