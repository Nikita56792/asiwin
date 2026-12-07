import SwiftUI
import AsiWinInstallerCore

struct ProgressStepperView: View {
    @ObservedObject var controller: InstallerController
    let onCopyToast: (String) -> Void

    var body: some View {
        VStack(spacing: 22) {
            Spacer(minLength: 4)

            if controller.installFinished {
                finishedView
            } else {
                runningView
            }

            Spacer(minLength: 4)
        }
    }

    // MARK: - Windows 11 Setup-Style Progress Hero

    private var runningView: some View {
        VStack(spacing: 22) {
            ZStack {
                Circle()
                    .stroke(Color.primary.opacity(0.08), lineWidth: 9)
                    .frame(width: 116, height: 116)
                Circle()
                    .trim(from: 0, to: max(0.02, min(1.0, controller.overallProgress)))
                    .stroke(AsiTheme.primaryGradient, style: StrokeStyle(lineWidth: 9, lineCap: .round))
                    .frame(width: 116, height: 116)
                    .rotationEffect(.degrees(-90))
                    .animation(.easeInOut(duration: 0.25), value: controller.overallProgress)

                Text("\(Int((controller.overallProgress * 100).rounded()))%")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
            }

            VStack(spacing: 6) {
                Text(controller.activeStage?.title ?? controller.statusHeadline)
                    .font(.system(size: 19, weight: .semibold))
                Text(controller.statusHeadline)
                    .font(.system(size: 13))
                    .foregroundStyle(.secondary)
            }

            // Compact 6-stage horizontal dots
            HStack(spacing: 14) {
                ForEach(controller.stageStates) { st in
                    VStack(spacing: 4) {
                        stageIcon(st.status)
                        Text(st.stage.shortTitle)
                            .font(.system(size: 10.5))
                            .foregroundStyle(st.status == .running ? .primary : .secondary)
                    }
                }
            }
            .padding(.top, 4)
        }
    }

    // MARK: - Clean Completion View

    private var finishedView: some View {
        VStack(spacing: 18) {
            Image(systemName: controller.installSucceeded ? "checkmark.circle.fill" : "xmark.octagon.fill")
                .font(.system(size: 54))
                .foregroundStyle(controller.installSucceeded ? AsiTheme.success : AsiTheme.danger)

            VStack(spacing: 6) {
                Text(
                    controller.installSucceeded
                        ? (controller.options.mode == .dryRun ? "Пробная проверка завершена" : "Windows 11 установлена")
                        : (controller.statusHeadline == "Установка отменена" ? "Установка отменена" : "Установка остановлена")
                )
                .font(.system(size: 22, weight: .bold))

                Text(
                    controller.installSucceeded
                        ? "Все 6 этапов пройдены без ошибок. Временный раздел ASIWIN_TMP удалится автоматически после установки Windows и вернёт место в macOS. Ниже — команда для 1TR."
                        : (controller.lastErrorMessage ?? "Во время установки возникла ошибка.")
                )
                .font(.system(size: 13))
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .frame(maxWidth: 480)
            }

            let autoRollbackSucceeded = (controller.lastErrorMessage?.contains("автоматически удалены") == true) ||
                (controller.lastErrorMessage?.contains("Автоматический откат выполнен") == true) ||
                (controller.lastErrorMessage?.contains("разделы macOS не затронуты") == true)

            if controller.installSucceeded && !controller.recoveryBootCommand.isEmpty {
                VStack(alignment: .leading, spacing: 8) {
                    Text("Однократная команда в macOS Recovery (1TR Terminal) — Macintosh HD остаётся на Full Security:")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(.secondary)
                    CopyableCodeBox(text: controller.oneCommand1TRInstruction) {
                        onCopyToast("Команда /Volumes/AsiWin/setup_1tr.sh скопирована")
                    }
                    Text("Скрипт выполнит авторизацию APFS Stub OS (/Volumes/AsiWin) и НЕ изменяет политику безопасности Macintosh HD:")
                        .font(.system(size: 10.5))
                        .foregroundStyle(.secondary)
                    CopyableCodeBox(text: controller.recoveryBootCommand) {
                        onCopyToast("Полная команда 1TR скопирована")
                    }
                }
                .frame(maxWidth: 540)
            } else if !controller.installSucceeded && !autoRollbackSucceeded && !controller.rollbackGuidance.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Откат разметки:")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(.secondary)
                    CopyableCodeBox(text: controller.rollbackGuidance.joined(separator: "\n")) {
                        onCopyToast("Инструкция отката скопирована")
                    }
                }
                .frame(maxWidth: 540)
            }
        }
    }

    @ViewBuilder
    private func stageIcon(_ status: StageStatus) -> some View {
        switch status {
        case .succeeded:
            Image(systemName: "checkmark.circle.fill")
                .font(.system(size: 15))
                .foregroundStyle(AsiTheme.success)
        case .running:
            ProgressView().controlSize(.mini).frame(width: 15, height: 15)
        case .warning:
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.system(size: 15))
                .foregroundStyle(AsiTheme.warning)
        case .failed:
            Image(systemName: "xmark.circle.fill")
                .font(.system(size: 15))
                .foregroundStyle(AsiTheme.danger)
        case .pending, .skipped:
            Circle()
                .strokeBorder(Color.secondary.opacity(0.3), lineWidth: 1.5)
                .frame(width: 14, height: 14)
        }
    }
}
