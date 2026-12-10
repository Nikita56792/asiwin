// PTYAndLaunchTests.swift - Unit & live controlling-PTY tests for AsiWin Recovery.
// SPDX-License-Identifier: MIT

import Darwin
import Foundation

private var failureCount = 0

private func expect(_ condition: @autoclosure () -> Bool, _ message: String, file: String = #file, line: Int = #line) {
    if !condition() {
        fputs("[FAIL] \(file):\(line): \(message)\n", stderr)
        failureCount += 1
    }
}

private func testPromptClassifiers() {
    // 1. Live macOS 26.6.2 kmutil confirmation prompt (NO trailing newline)
    let liveKmutilConfirm = """
    By setting a custom boot object, you will be putting your system into Permissive Security.

    Are you sure you want to do this? (enter y or n) 
    """.lowercased()
    expect(PTYProcessRunner.isConfirmationPrompt(liveKmutilConfirm), "Must match macOS 26.6.2 '(enter y or n) '")
    expect(!PTYProcessRunner.isUsernamePrompt(liveKmutilConfirm), "Confirmation must not match username")
    expect(!PTYProcessRunner.isPasswordPrompt(liveKmutilConfirm), "Confirmation must not match password")

    for confirm in [
        "are you sure you want to do this? (enter y or n)",
        "are you sure you want to do this? (enter y or n) ",
        "proceed? enter y or n ",
        "continue? (y or n) ",
        "are you sure you wish to continue? [y/n] ",
        "continue? (y/n)",
        "confirm (yes/no) ",
        "confirm [yes/no]",
        "are you sure? ",
    ] {
        expect(PTYProcessRunner.isConfirmationPrompt(confirm), "Confirmation should match: \(confirm)")
    }

    for userPrompt in [
        "username: ",
        "username:",
        "updating local machine policy...\nusername: ",
        "user name: ",
        "authorized user: ",
        "short name:",
        "enter username: ",
    ] {
        expect(PTYProcessRunner.isUsernamePrompt(userPrompt), "Username should match: \(userPrompt)")
        expect(!PTYProcessRunner.isPasswordPrompt(userPrompt), "Username must not match password: \(userPrompt)")
    }

    for passPrompt in [
        "password: ",
        "password:",
        "password for alice: ",
        "passphrase: ",
        "enter password for admin",
    ] {
        expect(PTYProcessRunner.isPasswordPrompt(passPrompt), "Password should match: \(passPrompt)")
        expect(!PTYProcessRunner.isUsernamePrompt(passPrompt), "Password must not match username: \(passPrompt)")
    }

    for nonPrompt in [
        "by setting a custom boot object, you will be putting your system into permissive security.",
        "found valid mach-o binary, deriving mach-o boot properties...",
        "compressing boot object payload...",
        "updating local machine policy...",
        "invalid password.",
        "authentication failed.",
    ] {
        expect(!PTYProcessRunner.isConfirmationPrompt(nonPrompt), "Non-prompt matched confirm: \(nonPrompt)")
        expect(!PTYProcessRunner.isUsernamePrompt(nonPrompt), "Non-prompt matched username: \(nonPrompt)")
        expect(!PTYProcessRunner.isPasswordPrompt(nonPrompt), "Non-prompt matched password: \(nonPrompt)")
    }

    print("[PASS] testPromptClassifiers")
}

