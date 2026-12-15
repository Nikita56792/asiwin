import SwiftUI
import AppKit
import AsiWinInstallerCore

struct MainWindowView: View {
    @ObservedObject var controller: InstallerController

    @State private var step: WizardStep = .welcome
    @State private var showLiveConfirm = false
    @State private var showDevTrace = false
    @State private var toastMessage: String? = nil

    var body: some View {
        HStack(spacing: 0) {
            sidebar
            Divider()
            rightPane
        }
        .background(Color(nsColor: .windowBackgroundColor))
        .overlay(alignment: .top) {
            if let toast = toastMessage {
                Text(toast)
                    .font(.system(size: 12, weight: .medium))
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    .background(.regularMaterial, in: Capsule())
                    .shadow(radius: 8, y: 3)
                    .padding(.top, 14)
                    .transition(.move(edge: .top).combined(with: .opacity))
            }
        }
        .sheet(isPresented: $showLiveConfirm) {
            LiveConfirmSheet(
                controller: controller,
                onCancel: { showLiveConfirm = false },
                onConfirm: {
                    showLiveConfirm = false
                    beginInstall()
                }
            )
        }
        .sheet(isPresented: $showDevTrace) {
            DevTraceSheetView(
                controller: controller,
                onClose: { showDevTrace = false },
                onToast: showToast
            )
        }
        .task {
            await controller.refreshEnvironment()
        }
    }

    // MARK: - Minimal macOS Installer Left Sidebar

