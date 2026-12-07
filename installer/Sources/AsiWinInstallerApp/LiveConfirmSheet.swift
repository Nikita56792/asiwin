import SwiftUI
import AsiWinInstallerCore

struct LiveConfirmSheet: View {
    @ObservedObject var controller: InstallerController
    let onCancel: () -> Void
    let onConfirm: () -> Void

    @State private var confirmationText = ""

    private var isConfirmed: Bool {
        confirmationText.trimmingCharacters(in: .whitespacesAndNewlines) == "INSTALL WIN11"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 18) {
            HStack(spacing: 12) {
                Image(systemName: "exclamationmark.triangle.fill")
                    .font(.system(size: 26))
                    .foregroundStyle(AsiTheme.warning)
                VStack(alignment: .leading, spacing: 2) {
                    Text("Подтверждение реальной записи на SSD")
                        .font(.system(size: 16, weight: .bold))
                    Text("Контейнер macOS APFS будет безопасно сжат; разделы macOS не удаляются.")
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                }
            }

            if let plan = controller.partitionPlan {
                VStack(alignment: .leading, spacing: 6) {
                    Text("• Целевой том: \(plan.targetVolumeName) (\(plan.apfsPhysicalStore))")
                    Text("• Сжатие APFS: \(ByteFormat.gib(plan.currentContainerBytes)) → \(ByteFormat.gib(plan.targetMacOSContainerBytes))")
                    Text("• Новые разделы: \(plan.stagingVolumeName) \(ByteFormat.gib(plan.stagingBytes)) (ExFAT, временный) + WINESP 300 МБ (EFI) + WIN11 \(ByteFormat.gib(plan.win11Bytes)) (4Kn NTFS) + \(plan.stubOsVolumeName) \(ByteFormat.gib(plan.stubOsBytes)) (APFS Stub OS)")
                    Text("• Резерв macOS: \(ByteFormat.gib(plan.macOSRemainingFreeBytes)) свободно (>= 25 ГБ); после авто-возврата \(plan.stagingVolumeName): \(ByteFormat.gib(plan.macOSFreeAfterReclaimBytes))")
                }
                .font(.system(size: 12.5))
                .padding(12)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(Color.primary.opacity(0.04), in: RoundedRectangle(cornerRadius: 9))
            }

            VStack(alignment: .leading, spacing: 6) {
                Text("Введите INSTALL WIN11 для продолжения:")
                    .font(.system(size: 12, weight: .semibold))
                TextField("INSTALL WIN11", text: $confirmationText)
                    .textFieldStyle(.roundedBorder)
                    .font(.system(size: 13, design: .monospaced))
            }

            HStack {
                Button("Отмена", action: onCancel)
                    .keyboardShortcut(.cancelAction)
                Spacer()
                Button("Установить Windows 11", action: onConfirm)
                    .buttonStyle(.borderedProminent)
                    .tint(AsiTheme.fluentBlue)
                    .disabled(!isConfirmed)
            }
        }
        .padding(24)
        .frame(width: 460)
    }
}
