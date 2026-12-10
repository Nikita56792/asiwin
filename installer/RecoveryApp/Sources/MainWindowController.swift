// MainWindowController.swift - Native AppKit GUI for AsiWin Recovery (ZERO SwiftUI / ZERO Combine).
// SPDX-License-Identifier: MIT

import AppKit
import Foundation

final class MainWindowController: NSWindowController, NSWindowDelegate, NSTextFieldDelegate {
    private let options: LaunchOptions
    private var context: EnrollmentContext?
    private var startupError: Error?

    private var isRunning = false
    private var isCompleted = false
    private var isLogVisible = false

    private static let compactWidth: CGFloat = 540
    private static let compactHeight: CGFloat = 420
    private static let expandedHeight: CGFloat = 600

    // Header UI
    private let iconView = NSImageView()
    private let titleLabel = NSTextField(labelWithString: "AsiWin Recovery")
    private let headlineLabel = NSTextField(wrappingLabelWithString: "Завершение установки Windows 11")
    private let metaBadgeLabel = NSTextField(labelWithString: "")

    // Step checklist
    private var stepDotViews: [NSView] = []
    private var stepTitleLabels: [NSTextField] = []

    // Credentials card
    private let credentialsCard = NSView()
    private let usernameField = NSTextField()
    private let passwordField = NSSecureTextField()
    private let safetyNoteLabel = NSTextField(
        wrappingLabelWithString: "Основной том Macintosh HD остаётся на Apple Full Security и не изменяется."
    )

    // Success / Error banner
    private let messageBanner = NSView()
    private let messageLabel = NSTextField(wrappingLabelWithString: "")

    // Progress
    private let progressBar = NSProgressIndicator()
    private let progressStatusLabel = NSTextField(labelWithString: "Готово к запуску")

    // Action buttons
    private let terminalButton = NSButton(title: "Открыть терминал", target: nil, action: nil)
    private let toggleLogButton = NSButton(title: "Показать лог", target: nil, action: nil)
    private let primaryButton = NSButton(title: "Завершить установку", target: nil, action: nil)

    // Collapsible log
    private let logContainer = NSView()
    private let logScrollView = NSScrollView()
    private let logTextView = NSTextView()
    private var logHeightConstraint: NSLayoutConstraint?

    init(options: LaunchOptions) {
        self.options = options

        let rect = NSRect(x: 0, y: 0, width: Self.compactWidth, height: Self.compactHeight)
        let style: NSWindow.StyleMask = [.titled, .closable, .miniaturizable]
        let window = NSWindow(contentRect: rect, styleMask: style, backing: .buffered, defer: false)
        window.title = "AsiWin Recovery — Завершение установки Windows 11"
        window.appearance = NSAppearance(named: .darkAqua)
        window.isReleasedWhenClosed = false
        window.titlebarAppearsTransparent = false
        window.backgroundColor = NSColor(calibratedRed: 0.09, green: 0.10, blue: 0.13, alpha: 1.0)
        window.center()

        super.init(window: window)
        window.delegate = self

        loadInitialContext()
        buildUI()
        applyInitialState()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not supported")
    }

    // MARK: - Context Loading

    private func loadInitialContext() {
        do {
            let ctx = try RecoveryActions.loadContext(options: options)
            self.context = ctx
        } catch {
            self.startupError = error
        }
    }

    // MARK: - UI Construction (Pure AppKit + Auto Layout)