    private var sidebar: some View {
        VStack(alignment: .leading, spacing: 0) {
            // Space for macOS traffic lights
            Spacer().frame(height: 36)

            HStack(spacing: 10) {
                AppEmblemView(size: 30)
                VStack(alignment: .leading, spacing: 1) {
                    Text("AsiWin")
                        .font(.system(size: 15, weight: .semibold))
                    Text("Windows 11 для Mac")
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                }
            }
            .padding(.horizontal, 18)
            .padding(.bottom, 26)

            // 6 Sequential Steps
            VStack(alignment: .leading, spacing: 14) {
                ForEach(WizardStep.allCases) { item in
                    stepRow(item)
                }
            }
            .padding(.horizontal, 18)

            Spacer()

            // Subtle Dev Trace Console toggle (⌘⌥D)
            Button {
                showDevTrace.toggle()
            } label: {
                HStack(spacing: 6) {
                    Image(systemName: "terminal")
                        .font(.system(size: 11))
                    Text("Dev Trace")
                        .font(.system(size: 11, weight: .medium))
                    Spacer()
                    Text("⌘⌥D")
                        .font(.system(size: 10, design: .monospaced))
                        .foregroundStyle(.tertiary)
                }
                .foregroundStyle(.secondary)
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .fill(Color.primary.opacity(0.04))
                        .overlay(
                            RoundedRectangle(cornerRadius: 7, style: .continuous)
                                .strokeBorder(Color.primary.opacity(0.07), lineWidth: 1)
                        )
                )
            }
            .buttonStyle(.plain)
            .keyboardShortcut("d", modifiers: [.command, .option])
            .help("Открыть консоль трассировки разработчика (⌘⌥D)")
            .padding(.horizontal, 14)
            .padding(.bottom, 14)
        }
        .frame(width: 218)
        .background(VisualEffectSurface(material: .sidebar, blendingMode: .behindWindow))
    }

    private func stepRow(_ item: WizardStep) -> some View {
        let isCompleted = item.rawValue < step.rawValue || (item == .installing && controller.installFinished && controller.installSucceeded)
        let isCurrent = item == step

        return HStack(spacing: 10) {
            ZStack {
                if isCompleted {
                    Image(systemName: "checkmark.circle.fill")
                        .font(.system(size: 15))
                        .foregroundStyle(AsiTheme.fluentBlue)
                } else if isCurrent {
                    Circle()
                        .fill(AsiTheme.fluentBlue)
                        .frame(width: 15, height: 15)
                        .overlay(
                            Circle()
                                .fill(.white)
                                .frame(width: 5, height: 5)
                        )
                } else {
                    Circle()
                        .strokeBorder(Color.secondary.opacity(0.35), lineWidth: 1.5)
                        .frame(width: 15, height: 15)
                }
            }

            Text(item.title)
                .font(.system(size: 13, weight: isCurrent ? .semibold : .regular))
                .foregroundStyle(isCurrent ? Color.primary : (isCompleted ? Color.primary.opacity(0.75) : Color.secondary))
        }
    }

    // MARK: - Right Content & Footer Bar

    private var rightPane: some View {
        VStack(spacing: 0) {
            Group {
                switch step {
                case .welcome:
                    WelcomeStepView(controller: controller)
                case .image:
                    ImageStepView(controller: controller)
                case .disk:
                    DiskPartitionBarView(controller: controller)
                case .configure:
                    ConfigureWindowsStepView(controller: controller)
                case .confirm:
                    ConfirmStepView(controller: controller)
                case .installing:
                    ProgressStepperView(
                        controller: controller,
                        onCopyToast: showToast
                    )
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .padding(.horizontal, 36)
            .padding(.top, 34)
            .padding(.bottom, 20)

            Divider()
            footerBar
        }
    }

    private var footerBar: some View {
        HStack {
            if step == .installing {
                if controller.isInstalling {
                    Button("Отменить") {
                        controller.cancelInstallation()
                    }
                    .controlSize(.large)
                }
            } else if step.rawValue > 0 {
                Button("Назад") {
                    withAnimation(.easeInOut(duration: 0.18)) {
                        step = WizardStep(rawValue: step.rawValue - 1) ?? .welcome
                    }
                }
                .controlSize(.large)
            }

            Spacer()

            switch step {
            case .welcome:
                Button("Продолжить") {
                    withAnimation(.easeInOut(duration: 0.18)) { step = .image }
                }
                .buttonStyle(.borderedProminent)
                .tint(AsiTheme.fluentBlue)
                .controlSize(.large)
                .disabled(controller.isScanning)

            case .image:
                Button("Продолжить") {
                    withAnimation(.easeInOut(duration: 0.18)) { step = .disk }
                }
                .buttonStyle(.borderedProminent)
                .tint(AsiTheme.fluentBlue)
                .controlSize(.large)
                .disabled(controller.selectedImage == nil)

            case .disk:
                Button("Продолжить") {
                    withAnimation(.easeInOut(duration: 0.18)) { step = .configure }
                }
                .buttonStyle(.borderedProminent)
                .tint(AsiTheme.fluentBlue)
                .controlSize(.large)
                .disabled(controller.partitionPlan == nil)

            case .configure:
                Button("Продолжить") {
                    withAnimation(.easeInOut(duration: 0.18)) { step = .confirm }
                }
                .buttonStyle(.borderedProminent)
                .tint(AsiTheme.fluentBlue)
                .controlSize(.large)
                .disabled(controller.hasAccountValidationErrors)

            case .confirm:
                Button(controller.options.mode == .dryRun ? "Запустить проверку" : "Установить") {
                    if controller.options.mode == .live {
                        showLiveConfirm = true
                    } else {
                        beginInstall()
                    }
                }
                .buttonStyle(.borderedProminent)
                .tint(AsiTheme.fluentBlue)
                .controlSize(.large)
                .disabled(!controller.canStartInstall)

            case .installing:
                if controller.installFinished {
                    Button("Готово") {
                        controller.resetToSetup()
                        withAnimation(.easeInOut(duration: 0.18)) { step = .welcome }
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(AsiTheme.fluentBlue)
                    .controlSize(.large)
                }
            }
        }
        .padding(.horizontal, 28)
        .frame(height: 60)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.45))
    }

    // MARK: - Actions

    private func beginInstall() {
        withAnimation(.easeInOut(duration: 0.2)) {
            step = .installing
        }
        Task {
            await controller.startInstallation()
        }
    }

    private func showToast(_ text: String) {
        withAnimation { toastMessage = text }
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.4) {
            withAnimation { toastMessage = nil }
        }
    }
}
