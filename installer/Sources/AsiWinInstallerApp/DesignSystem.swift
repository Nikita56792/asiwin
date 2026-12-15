import SwiftUI
import AppKit
import AsiWinInstallerCore

enum WizardStep: Int, CaseIterable, Identifiable {
    case welcome = 0
    case image = 1
    case disk = 2
    case configure = 3
    case confirm = 4
    case installing = 5

    var id: Int { rawValue }

    var title: String {
        switch self {
        case .welcome: return "Приветствие"
        case .image: return "Образ Windows"
        case .disk: return "Место на диске"
        case .configure: return "Профиль и аккаунт"
        case .confirm: return "Подтверждение"
        case .installing: return "Установка"
        }
    }
}

enum AsiTheme {
    static let fluentBlue = Color(red: 0.00, green: 0.47, blue: 0.83)
    static let fluentCyan = Color(red: 0.22, green: 0.74, blue: 0.97)
    static let macIndigo = Color(red: 0.35, green: 0.34, blue: 0.84)
    static let vaultTeal = Color(red: 0.08, green: 0.66, blue: 0.62)
    static let success = Color(red: 0.16, green: 0.72, blue: 0.42)
    static let warning = Color(red: 0.92, green: 0.62, blue: 0.12)
    static let stagingAmber = Color(red: 0.95, green: 0.60, blue: 0.15)
    static let danger = Color(red: 0.90, green: 0.28, blue: 0.26)

    static let primaryGradient = LinearGradient(
        colors: [fluentBlue, fluentCyan],
        startPoint: .topLeading,
        endPoint: .bottomTrailing
    )
}

struct VisualEffectSurface: NSViewRepresentable {
    let material: NSVisualEffectView.Material
    let blendingMode: NSVisualEffectView.BlendingMode

    init(
        material: NSVisualEffectView.Material = .sidebar,
        blendingMode: NSVisualEffectView.BlendingMode = .behindWindow
    ) {
        self.material = material
        self.blendingMode = blendingMode
    }

    func makeNSView(context: Context) -> NSVisualEffectView {
        let view = NSVisualEffectView()
        view.material = material
        view.blendingMode = blendingMode
        view.state = .active
        return view
    }

    func updateNSView(_ nsView: NSVisualEffectView, context: Context) {
        nsView.material = material
        nsView.blendingMode = blendingMode
    }
}

struct AppEmblemView: View {
    var size: CGFloat = 32

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: size * 0.26, style: .continuous)
                .fill(
                    LinearGradient(
                        colors: [Color(red: 0.10, green: 0.14, blue: 0.30), AsiTheme.fluentBlue],
                        startPoint: .topLeading,
                        endPoint: .bottomTrailing
                    )
                )
            VStack(spacing: size * 0.06) {
                HStack(spacing: size * 0.06) {
                    RoundedRectangle(cornerRadius: size * 0.05).fill(.white.opacity(0.95))
                    RoundedRectangle(cornerRadius: size * 0.05).fill(.white.opacity(0.85))
                }
                HStack(spacing: size * 0.06) {
                    RoundedRectangle(cornerRadius: size * 0.05).fill(.white.opacity(0.85))
                    RoundedRectangle(cornerRadius: size * 0.05).fill(AsiTheme.fluentCyan)
                }
            }
            .padding(size * 0.22)
        }
        .frame(width: size, height: size)
        .shadow(color: AsiTheme.fluentBlue.opacity(0.28), radius: 6, y: 2)
    }
}

struct CopyableCodeBox: View {
    let text: String
    var onCopy: (() -> Void)? = nil
    @State private var copied = false

    var body: some View {
        HStack(spacing: 10) {
            Text(text)
                .font(.system(size: 11.5, design: .monospaced))
                .textSelection(.enabled)
                .lineLimit(3)
                .frame(maxWidth: .infinity, alignment: .leading)

            Button {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(text, forType: .string)
                copied = true
                onCopy?()
                DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) {
                    copied = false
                }
            } label: {
                Image(systemName: copied ? "checkmark" : "doc.on.doc")
                    .font(.system(size: 12, weight: .medium))
            }
            .buttonStyle(.borderless)
            .help("Скопировать")
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .background(
            RoundedRectangle(cornerRadius: 8, style: .continuous)
                .fill(Color.primary.opacity(0.05))
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                )
        )
    }
}

struct StagingReclaimBannerView: View {
    @ObservedObject var controller: InstallerController
    @State private var showDryRunPreview = false

