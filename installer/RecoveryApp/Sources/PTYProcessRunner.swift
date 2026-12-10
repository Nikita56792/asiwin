// PTYProcessRunner.swift - Pipe & controlling-PTY command runner with secret scrubbing.
// SPDX-License-Identifier: MIT

import Darwin
import Foundation

struct CommandResult {
    let exitCode: Int32
    let signal: Int32
    let stdout: String
    let stderr: String
    let combinedOutput: String
    let rawStdoutData: Data

    var succeeded: Bool {
        exitCode == 0 && signal == 0
    }
}

enum PTYProcessRunner {
    /// Run a non-interactive command with stdout/stderr drained concurrently (no pipe deadlocks).
    static func runStandard(
        executable: String,
        arguments: [String],
        timeoutSeconds: TimeInterval = 60
    ) throws -> CommandResult {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = arguments

        let stdoutPipe = Pipe()
        let stderrPipe = Pipe()
        proc.standardOutput = stdoutPipe
        proc.standardError = stderrPipe

        let lock = NSLock()
        var outData = Data()
        var errData = Data()

        let readGroup = DispatchGroup()
        readGroup.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            let chunk = stdoutPipe.fileHandleForReading.readDataToEndOfFile()
            lock.lock()
            outData.append(chunk)
            lock.unlock()
            readGroup.leave()
        }
        readGroup.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            let chunk = stderrPipe.fileHandleForReading.readDataToEndOfFile()
            lock.lock()
            errData.append(chunk)
            lock.unlock()
            readGroup.leave()
        }

        do {
            try proc.run()
        } catch {
            stdoutPipe.fileHandleForWriting.closeFile()
            stderrPipe.fileHandleForWriting.closeFile()
            throw RecoveryError.processLaunchFailed(executable: executable, detail: error.localizedDescription)
        }

        let deadline = Date().addingTimeInterval(timeoutSeconds)
        while proc.isRunning && Date() < deadline {
            usleep(20_000)
        }
        if proc.isRunning {
            proc.terminate()
            usleep(500_000)
            if proc.isRunning {
                kill(proc.processIdentifier, SIGKILL)
            }
            proc.waitUntilExit()
        }

        readGroup.wait()

        let stdoutStr = String(data: outData, encoding: .utf8) ?? String(decoding: outData, as: UTF8.self)
        let stderrStr = String(data: errData, encoding: .utf8) ?? String(decoding: errData, as: UTF8.self)
        let combined: String
        if stderrStr.isEmpty {
            combined = stdoutStr
        } else if stdoutStr.isEmpty {
            combined = stderrStr
        } else {
            combined = stdoutStr + "\n" + stderrStr
        }

        return CommandResult(
            exitCode: proc.terminationStatus,
            signal: proc.terminationReason == .uncaughtSignal ? proc.terminationStatus : 0,
            stdout: stdoutStr,
            stderr: stderrStr,
            combinedOutput: combined,
            rawStdoutData: outData
        )
    }

    /// Run a command attached to a real controlling PTY (/dev/tty) for `bputil` and `kmutil configure-boot`.
    /// Responds cleanly to confirmation, username, and password prompts while scrubbing the password from all logs.
    static func runInteractivePTY(
        executable: String,
        arguments: [String],
        username: String?,
        password: String?,
        maxPasswordPrompts: Int = 2,
        timeoutSeconds: TimeInterval = 180,
        onLogChunk: ((String) -> Void)? = nil
    ) throws -> CommandResult {
        // Prepare C argv array before calling async-signal-safe C fork+exec wrapper.
        let allArgs = [executable] + arguments
        var cStrings: [UnsafeMutablePointer<CChar>?] = allArgs.map { strdup($0) }
        cStrings.append(nil)
        defer {
            for ptr in cStrings {
                if let p = ptr { free(p) }
            }
        }

        let spawned: AsiWinPTYProcess = cStrings.withUnsafeMutableBufferPointer { buf in
            executable.withCString { cPath in
                asiwin_pty_spawn(cPath, buf.baseAddress)
            }
        }

        guard spawned.pid > 0, spawned.master_fd >= 0 else {
            let msg = String(cString: strerror(spawned.err_no))
            throw RecoveryError.processLaunchFailed(executable: executable, detail: "openpty/fork failed: \(msg)")
        }

        let pid = spawned.pid
        let masterFD = spawned.master_fd
        defer { close(masterFD) }

        var allOutput = ""
        var recentTail = ""
        var lineBuffer = ""
        var flushedPartialClean = ""

        var confirmSent = 0
        var usernameSent = 0
        var passwordSent = 0
        var lastDataAt = Date()
        var lastPromptRespondedAt = Date.distantPast
        let deadline = Date().addingTimeInterval(timeoutSeconds)

        var childExited = false
        var exitCode: Int32 = 1
        var termSignal: Int32 = 0
        var readBuf = [UInt8](repeating: 0, count: 4096)

        func writePTY(_ text: String) {
            let bytes = Array(text.utf8)
            var written = 0
            while written < bytes.count {
                let n = bytes.withUnsafeBytes { raw -> Int in
                    guard let base = raw.baseAddress else { return 0 }
                    return Darwin.write(masterFD, base.advanced(by: written), bytes.count - written)
                }
                if n > 0 {
                    written += n
                } else if n < 0 && (errno == EINTR || errno == EAGAIN) {
                    usleep(10_000)
                } else {
                    break
                }
            }
        }

        func waitForEchoDisabled(maxWaitMs: Int = 350) {
            // kmutil/bputil print "Password: " before getpass()/readpassphrase() calls tcsetattr(TCSAFLUSH).
            // Wait briefly for ECHO to drop so the password is never flushed or echoed back.
            let end = Date().addingTimeInterval(Double(maxWaitMs) / 1000.0)
            while Date() < end {
                var term = termios()
                if tcgetattr(masterFD, &term) == 0 {
                    if (term.c_lflag & tcflag_t(ECHO | ECHONL)) == 0 {
                        return
                    }
                } else {
                    return
                }
                usleep(10_000)
            }
        }

        func flushCompleteLines() {
            while let nlRange = lineBuffer.range(of: "\n") {
                let rawLine = String(lineBuffer[..<nlRange.lowerBound])
                lineBuffer.removeSubrange(..<nlRange.upperBound)
                let cleanFull = scrubSecrets(
                    rawLine.replacingOccurrences(of: "\r", with: ""),
                    password: password
                )
                let delta: String
                if !flushedPartialClean.isEmpty && cleanFull.hasPrefix(flushedPartialClean) {
                    delta = String(cleanFull.dropFirst(flushedPartialClean.count))
                } else {
                    delta = cleanFull
                }
                flushedPartialClean = ""
                if !delta.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                    onLogChunk?(delta)
                }
            }
        }

        func flushPartialLine() {
            guard !lineBuffer.isEmpty else { return }
            let cleanFull = scrubSecrets(
                lineBuffer.replacingOccurrences(of: "\r", with: ""),
                password: password
            )
            let delta: String
            if !flushedPartialClean.isEmpty && cleanFull.hasPrefix(flushedPartialClean) {
                delta = String(cleanFull.dropFirst(flushedPartialClean.count))
            } else {
                delta = cleanFull
            }
            if !delta.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                onLogChunk?(delta)
                flushedPartialClean = cleanFull
            }
        }

        while Date() < deadline {
            var pfd = pollfd(fd: masterFD, events: Int16(POLLIN | POLLHUP), revents: 0)
            let pollRes = poll(&pfd, 1, 80)

            var gotData = false
            if pollRes > 0 && (pfd.revents & Int16(POLLIN)) != 0 {
                while true {
                    let n = Darwin.read(masterFD, &readBuf, readBuf.count)
                    if n > 0 {
                        gotData = true
                        lastDataAt = Date()
                        let chunk = String(decoding: readBuf[0..<n], as: UTF8.self)
                        let scrubbed = scrubSecrets(chunk, password: password)
                        allOutput.append(scrubbed)
                        recentTail.append(scrubbed)
                        if recentTail.count > 1024 {
                            recentTail = String(recentTail.suffix(1024))
                        }
                        lineBuffer.append(scrubbed)
                        flushCompleteLines()
                    } else if n == 0 {
                        break
                    } else {
                        if errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR {
                            break
                        }
                        // EIO on macOS PTY master means slave closed (child exited)
                        break
                    }
                }
            }

            if !childExited {
                let w = asiwin_pty_waitpid(pid, 1, &exitCode, &termSignal)
                if w == 1 {
                    childExited = true
                }
            }

            if childExited && !gotData {
                // Drain any remaining buffered bytes briefly
                let n = Darwin.read(masterFD, &readBuf, readBuf.count)
                if n > 0 {
                    let chunk = scrubSecrets(String(decoding: readBuf[0..<n], as: UTF8.self), password: password)
                    allOutput.append(chunk)
                    lineBuffer.append(chunk)
                    flushCompleteLines()
                    continue
                }
                break
            }

            // Inspect recentTail for interactive prompts once output pauses >= 120ms,
            // and flush incomplete lines (no trailing \n) to GUI log once quiet >= 250ms.
            let quietMs = Date().timeIntervalSince(lastDataAt) * 1000.0
            let sinceLastReplyMs = Date().timeIntervalSince(lastPromptRespondedAt) * 1000.0
            if !childExited && quietMs >= 250.0 {
                flushPartialLine()
            }
            if !childExited && !recentTail.isEmpty && quietMs >= 120.0 && sinceLastReplyMs >= 250.0 {
                let lowerTail = stripANSI(recentTail).lowercased()

                // Abort password auto-retry if authentication already failed (protect against Apple SEP lockout!)
                let authErrorDetected =
                    lowerTail.contains("invalid password")
                    || lowerTail.contains("incorrect password")
                    || lowerTail.contains("wrong password")
                    || lowerTail.contains("bad password")
                    || lowerTail.contains("authentication failed")
                    || lowerTail.contains("failed to authenticate")
                    || lowerTail.contains("unable to authenticate")
                    || lowerTail.contains("unable to verify")
                    || lowerTail.contains("not authorized")
                    || lowerTail.contains("invalid username")
                    || lowerTail.contains("user not found")

                if isPasswordPrompt(lowerTail),
                   let pw = password, !pw.isEmpty,
                   !authErrorDetected,
                   passwordSent < maxPasswordPrompts {
                    flushPartialLine()
                    waitForEchoDisabled()
                    passwordSent += 1
                    lastPromptRespondedAt = Date()
                    recentTail = ""
                    writePTY(pw + "\n")
                } else if isUsernamePrompt(lowerTail),
                          let user = username, !user.isEmpty,
                          !authErrorDetected,
                          usernameSent < 2 {
                    flushPartialLine()
                    usernameSent += 1
                    lastPromptRespondedAt = Date()
                    recentTail = ""
                    writePTY(user + "\n")
                } else if isConfirmationPrompt(lowerTail), confirmSent < 2 {
                    flushPartialLine()
                    confirmSent += 1
                    lastPromptRespondedAt = Date()
                    recentTail = ""
                    writePTY("y\n")
                }
            }
        }

        flushPartialLine()

        if !childExited {
            kill(pid, SIGTERM)
            let killDeadline = Date().addingTimeInterval(2.0)
            while Date() < killDeadline {
                if asiwin_pty_waitpid(pid, 1, &exitCode, &termSignal) == 1 {
                    childExited = true
                    break
                }
                usleep(50_000)
            }
            if !childExited {
                kill(pid, SIGKILL)
                _ = asiwin_pty_waitpid(pid, 0, &exitCode, &termSignal)
            }
        }

        let cleanFinal = scrubSecrets(allOutput.replacingOccurrences(of: "\r\n", with: "\n"), password: password)
        return CommandResult(
            exitCode: exitCode,
            signal: termSignal,
            stdout: cleanFinal,
            stderr: "",
            combinedOutput: cleanFinal,
            rawStdoutData: Data(cleanFinal.utf8)
        )
    }

    static func scrubSecrets(_ text: String, password: String?) -> String {
        guard let pw = password, !pw.isEmpty else { return text }
        return text.replacingOccurrences(of: pw, with: "********")
    }

    private static func stripANSI(_ input: String) -> String {
        var result = ""
        result.reserveCapacity(input.count)
        var i = input.startIndex
        while i < input.endIndex {
            let ch = input[i]
            if ch == "\u{001B}" {
                let next = input.index(after: i)
                if next < input.endIndex && input[next] == "[" {
                    var j = input.index(after: next)
                    while j < input.endIndex {
                        let c = input[j]
                        if (c >= "@" && c <= "~") {
                            j = input.index(after: j)
                            break
                        }
                        j = input.index(after: j)
                    }
                    i = j
                    continue
                }
            }
            result.append(ch)
            i = input.index(after: i)
        }
        return result
    }

    private static func lastNonEmptyLine(_ lowerText: String) -> String {
        let lines = lowerText.split(whereSeparator: \.isNewline)
        for line in lines.reversed() {
            let t = line.trimmingCharacters(in: .whitespacesAndNewlines)
            if !t.isEmpty { return t }
        }
        return lowerText.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static func isPasswordPrompt(_ lowerTail: String) -> Bool {
        let last = lastNonEmptyLine(lowerTail)
        if last.contains("password") && last.hasSuffix(":") { return true }
        if last.contains("passphrase") && last.hasSuffix(":") { return true }
        if last.hasPrefix("enter password") { return true }
        return false
    }

    static func isUsernamePrompt(_ lowerTail: String) -> Bool {
        let last = lastNonEmptyLine(lowerTail)
        if last.contains("password") { return false }
        if (last.contains("username")
            || last.contains("user name")
            || last.contains("short name")
            || last.contains("authorized user")) && last.hasSuffix(":") {
            return true
        }
        if last.hasPrefix("enter username") || last.hasPrefix("enter user") {
            return true
        }
        return false
    }

    static func isConfirmationPrompt(_ lowerTail: String) -> Bool {
        let last = lastNonEmptyLine(lowerTail)
        if last.contains("(enter y or n)")
            || last.contains("enter y or n")
            || last.contains("(y or n)")
            || last.contains("[y/n]")
            || last.contains("(y/n)")
            || last.contains("(yes/no)")
            || last.contains("[yes/no]") {
            return true
        }
        if (last.contains("are you sure") || last.contains("wish to continue") || last.contains("proceed?")) &&
            (last.hasSuffix("?") || last.hasSuffix(":")) {
            return true
        }
        return false
    }
}