private func testSimulatedMacOS2662KmutilPTY() {
    let mockScript = """
    import os, sys, termios, time

    sys.stdout.write("By setting a custom boot object, you will be putting your system into Permissive Security.\\n\\n")
    sys.stdout.write("Are you sure you want to do this? (enter y or n) ")
    sys.stdout.flush()

    ans = sys.stdin.readline().strip()
    if ans != "y":
        sys.stdout.write(f"\\nUNEXPECTED_CONFIRM={ans!r}\\n")
        sys.stdout.flush()
        sys.exit(10)

    for line in [
        "found valid Mach-O binary, deriving Mach-O boot properties...",
        "compressing boot object payload...",
        "wrapping boot object payload...",
        "going to change bootpolicy to permissive...",
        "updating local machine policy...",
    ]:
        sys.stdout.write(line + "\\n")
        sys.stdout.flush()

    sys.stdout.write("Username: ")
    sys.stdout.flush()
    user = sys.stdin.readline().strip()
    if user != "alice":
        sys.stdout.write(f"\\nUNEXPECTED_USER={user!r}\\n")
        sys.stdout.flush()
        sys.exit(11)

    sys.stdout.write("Password: ")
    sys.stdout.flush()

    # Simulate getpass()/readpassphrase() TCSAFLUSH disabling ECHO slightly after printing Password:
    fd = sys.stdin.fileno()
    old = termios.tcgetattr(fd)
    noecho = termios.tcgetattr(fd)
    noecho[3] = noecho[3] & ~termios.ECHO
    time.sleep(0.05)
    termios.tcsetattr(fd, termios.TCSAFLUSH, noecho)
    try:
        pw = sys.stdin.readline().strip()
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)

    if pw != "S3cr3t!Pass#26":
        sys.stdout.write("\\nAuthentication failed.\\n")
        sys.stdout.flush()
        sys.exit(12)

    sys.stdout.write("\\nSuccessfully configured custom boot object.\\n")
    sys.stdout.flush()
    sys.exit(0)
    """

    let secret = "S3cr3t!Pass#26"
    var loggedChunks: [String] = []
    do {
        let res = try PTYProcessRunner.runInteractivePTY(
            executable: "/usr/bin/python3",
            arguments: ["-u", "-c", mockScript],
            username: "alice",
            password: secret,
            maxPasswordPrompts: 2,
            timeoutSeconds: 15,
            onLogChunk: { chunk in loggedChunks.append(chunk) }
        )
        expect(res.succeeded, "Simulated 26.6.2 kmutil must exit 0, got exit=\(res.exitCode) out=\(res.combinedOutput)")
        expect(res.combinedOutput.contains("Successfully configured custom boot object."), "Missing success output")
        expect(!res.combinedOutput.contains(secret), "Secret password leaked in combinedOutput!")
        for c in loggedChunks {
            expect(!c.contains(secret), "Secret password leaked in loggedChunk: \(c)")
        }
        let confirmHits = loggedChunks.filter { $0.contains("Are you sure you want to do this? (enter y or n)") }
        expect(confirmHits.count == 1, "Confirmation prompt should be logged exactly once, got \(confirmHits.count): \(loggedChunks)")
        let userHits = loggedChunks.filter { $0.contains("Username:") }
        expect(userHits.count == 1, "Username prompt should be logged exactly once, got \(userHits.count): \(loggedChunks)")
        let passHits = loggedChunks.filter { $0.contains("Password:") }
        expect(passHits.count == 1, "Password prompt should be logged exactly once, got \(passHits.count): \(loggedChunks)")
    } catch {
        expect(false, "runInteractivePTY threw: \(error)")
    }

    print("[PASS] testSimulatedMacOS2662KmutilPTY")
}

private func testPartialLineFlushAfterQuiet250msWithoutDuplication() {
    let mockScript = """
    import sys, time
    sys.stdout.write("compressing boot object payload...")
    sys.stdout.flush()
    time.sleep(0.55)
    sys.stdout.write(" done\\n")
    sys.stdout.flush()
    """

    let start = Date()
    var loggedEvents: [(TimeInterval, String)] = []
    do {
        let res = try PTYProcessRunner.runInteractivePTY(
            executable: "/usr/bin/python3",
            arguments: ["-u", "-c", mockScript],
            username: nil,
            password: nil,
            timeoutSeconds: 10,
            onLogChunk: { chunk in
                loggedEvents.append((Date().timeIntervalSince(start), chunk))
            }
        )
        expect(res.succeeded, "Partial line test exited \(res.exitCode)")
        let prefixEvents = loggedEvents.filter { $0.1.contains("compressing boot object payload...") }
        expect(prefixEvents.count == 1, "Partial line must be logged exactly once (no dup on \\n), got \(loggedEvents)")
        if let first = prefixEvents.first {
            expect(first.0 < 0.50, "Partial line should flush promptly after >=250ms quiet, took \(first.0)s")
        }
        let doneEvents = loggedEvents.filter { $0.1.contains("done") }
        expect(doneEvents.count == 1, "Remainder ' done' should be logged once when \\n arrives, got \(loggedEvents)")
    } catch {
        expect(false, "Partial flush test threw: \(error)")
    }

    print("[PASS] testPartialLineFlushAfterQuiet250msWithoutDuplication")
}