    var body: some View {
        if let staging = controller.detectedStagingPartition {
            VStack(alignment: .leading, spacing: 10) {
                HStack(spacing: 10) {
                    Image(systemName: staging.completionMarkerPresent ? "checkmark.seal.fill" : "externaldrive.badge.timemachine")
                        .font(.system(size: 18))
                        .foregroundStyle(staging.completionMarkerPresent ? AsiTheme.success : AsiTheme.stagingAmber)

                    VStack(alignment: .leading, spacing: 2) {
                        Text(
                            staging.completionMarkerPresent
                                ? "Установка Windows завершена — можно вернуть \(ByteFormat.gib(staging.sizeBytes)) в macOS"
                                : "Обнаружен временный раздел \(staging.volumeName) (\(ByteFormat.gib(staging.sizeBytes)))"
                        )
                        .font(.system(size: 12.5, weight: .semibold))

                        Text("Раздел \(staging.deviceIdentifier) → возврат в APFS \(staging.apfsPhysicalStore). Разделы macOS, WINESP, ASIWIN_EL2_VAULT и WIN11 не затрагиваются.")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }

                HStack(spacing: 10) {
                    Button {
                        Task {
                            await controller.reclaimStagingPartition(dryRun: false)
                        }
                    } label: {
                        if controller.isReclaimingStaging {
                            HStack(spacing: 6) {
                                ProgressView().controlSize(.mini)
                                Text("Возврат места…")
                            }
                        } else {
                            Text("Удалить временный раздел и вернуть место в macOS")
                        }
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(staging.completionMarkerPresent ? AsiTheme.success : AsiTheme.stagingAmber)
                    .controlSize(.small)
                    .disabled(controller.isReclaimingStaging)

                    Button("Предпросмотр (Dry-Run)") {
                        controller.previewReclaimStaging()
                        showDryRunPreview.toggle()
                    }
                    .controlSize(.small)
                    .disabled(controller.isReclaimingStaging)

                    Spacer()
                }

                if let status = controller.reclaimStatusMessage, !status.isEmpty {
                    Text(status)
                        .font(.system(size: 11, design: showDryRunPreview ? .monospaced : .default))
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                        .padding(8)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(Color.primary.opacity(0.04), in: RoundedRectangle(cornerRadius: 7))
                }
            }
            .padding(12)
            .background(
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                    .fill((staging.completionMarkerPresent ? AsiTheme.success : AsiTheme.stagingAmber).opacity(0.08))
                    .overlay(
                        RoundedRectangle(cornerRadius: 11, style: .continuous)
                            .strokeBorder((staging.completionMarkerPresent ? AsiTheme.success : AsiTheme.stagingAmber).opacity(0.32), lineWidth: 1)
                    )
            )
        }
    }
}

struct LeftoverResidueBannerView: View {
    @ObservedObject var controller: InstallerController

    var body: some View {
        if let residue = controller.detectedLeftoverResidue {
            VStack(alignment: .leading, spacing: 10) {
                HStack(spacing: 10) {
                    Image(systemName: "arrow.uturn.backward.circle.fill")
                        .font(.system(size: 19))
                        .foregroundStyle(AsiTheme.warning)

                    VStack(alignment: .leading, spacing: 2) {
                        Text("Найдены остатки прошлой установки: можно вернуть +\(ByteFormat.gib(residue.totalReclaimableBytes))")
                            .font(.system(size: 12.5, weight: .semibold))

                        Text("\(residue.summaryDescription). При запуске установки они очистятся автоматически, или вы можете вернуть место в macOS прямо сейчас.")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }

                HStack(spacing: 10) {
                    Button {
                        Task {
                            await controller.cleanupPreviousInstallResidue(dryRun: false)
                        }
                    } label: {
                        if controller.isCleaningResidue {
                            HStack(spacing: 6) {
                                ProgressView().controlSize(.mini)
                                Text("Возврат места в macOS…")
                            }
                        } else {
                            Text("Очистить остатки и вернуть +\(ByteFormat.gib(residue.totalReclaimableBytes)) в macOS")
                        }
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(AsiTheme.warning)
                    .controlSize(.small)
                    .disabled(controller.isCleaningResidue || controller.isInstalling)

                    Spacer()
                }

                if let status = controller.residueStatusMessage, !status.isEmpty {
                    Text(status)
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                        .padding(8)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(Color.primary.opacity(0.04), in: RoundedRectangle(cornerRadius: 7))
                }
            }
            .padding(12)
            .background(
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                    .fill(AsiTheme.warning.opacity(0.09))
                    .overlay(
                        RoundedRectangle(cornerRadius: 11, style: .continuous)
                            .strokeBorder(AsiTheme.warning.opacity(0.35), lineWidth: 1)
                    )
            )
        }
    }
}
