// main.swift - CLI argument handling and pure AppKit application entrypoint for AsiWin Recovery.
// SPDX-License-Identifier: MIT

import AppKit
import Foundation

private final class AppDelegate: NSObject, NSApplicationDelegate {
    private let options: LaunchOptions
    private var windowController: MainWindowController?

    init(options: LaunchOptions) {
        self.options = options
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let wc = MainWindowController(options: options)
        self.windowController = wc
        wc.showWindow(nil)
        wc.window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }
}

private func parseArguments(_ args: [String]) -> (LaunchOptions, String?) {
    var opts = LaunchOptions()
    var i = 1
    while i < args.count {
        let arg = args[i]
        switch arg {
        case "-h", "--help":
            opts.showHelp = true
        case "--preview":
            opts.previewMode = true
        case "--check-config":
            opts.checkConfigRequested = true
            if i + 1 < args.count && !args[i + 1].hasPrefix("-") {
                i += 1
                opts.checkConfigPath = args[i]
            }
        case "--volume":
            guard i + 1 < args.count else { return (opts, "Missing path after --volume") }
            i += 1
            opts.volumeOverridePath = args[i]
        case "--expand-macho":
            guard i + 2 < args.count else { return (opts, "Usage: --expand-macho <input> <output>") }
            opts.expandMachOInput = args[i + 1]
            opts.expandMachOOutput = args[i + 2]
            i += 2
        case "--window-mib":
            guard i + 1 < args.count, let v = Int(args[i + 1]), v > 0 else {
                return (opts, "Invalid integer for --window-mib")
            }
            i += 1
            opts.expandWindowMiB = v
        case "--slot-mib":
            guard i + 1 < args.count, let v = Int(args[i + 1]), v > 0 else {
                return (opts, "Invalid integer for --slot-mib")
            }
            i += 1
            opts.expandSlotMiB = v
        default:
            // Ignore macOS LaunchServices arguments like -psn_0_12345 or -NSDocumentRevisionsDebugMode
            if arg.hasPrefix("-psn_") || arg.hasPrefix("-Apple") || arg.hasPrefix("-NS") {
                if arg != "-psn_" && !arg.hasPrefix("-psn_") && i + 1 < args.count && !args[i + 1].hasPrefix("-") {
                    i += 1
                }
            } else {
                return (opts, "Unknown argument: \(arg)")
            }
        }
        i += 1
    }
    return (opts, nil)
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

let (options, parseError) = parseArguments(CommandLine.arguments)
if let parseError {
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

private let app = NSApplication.shared
app.setActivationPolicy(.regular)
private let delegate = AppDelegate(options: options)
app.delegate = delegate
app.run()