private func testAuthFailureStopsPasswordRetry() {
    let mockScript = """
    import select, sys
    sys.stdout.write("Password: ")
    sys.stdout.flush()
    _ = sys.stdin.readline()
    sys.stdout.write("Invalid password.\\nPassword: ")
    sys.stdout.flush()
    r, _, _ = select.select([sys.stdin], [], [], 0.65)
    if r:
        sys.stdout.write("RETRIED_AFTER_FAILURE\\n")
        sys.exit(2)
    sys.exit(1)
    """

    do {
        let res = try PTYProcessRunner.runInteractivePTY(
            executable: "/usr/bin/python3",
            arguments: ["-u", "-c", mockScript],
            username: "admin",
            password: "WrongPassword123",
            maxPasswordPrompts: 2,
            timeoutSeconds: 10
        )
        expect(res.exitCode == 1, "Should stop retrying after Invalid password (exit 1), got \(res.exitCode): \(res.combinedOutput)")
        expect(!res.combinedOutput.contains("RETRIED_AFTER_FAILURE"), "Must NOT retry password after auth error!")
        expect(!res.combinedOutput.contains("WrongPassword123"), "Password must be scrubbed even on failure!")
    } catch {
        expect(false, "Auth failure test threw: \(error)")
    }

    print("[PASS] testAuthFailureStopsPasswordRetry")
}

private func testSpringboardLaunchArgumentParsing() {
    let (opts1, err1) = LaunchOptions.parseArguments(["AsiWinRecovery"])
    expect(err1 == nil, "No-arg launch should succeed")
    expect(opts1.ignoredLaunchArguments.isEmpty, "No ignored args expected")

    let springboardArgs = [
        "-isFromSpringboard", "YES",
        "-AppleLanguages", "(", "en", ")",
        "-l", "en",
        "-psn_0_123456",
        "-OSInstallerMode", "1",
        "/Volumes/Windows 11",
    ]
    let (opts2, err2) = LaunchOptions.parseArguments(["AsiWinRecovery"] + springboardArgs)
    expect(err2 == nil, "Springboard args must NEVER cause parse error, got: \(err2 ?? "")")
    expect(!opts2.showHelp && !opts2.checkConfigRequested && opts2.expandMachOInput == nil, "Should enter GUI mode")
    expect(opts2.ignoredLaunchArguments == springboardArgs, "Expected all \(springboardArgs.count) Springboard args preserved, got \(opts2.ignoredLaunchArguments)")

    let (opts3, err3) = LaunchOptions.parseArguments([
        "AsiWinRecovery", "-isFromSpringboard", "YES", "--preview", "--volume", "/tmp/vol"
    ])
    expect(err3 == nil, "Mixed Springboard + preview args must succeed")
    expect(opts3.previewMode, "previewMode should be true")
    expect(opts3.volumeOverridePath == "/tmp/vol", "volumeOverridePath mismatch")
    expect(opts3.ignoredLaunchArguments == ["-isFromSpringboard", "YES"], "ignoredLaunchArguments mismatch")

    let (_, err4) = LaunchOptions.parseArguments(["AsiWinRecovery", "--volume"])
    expect(err4 != nil, "Missing --volume value should report CLI error")

    let (_, err5) = LaunchOptions.parseArguments(["AsiWinRecovery", "--expand-macho", "only-in"])
    expect(err5 != nil, "Missing --expand-macho output should report CLI error")

    print("[PASS] testSpringboardLaunchArgumentParsing")
}

@main
enum PTYAndLaunchTestRunner {
    static func main() {
        testPromptClassifiers()
        testSimulatedMacOS2662KmutilPTY()
        testPartialLineFlushAfterQuiet250msWithoutDuplication()
        testAuthFailureStopsPasswordRetry()
        testSpringboardLaunchArgumentParsing()

        if failureCount > 0 {
            fputs("FAILED: \(failureCount) assertion(s) failed.\n", stderr)
            exit(1)
        }
        print("ALL RecoveryApp Swift tests PASSED.")
    }
}