    private func buildUI() {
        guard let window = self.window else { return }

        let rootEffect = NSVisualEffectView(frame: window.contentLayoutRect)
        rootEffect.material = .underWindowBackground
        rootEffect.blendingMode = .behindWindow
        rootEffect.state = .active
        rootEffect.translatesAutoresizingMaskIntoConstraints = false
        window.contentView = rootEffect

        let mainStack = NSStackView()
        mainStack.orientation = .vertical
        mainStack.alignment = .leading
        mainStack.spacing = 12
        mainStack.translatesAutoresizingMaskIntoConstraints = false
        rootEffect.addSubview(mainStack)

        NSLayoutConstraint.activate([
            mainStack.topAnchor.constraint(equalTo: rootEffect.topAnchor, constant: 18),
            mainStack.leadingAnchor.constraint(equalTo: rootEffect.leadingAnchor, constant: 20),
            mainStack.trailingAnchor.constraint(equalTo: rootEffect.trailingAnchor, constant: -20),
            mainStack.bottomAnchor.constraint(equalTo: rootEffect.bottomAnchor, constant: -16)
        ])

        // 1. Header Row
        let headerRow = NSStackView()
        headerRow.orientation = .horizontal
        headerRow.alignment = .centerY
        headerRow.spacing = 14
        headerRow.translatesAutoresizingMaskIntoConstraints = false

        iconView.image = loadAppIconImage()
        iconView.imageScaling = .scaleProportionallyUpOrDown
        iconView.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            iconView.widthAnchor.constraint(equalToConstant: 56),
            iconView.heightAnchor.constraint(equalToConstant: 56)
        ])

        let headerTextStack = NSStackView()
        headerTextStack.orientation = .vertical
        headerTextStack.alignment = .leading
        headerTextStack.spacing = 3

        titleLabel.font = NSFont.systemFont(ofSize: 17, weight: .bold)
        titleLabel.textColor = NSColor.white

        headlineLabel.font = NSFont.systemFont(ofSize: 13, weight: .medium)
        headlineLabel.textColor = NSColor(calibratedWhite: 0.88, alpha: 1.0)
        headlineLabel.maximumNumberOfLines = 2

        metaBadgeLabel.font = NSFont.monospacedSystemFont(ofSize: 10.5, weight: .medium)
        metaBadgeLabel.textColor = NSColor(calibratedRed: 0.45, green: 0.78, blue: 1.0, alpha: 1.0)

        headerTextStack.addArrangedSubview(titleLabel)
        headerTextStack.addArrangedSubview(headlineLabel)
        headerTextStack.addArrangedSubview(metaBadgeLabel)

        headerRow.addArrangedSubview(iconView)
        headerRow.addArrangedSubview(headerTextStack)
        mainStack.addArrangedSubview(headerRow)
        headerRow.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        // 2. Step Checklist Box
        let stepsBox = makeCardView(fill: NSColor(calibratedWhite: 1.0, alpha: 0.045))
        let stepsStack = NSStackView()
        stepsStack.orientation = .vertical
        stepsStack.alignment = .leading
        stepsStack.spacing = 6
        stepsStack.translatesAutoresizingMaskIntoConstraints = false
        stepsBox.addSubview(stepsStack)
        NSLayoutConstraint.activate([
            stepsStack.topAnchor.constraint(equalTo: stepsBox.topAnchor, constant: 10),
            stepsStack.leadingAnchor.constraint(equalTo: stepsBox.leadingAnchor, constant: 12),
            stepsStack.trailingAnchor.constraint(equalTo: stepsBox.trailingAnchor, constant: -12),
            stepsStack.bottomAnchor.constraint(equalTo: stepsBox.bottomAnchor, constant: -10)
        ])

        for phase in EnrollmentPhase.allCases {
            let row = NSStackView()
            row.orientation = .horizontal
            row.alignment = .centerY
            row.spacing = 8

            let dot = NSView()
            dot.wantsLayer = true
            dot.layer?.cornerRadius = 5
            dot.layer?.backgroundColor = NSColor(calibratedWhite: 0.45, alpha: 0.7).cgColor
            dot.translatesAutoresizingMaskIntoConstraints = false
            NSLayoutConstraint.activate([
                dot.widthAnchor.constraint(equalToConstant: 10),
                dot.heightAnchor.constraint(equalToConstant: 10)
            ])

            let lbl = NSTextField(labelWithString: phase.title)
            lbl.font = NSFont.systemFont(ofSize: 12, weight: .regular)
            lbl.textColor = NSColor(calibratedWhite: 0.75, alpha: 1.0)

            stepDotViews.append(dot)
            stepTitleLabels.append(lbl)

            row.addArrangedSubview(dot)
            row.addArrangedSubview(lbl)
            stepsStack.addArrangedSubview(row)
        }

        mainStack.addArrangedSubview(stepsBox)
        stepsBox.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        // 3. Message Banner (hidden until error or success)
        messageBanner.wantsLayer = true
        messageBanner.layer?.cornerRadius = 8
        messageBanner.layer?.borderWidth = 1
        messageBanner.translatesAutoresizingMaskIntoConstraints = false
        messageBanner.isHidden = true

        messageLabel.font = NSFont.systemFont(ofSize: 12, weight: .medium)
        messageLabel.textColor = NSColor.white
        messageLabel.maximumNumberOfLines = 6
        messageLabel.translatesAutoresizingMaskIntoConstraints = false
        messageBanner.addSubview(messageLabel)
        NSLayoutConstraint.activate([
            messageLabel.topAnchor.constraint(equalTo: messageBanner.topAnchor, constant: 9),
            messageLabel.leadingAnchor.constraint(equalTo: messageBanner.leadingAnchor, constant: 12),
            messageLabel.trailingAnchor.constraint(equalTo: messageBanner.trailingAnchor, constant: -12),
            messageLabel.bottomAnchor.constraint(equalTo: messageBanner.bottomAnchor, constant: -9)
        ])
        mainStack.addArrangedSubview(messageBanner)
        messageBanner.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        // 4. Credentials Card
        styleCardView(credentialsCard, fill: NSColor(calibratedWhite: 1.0, alpha: 0.06))
        let credStack = NSStackView()
        credStack.orientation = .vertical
        credStack.alignment = .leading
        credStack.spacing = 8
        credStack.translatesAutoresizingMaskIntoConstraints = false
        credentialsCard.addSubview(credStack)
        NSLayoutConstraint.activate([
            credStack.topAnchor.constraint(equalTo: credentialsCard.topAnchor, constant: 12),
            credStack.leadingAnchor.constraint(equalTo: credentialsCard.leadingAnchor, constant: 12),
            credStack.trailingAnchor.constraint(equalTo: credentialsCard.trailingAnchor, constant: -12),
            credStack.bottomAnchor.constraint(equalTo: credentialsCard.bottomAnchor, constant: -10)
        ])

        let userRow = makeFieldRow(label: "Администратор:", field: usernameField, placeholder: "Короткое имя macOS (short name)")
        let passRow = makeFieldRow(label: "Пароль macOS:", field: passwordField, placeholder: "Пароль администратора macOS")
        usernameField.delegate = self
        passwordField.delegate = self
        passwordField.target = self
        passwordField.action = #selector(primaryActionClicked(_:))

        safetyNoteLabel.font = NSFont.systemFont(ofSize: 11, weight: .regular)
        safetyNoteLabel.textColor = NSColor(calibratedWhite: 0.68, alpha: 1.0)

        credStack.addArrangedSubview(userRow)
        credStack.addArrangedSubview(passRow)
        credStack.addArrangedSubview(safetyNoteLabel)
        userRow.widthAnchor.constraint(equalTo: credStack.widthAnchor).isActive = true
        passRow.widthAnchor.constraint(equalTo: credStack.widthAnchor).isActive = true

        mainStack.addArrangedSubview(credentialsCard)
        credentialsCard.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        // 5. Progress Bar & Status Line
        let progressStack = NSStackView()
        progressStack.orientation = .vertical
        progressStack.alignment = .leading
        progressStack.spacing = 4

        progressBar.isIndeterminate = false
        progressBar.minValue = 0
        progressBar.maxValue = 100
        progressBar.doubleValue = 0
        progressBar.style = .bar
        progressBar.translatesAutoresizingMaskIntoConstraints = false

        progressStatusLabel.font = NSFont.systemFont(ofSize: 11.5, weight: .regular)
        progressStatusLabel.textColor = NSColor(calibratedWhite: 0.78, alpha: 1.0)
        progressStatusLabel.lineBreakMode = .byTruncatingTail

        progressStack.addArrangedSubview(progressBar)
        progressStack.addArrangedSubview(progressStatusLabel)
        mainStack.addArrangedSubview(progressStack)
        progressStack.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true
        progressBar.widthAnchor.constraint(equalTo: progressStack.widthAnchor).isActive = true

        // 6. Collapsible Log Container
        logContainer.wantsLayer = true
        logContainer.layer?.cornerRadius = 6
        logContainer.layer?.borderWidth = 1
        logContainer.layer?.borderColor = NSColor(calibratedWhite: 1.0, alpha: 0.14).cgColor
        logContainer.layer?.backgroundColor = NSColor(calibratedRed: 0.04, green: 0.05, blue: 0.07, alpha: 0.95).cgColor
        logContainer.translatesAutoresizingMaskIntoConstraints = false
        logContainer.isHidden = true

        logScrollView.hasVerticalScroller = true
        logScrollView.hasHorizontalScroller = false
        logScrollView.drawsBackground = false
        logScrollView.borderType = .noBorder
        logScrollView.translatesAutoresizingMaskIntoConstraints = false

        logTextView.isEditable = false
        logTextView.isSelectable = true
        logTextView.drawsBackground = false
        logTextView.font = NSFont.monospacedSystemFont(ofSize: 10.5, weight: .regular)
        logTextView.textColor = NSColor(calibratedRed: 0.84, green: 0.92, blue: 0.98, alpha: 1.0)
        logTextView.textContainerInset = NSSize(width: 6, height: 6)
        logTextView.isVerticallyResizable = true
        logTextView.isHorizontallyResizable = false
        logTextView.autoresizingMask = [.width]
        logTextView.textContainer?.widthTracksTextView = true

        logScrollView.documentView = logTextView
        logContainer.addSubview(logScrollView)

        let hConstraint = logContainer.heightAnchor.constraint(equalToConstant: 0)
        self.logHeightConstraint = hConstraint
        NSLayoutConstraint.activate([
            hConstraint,
            logScrollView.topAnchor.constraint(equalTo: logContainer.topAnchor, constant: 2),
            logScrollView.leadingAnchor.constraint(equalTo: logContainer.leadingAnchor, constant: 2),
            logScrollView.trailingAnchor.constraint(equalTo: logContainer.trailingAnchor, constant: -2),
            logScrollView.bottomAnchor.constraint(equalTo: logContainer.bottomAnchor, constant: -2)
        ])

        mainStack.addArrangedSubview(logContainer)
        logContainer.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true

        // 7. Action Bar
        let actionRow = NSStackView()
        actionRow.orientation = .horizontal
        actionRow.alignment = .centerY
        actionRow.spacing = 8

        terminalButton.bezelStyle = .rounded
        terminalButton.target = self
        terminalButton.action = #selector(openTerminalClicked(_:))

        toggleLogButton.bezelStyle = .rounded
        toggleLogButton.target = self
        toggleLogButton.action = #selector(toggleLogClicked(_:))

        let spacer = NSView()
        spacer.setContentHuggingPriority(.defaultLow, for: .horizontal)

        primaryButton.bezelStyle = .rounded
        primaryButton.keyEquivalent = "\r"
        primaryButton.target = self
        primaryButton.action = #selector(primaryActionClicked(_:))
        primaryButton.contentTintColor = NSColor.controlAccentColor

        actionRow.addArrangedSubview(terminalButton)
        actionRow.addArrangedSubview(toggleLogButton)
        actionRow.addArrangedSubview(spacer)
        actionRow.addArrangedSubview(primaryButton)

        mainStack.addArrangedSubview(actionRow)
        actionRow.widthAnchor.constraint(equalTo: mainStack.widthAnchor).isActive = true
    }

    private func makeCardView(fill: NSColor) -> NSView {
        let v = NSView()
        styleCardView(v, fill: fill)
        return v
    }

    private func styleCardView(_ view: NSView, fill: NSColor) {
        view.wantsLayer = true
        view.layer?.cornerRadius = 9
        view.layer?.borderWidth = 1
        view.layer?.borderColor = NSColor(calibratedWhite: 1.0, alpha: 0.12).cgColor
        view.layer?.backgroundColor = fill.cgColor
        view.translatesAutoresizingMaskIntoConstraints = false
    }

    private func makeFieldRow(label: String, field: NSTextField, placeholder: String) -> NSStackView {
        let row = NSStackView()
        row.orientation = .horizontal
        row.alignment = .centerY
        row.spacing = 10

        let lbl = NSTextField(labelWithString: label)
        lbl.font = NSFont.systemFont(ofSize: 12.5, weight: .medium)
        lbl.textColor = NSColor(calibratedWhite: 0.90, alpha: 1.0)
        lbl.alignment = .right
        lbl.translatesAutoresizingMaskIntoConstraints = false
        lbl.widthAnchor.constraint(equalToConstant: 118).isActive = true

        field.placeholderString = placeholder
        field.font = NSFont.systemFont(ofSize: 13)
        field.isBezeled = true
        field.bezelStyle = .roundedBezel
        field.translatesAutoresizingMaskIntoConstraints = false

        row.addArrangedSubview(lbl)
        row.addArrangedSubview(field)
        return row
    }

    // MARK: - Initial State

    private func applyInitialState() {
        if let ctx = context {
            let previewTag = ctx.previewMode ? " [PREVIEW]" : ""
            metaBadgeLabel.stringValue = "Том: \(ctx.config.volumeName)  •  \(ctx.config.bootMode.displayName)\(previewTag)"
            if let admin = ctx.detectedAdminShortName {
                usernameField.stringValue = admin
            }
            appendLog("AsiWin Recovery инициализирован.")
            appendLog("Том: \(ctx.volumeURL.path)")
            appendLog("Конфиг: \(ctx.configURL.path)")
            appendLog("Режим загрузки: \(ctx.config.bootMode.displayName)")
            if !options.ignoredLaunchArguments.isEmpty {
                appendLog("[INFO] Аргументы запуска Springboard/OS: \(options.ignoredLaunchArguments.joined(separator: " "))")
            }
            if ctx.previewMode {
                appendLog("[PREVIEW] Режим предварительного просмотра активен — изменения на диске не выполняются.")
            }
            // Focus password field immediately when username is pre-filled
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if self.usernameField.stringValue.isEmpty {
                    self.window?.makeFirstResponder(self.usernameField)
                } else {
                    self.window?.makeFirstResponder(self.passwordField)
                }
            }
        } else if let err = startupError {
            metaBadgeLabel.stringValue = "Ошибка конфигурации"
            metaBadgeLabel.textColor = NSColor(calibratedRed: 1.0, green: 0.45, blue: 0.45, alpha: 1.0)
            showBanner(text: err.localizedDescription, isError: true)
            primaryButton.isEnabled = false
            usernameField.isEnabled = false
            passwordField.isEnabled = false
            progressStatusLabel.stringValue = "Невозможно продолжить без корректного install-config.json"
            appendLog("[FATAL] \(err.localizedDescription)")
        }
    }

    // MARK: - Actions

    @objc private func primaryActionClicked(_ sender: Any?) {
        if isCompleted {
            guard let ctx = context else { return }
            RecoveryActions.performReboot(previewMode: ctx.previewMode) { [weak self] line in
                DispatchQueue.main.async { self?.appendLog(line) }
            }
            if ctx.previewMode {
                showBanner(
                    text: "[PREVIEW] Команда /sbin/reboot успешно смоделирована. Закройте окно для выхода.",
                    isError: false
                )
            }
            return
        }

        guard !isRunning, let ctx = context else { return }

        let user = usernameField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        let pass = passwordField.stringValue
        if user.isEmpty {
            showBanner(text: "Введите короткое имя администратора macOS (short name).", isError: true)
            window?.makeFirstResponder(usernameField)
            return
        }
        if pass.isEmpty {
            showBanner(text: "Введите пароль администратора macOS.", isError: true)
            window?.makeFirstResponder(passwordField)
            return
        }

        isRunning = true
        messageBanner.isHidden = true
        primaryButton.isEnabled = false
        usernameField.isEnabled = false
        passwordField.isEnabled = false
        progressBar.doubleValue = 4
        progressStatusLabel.stringValue = "Запуск проверок безопасности..."
        resetStepIndicators()

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            do {
                try RecoveryActions.runEnrollment(
                    context: ctx,
                    username: user,
                    password: pass,
                    onProgress: { phase, percent, statusText in
                        DispatchQueue.main.async {
                            self?.updateProgress(phase: phase, percent: percent, status: statusText)
                        }
                    },
                    onLog: { line in
                        DispatchQueue.main.async {
                            self?.appendLog(line)
                        }
                    }
                )
                DispatchQueue.main.async {
                    self?.handleSuccess()
                }
            } catch {
                DispatchQueue.main.async {
                    self?.handleFailure(error)
                }
            }
        }
    }

    @objc private func toggleLogClicked(_ sender: Any?) {
        setLogVisible(!isLogVisible, animated: true)
    }

    @objc private func openTerminalClicked(_ sender: Any?) {
        RecoveryActions.openTerminal { [weak self] line in
            DispatchQueue.main.async { self?.appendLog(line) }
        }
    }

    // MARK: - State Updates

    private func resetStepIndicators() {
        for i in 0..<stepDotViews.count {
            stepDotViews[i].layer?.backgroundColor = NSColor(calibratedWhite: 0.45, alpha: 0.7).cgColor
            stepTitleLabels[i].textColor = NSColor(calibratedWhite: 0.75, alpha: 1.0)
            stepTitleLabels[i].font = NSFont.systemFont(ofSize: 12, weight: .regular)
        }
    }

    private func updateProgress(phase: EnrollmentPhase, percent: Double, status: String) {
        progressBar.doubleValue = percent
        progressStatusLabel.stringValue = status

        for i in 0..<stepDotViews.count {
            if i < phase.rawValue {
                stepDotViews[i].layer?.backgroundColor = NSColor(calibratedRed: 0.19, green: 0.82, blue: 0.35, alpha: 1.0).cgColor
                stepTitleLabels[i].textColor = NSColor(calibratedRed: 0.55, green: 0.93, blue: 0.65, alpha: 1.0)
                stepTitleLabels[i].font = NSFont.systemFont(ofSize: 12, weight: .regular)
            } else if i == phase.rawValue {
                stepDotViews[i].layer?.backgroundColor = NSColor(calibratedRed: 0.25, green: 0.62, blue: 1.0, alpha: 1.0).cgColor
                stepTitleLabels[i].textColor = NSColor.white
                stepTitleLabels[i].font = NSFont.systemFont(ofSize: 12, weight: .semibold)
            } else {
                stepDotViews[i].layer?.backgroundColor = NSColor(calibratedWhite: 0.40, alpha: 0.65).cgColor
                stepTitleLabels[i].textColor = NSColor(calibratedWhite: 0.60, alpha: 1.0)
                stepTitleLabels[i].font = NSFont.systemFont(ofSize: 12, weight: .regular)
            }
        }
    }

    private func handleSuccess() {
        isRunning = false
        isCompleted = true
        passwordField.stringValue = ""

        for i in 0..<stepDotViews.count {
            stepDotViews[i].layer?.backgroundColor = NSColor(calibratedRed: 0.19, green: 0.82, blue: 0.35, alpha: 1.0).cgColor
            stepTitleLabels[i].textColor = NSColor(calibratedRed: 0.55, green: 0.93, blue: 0.65, alpha: 1.0)
            stepTitleLabels[i].font = NSFont.systemFont(ofSize: 12, weight: .medium)
        }

        progressBar.doubleValue = 100
        progressStatusLabel.stringValue = "Установка загрузчика AsiWin успешно завершена."
        iconView.image = makeCheckmarkBadgeImage(size: NSSize(width: 56, height: 56))
        titleLabel.stringValue = "Готово!"
        headlineLabel.stringValue = "Готово! Нажмите Перезагрузить для запуска AsiWin / Windows 11"

        credentialsCard.isHidden = true
        showBanner(
            text: "Готово! Нажмите Перезагрузить для запуска AsiWin / Windows 11.\nОсновной том Macintosh HD остался нетронутым на Apple Full Security.",
            isError: false
        )

        primaryButton.title = "Перезагрузить"
        primaryButton.isEnabled = true
        primaryButton.keyEquivalent = "\r"
    }

    private func handleFailure(_ error: Error) {
        isRunning = false
        passwordField.stringValue = ""
        primaryButton.isEnabled = true
        usernameField.isEnabled = true
        passwordField.isEnabled = true

        iconView.image = makeErrorBadgeImage(size: NSSize(width: 56, height: 56))
        progressStatusLabel.stringValue = "Операция остановлена из-за ошибки (подробности в логе)."
        showBanner(text: error.localizedDescription, isError: true)
        appendLog("[ERROR] \(error.localizedDescription)")

        // Auto-expand details log on failure so diagnostics are immediately visible
        if !isLogVisible {
            setLogVisible(true, animated: true)
        }
        window?.makeFirstResponder(passwordField)
    }

    private func showBanner(text: String, isError: Bool) {
        messageBanner.isHidden = false
        messageLabel.stringValue = text
        if isError {
            messageBanner.layer?.backgroundColor = NSColor(calibratedRed: 0.55, green: 0.12, blue: 0.14, alpha: 0.38).cgColor
            messageBanner.layer?.borderColor = NSColor(calibratedRed: 0.95, green: 0.35, blue: 0.35, alpha: 0.70).cgColor
            messageLabel.textColor = NSColor(calibratedRed: 1.0, green: 0.88, blue: 0.88, alpha: 1.0)
        } else {
            messageBanner.layer?.backgroundColor = NSColor(calibratedRed: 0.10, green: 0.45, blue: 0.22, alpha: 0.38).cgColor
            messageBanner.layer?.borderColor = NSColor(calibratedRed: 0.24, green: 0.84, blue: 0.42, alpha: 0.75).cgColor
            messageLabel.textColor = NSColor(calibratedRed: 0.88, green: 1.0, blue: 0.90, alpha: 1.0)
        }
    }

    private func setLogVisible(_ visible: Bool, animated: Bool) {
        isLogVisible = visible
        logContainer.isHidden = !visible
        logHeightConstraint?.constant = visible ? 170 : 0
        toggleLogButton.title = visible ? "Скрыть лог" : "Показать лог"

        guard let window = self.window else { return }
        let targetHeight = visible ? Self.expandedHeight : Self.compactHeight
        var frame = window.frame
        let delta = targetHeight - frame.height
        frame.origin.y -= delta
        frame.size.height = targetHeight
        window.setFrame(frame, display: true, animate: animated)
    }

    private func appendLog(_ line: String) {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        let stamp = formatter.string(from: Date())
        let formatted = "[\(stamp)] \(line)\n"

        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedSystemFont(ofSize: 10.5, weight: .regular),
            .foregroundColor: NSColor(calibratedRed: 0.84, green: 0.92, blue: 0.98, alpha: 1.0)
        ]
        logTextView.textStorage?.append(NSAttributedString(string: formatted, attributes: attrs))
        logTextView.scrollToEndOfDocument(nil)
    }

    // MARK: - RecoveryOS-Safe Icons (Bundled .icns + Pure CoreGraphics Vector Badges)

    private func loadAppIconImage() -> NSImage {
        if let url = Bundle.main.url(forResource: "AppIcon", withExtension: "icns"),
           let img = NSImage(contentsOf: url) {
            return img
        }
        return makeDefaultWinBadgeImage(size: NSSize(width: 56, height: 56))
    }

    private func makeDefaultWinBadgeImage(size: NSSize) -> NSImage {
        let img = NSImage(size: size)
        img.lockFocus()
        let rect = NSRect(origin: .zero, size: size).insetBy(dx: 4, dy: 4)
        NSColor(calibratedRed: 0.05, green: 0.48, blue: 0.88, alpha: 1.0).setFill()
        NSBezierPath(roundedRect: rect, xRadius: 10, yRadius: 10).fill()
        NSColor.white.setFill()
        let gap: CGFloat = 3
        let pad: CGFloat = 13
        let tile = (size.width - pad * 2 - gap) / 2
        NSBezierPath(rect: NSRect(x: pad, y: pad + tile + gap, width: tile, height: tile)).fill()
        NSBezierPath(rect: NSRect(x: pad + tile + gap, y: pad + tile + gap, width: tile, height: tile)).fill()
        NSBezierPath(rect: NSRect(x: pad, y: pad, width: tile, height: tile)).fill()
        NSBezierPath(rect: NSRect(x: pad + tile + gap, y: pad, width: tile, height: tile)).fill()
        img.unlockFocus()
        return img
    }

    private func makeCheckmarkBadgeImage(size: NSSize) -> NSImage {
        let img = NSImage(size: size)
        img.lockFocus()
        let circleRect = NSRect(origin: .zero, size: size).insetBy(dx: 3, dy: 3)
        NSColor(calibratedRed: 0.16, green: 0.78, blue: 0.34, alpha: 1.0).setFill()
        NSBezierPath(ovalIn: circleRect).fill()

        let check = NSBezierPath()
        check.move(to: NSPoint(x: size.width * 0.28, y: size.height * 0.50))
        check.line(to: NSPoint(x: size.width * 0.44, y: size.height * 0.34))
        check.line(to: NSPoint(x: size.width * 0.73, y: size.height * 0.67))
        check.lineWidth = 5.0
        check.lineCapStyle = .round
        check.lineJoinStyle = .round
        NSColor.white.setStroke()
        check.stroke()
        img.unlockFocus()
        return img
    }

    private func makeErrorBadgeImage(size: NSSize) -> NSImage {
        let img = NSImage(size: size)
        img.lockFocus()
        let circleRect = NSRect(origin: .zero, size: size).insetBy(dx: 3, dy: 3)
        NSColor(calibratedRed: 0.88, green: 0.24, blue: 0.24, alpha: 1.0).setFill()
        NSBezierPath(ovalIn: circleRect).fill()

        let bar = NSBezierPath()
        bar.move(to: NSPoint(x: size.width * 0.50, y: size.height * 0.68))
        bar.line(to: NSPoint(x: size.width * 0.50, y: size.height * 0.42))
        bar.lineWidth = 5.0
        bar.lineCapStyle = .round
        NSColor.white.setStroke()
        bar.stroke()

        let dotRect = NSRect(x: size.width * 0.50 - 3, y: size.height * 0.26, width: 6, height: 6)
        NSColor.white.setFill()
        NSBezierPath(ovalIn: dotRect).fill()
        img.unlockFocus()
        return img
    }

    // MARK: - NSWindowDelegate

    func windowWillClose(_ notification: Notification) {
        NSApp.terminate(nil)
    }
}
