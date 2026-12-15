import SwiftUI
import AppKit
import UniformTypeIdentifiers
import AsiWinInstallerCore

// MARK: - Step 1: Welcome

struct WelcomeStepView: View {
    @ObservedObject var controller: InstallerController

    var body: some View {
        VStack(spacing: 22) {
            Spacer()

            AppEmblemView(size: 76)

            VStack(spacing: 8) {
                Text("Установка Windows 11 на Mac")
                    .font(.system(size: 26, weight: .bold))
                Text("Мастер автоматически подберёт место на диске, подготовит раздел и установит драйверы Apple Silicon.")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .frame(maxWidth: 460)
            }

            if controller.isScanning {
                HStack(spacing: 10) {
                    ProgressView().controlSize(.small)
                    Text("Определение оборудования Mac...")
                        .font(.system(size: 13))
                        .foregroundStyle(.secondary)
                }
                .padding(.top, 6)
            } else if let hw = controller.hardware {
                VStack(spacing: 10) {
                    HStack(spacing: 12) {
                        Image(systemName: "laptopcomputer")
                            .font(.system(size: 20))
                            .foregroundStyle(AsiTheme.fluentBlue)
                        VStack(alignment: .leading, spacing: 2) {
                            let boardTitle = hw.boardProfile?.marketingModel ?? hw.socProfile.marketingName
                            Text("\(boardTitle) (\(hw.modelIdentifier))")
                                .font(.system(size: 14, weight: .semibold))
                            let ramLabel: String = {
                                if let budget = hw.guestRAMBudget {
                                    return String(format: "%d ГБ ОЗУ (Win11: %.2f ГБ)", budget.hostRAMGiB, budget.guestRAMGiB)
                                }
                                return "\(ByteFormat.gib(hw.ramBytes)) ОЗУ"
                            }()
                            let screenNote = hw.boardProfile.map { " · \($0.screenWidth)×\($0.screenHeight) · \($0.speakerCount) дин." } ?? ""
                            Text("macOS \(hw.macOSVersion) · \(ramLabel)\(screenNote)")
                                .font(.system(size: 12))
                                .foregroundStyle(.secondary)
                        }
                        Spacer()
                        Image(systemName: controller.hasPreflightBlockers ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                            .font(.system(size: 18))
                            .foregroundStyle(controller.hasPreflightBlockers ? AsiTheme.warning : AsiTheme.success)
                    }
                    .padding(14)
                    .frame(maxWidth: 440)
                    .background(
                        RoundedRectangle(cornerRadius: 12, style: .continuous)
                            .fill(Color.primary.opacity(0.04))
                            .overlay(
                                RoundedRectangle(cornerRadius: 12, style: .continuous)
                                    .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                            )
                    )

                    if let assets = controller.assets {
                        HStack(spacing: 16) {
                            Label(
                                assets.bootBinValid ? "Загрузчик готов" : "Нет boot.bin",
                                systemImage: assets.bootBinValid ? "checkmark.circle" : "exclamationmark.circle"
                            )
                            Label(
                                "\(assets.signedDriverCount)/\(AssetInventory.expectedSignedDriverCount) драйверов",
                                systemImage: assets.hasCompleteDriverSet ? "checkmark.circle" : "exclamationmark.circle"
                            )
                            if assets.hasAnyVulkanIcd {
                                Label(assets.borealisVulkanIcdPresent ? "Borealis Vulkan" : "Vulkan ICD", systemImage: "checkmark.circle")
                            }
                            if assets.firmwarePackValid {
                                Label("Прошивки", systemImage: "checkmark.circle")
                            }
                        }
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                    }

                    if controller.detectedLeftoverResidue != nil {
                        LeftoverResidueBannerView(controller: controller)
                            .frame(maxWidth: 500)
                    } else if controller.detectedStagingPartition != nil {
                        StagingReclaimBannerView(controller: controller)
                            .frame(maxWidth: 500)
                    }
                }
            }

            Spacer()
        }
    }
}

// MARK: - Step 2: Select Windows Image (BalenaEtcher Style)

struct ImageStepView: View {
    @ObservedObject var controller: InstallerController
    @State private var isDropTargeted = false

    var body: some View {
        VStack(alignment: .leading, spacing: 18) {
            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Выберите образ Windows 11 ARM64")
                            .font(.system(size: 22, weight: .bold))
                        Text("Поддерживаются .iso, .wim, .esd, .qcow2 и .img — автопоиск или выбор вручную.")
                            .font(.system(size: 13))
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button {
                        openFilePicker()
                    } label: {
                        Label("Обзор…", systemImage: "folder")
                    }
                    .controlSize(.regular)
                }
            }

            // Clean BalenaEtcher-style drop target
            Button(action: openFilePicker) {
                VStack(spacing: 10) {
                    Image(systemName: controller.selectedImage != nil ? "opticaldiscdrive.fill" : "plus.circle.fill")
                        .font(.system(size: 32))
                        .foregroundStyle(isDropTargeted ? AsiTheme.fluentCyan : AsiTheme.fluentBlue)

                    if let selected = controller.selectedImage {
                        Text(selected.fileName)
                            .font(.system(size: 14, weight: .semibold))
                            .lineLimit(1)
                        Text("\(selected.kind.displayBadge) · \(ByteFormat.human(selected.fileSizeBytes)) · \(selected.isARM64Verified ? "ARM64" : "Проверьте архитектуру")")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                        Text("Нажмите, чтобы выбрать другой файл")
                            .font(.system(size: 11))
                            .foregroundStyle(AsiTheme.fluentBlue)
                    } else {
                        Text("Выбрать файл образа")
                            .font(.system(size: 14, weight: .semibold))
                        Text(".iso · .wim · .esd · .qcow2 · .img")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                    }
                }
                .frame(maxWidth: .infinity)
                .padding(.vertical, 22)
                .background(
                    RoundedRectangle(cornerRadius: 14, style: .continuous)
                        .fill(isDropTargeted ? AsiTheme.fluentBlue.opacity(0.08) : Color.primary.opacity(0.035))
                        .overlay(
                            RoundedRectangle(cornerRadius: 14, style: .continuous)
                                .strokeBorder(
                                    isDropTargeted ? AsiTheme.fluentBlue : Color.primary.opacity(0.12),
                                    style: StrokeStyle(lineWidth: 1.5, dash: [6, 4])
                                )
                        )
                )
            }
            .buttonStyle(.plain)
            .onDrop(of: [.fileURL], isTargeted: $isDropTargeted) { providers in
                handleDrop(providers)
            }

            // Auto-discovered images (compact clean list)
            if !controller.discoveredImages.isEmpty {
                VStack(alignment: .leading, spacing: 8) {
                    Text("Найденные образы")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.secondary)

                    ScrollView {
                        VStack(spacing: 6) {
                            ForEach(controller.discoveredImages.prefix(8)) { image in
                                let isSelected = controller.selectedImage?.id == image.id
                                Button {
                                    controller.selectDiscoveredImage(image)
                                } label: {
                                    HStack(spacing: 12) {
                                        Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                                            .font(.system(size: 16))
                                            .foregroundStyle(isSelected ? AsiTheme.fluentBlue : .secondary.opacity(0.5))

                                        VStack(alignment: .leading, spacing: 2) {
                                            HStack(spacing: 6) {
                                                Text(image.fileName)
                                                    .font(.system(size: 13, weight: .medium))
                                                    .lineLimit(1)
                                                if image.isRecommended {
                                                    Text("Рекомендуемый")
                                                        .font(.system(size: 10, weight: .semibold))
                                                        .foregroundStyle(AsiTheme.fluentBlue)
                                                        .padding(.horizontal, 6)
                                                        .padding(.vertical, 2)
                                                        .background(AsiTheme.fluentBlue.opacity(0.12), in: Capsule())
                                                }
                                            }
                                            Text("\(image.kind.displayBadge) · \(ByteFormat.human(image.fileSizeBytes))")
                                                .font(.system(size: 11.5))
                                                .foregroundStyle(.secondary)
                                        }
                                        Spacer()
                                    }
                                    .padding(.horizontal, 12)
                                    .padding(.vertical, 9)
                                    .background(
                                        RoundedRectangle(cornerRadius: 10, style: .continuous)
                                            .fill(isSelected ? AsiTheme.fluentBlue.opacity(0.08) : Color.primary.opacity(0.03))
                                            .overlay(
                                                RoundedRectangle(cornerRadius: 10, style: .continuous)
                                                    .strokeBorder(isSelected ? AsiTheme.fluentBlue.opacity(0.45) : Color.clear, lineWidth: 1)
                                            )
                                    )
                                }
                                .buttonStyle(.plain)
                            }
                        }
                    }
                }
            }

            if let selected = controller.selectedImage, selected.editions.count > 1 {
                HStack {
                    Text("Редакция Windows:")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(.secondary)
                    Picker("", selection: $controller.options.selectedWimIndex) {
                        ForEach(selected.editions) { edition in
                            Text(edition.name).tag(edition.index)
                        }
                    }
                    .labelsHidden()
                    .frame(maxWidth: 260)
                    .onChange(of: controller.options.selectedWimIndex) { _, _ in
                        controller.recomputePlanAndPreflight()
                    }
                }
            }

            Spacer(minLength: 0)
        }
    }

    private func openFilePicker() {
        let panel = NSOpenPanel()
        panel.title = "Выберите образ Windows 11 ARM64"
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [
            UTType(filenameExtension: "iso") ?? .data,
            UTType(filenameExtension: "wim") ?? .data,
            UTType(filenameExtension: "esd") ?? .data,
            UTType(filenameExtension: "qcow2") ?? .data,
            UTType(filenameExtension: "img") ?? .diskImage
        ]
        if panel.runModal() == .OK, let url = panel.url {
            Task { await controller.selectImage(url: url) }
        }
    }

    private func handleDrop(_ providers: [NSItemProvider]) -> Bool {
        guard let provider = providers.first(where: { $0.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) }) else {
            return false
        }
        provider.loadItem(forTypeIdentifier: UTType.fileURL.identifier, options: nil) { item, _ in
            guard let data = item as? Data,
                  let url = URL(dataRepresentation: data, relativeTo: nil) else { return }
            Task { @MainActor in
                await controller.selectImage(url: url)
            }
        }
        return true
    }
}

// MARK: - Step 5: Clean Summary & Confirmation

struct ConfirmStepView: View {
    @ObservedObject var controller: InstallerController

    private var setupConfig: WindowsSetupConfig {
        controller.windowsSetupConfig
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Всё готово к установке")
                        .font(.system(size: 22, weight: .bold))
                    Text("Проверьте параметры перед запуском. Все драйверы, прошивки и настройки Windows установятся автоматически.")
                        .font(.system(size: 13))
                        .foregroundStyle(.secondary)
                }

                // Clean summary card (Image, Disk, Boot Profile, Account, Localization/BitLocker, Drivers)
                VStack(spacing: 0) {
                    summaryRow(
                        icon: "opticaldiscdrive",
                        label: "Образ",
                        value: controller.selectedImage?.fileName ?? "Не выбран"
                    )
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: "macbook",
                        label: "Целевой том",
                        value: targetVolumeSummary
                    )
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: "internaldrive",
                        label: "Разметка",
                        value: partitionSummary
                    )
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: controller.bootProfile.sfSymbol,
                        label: "Профиль загрузки",
                        value: bootProfileSummary
                    )
                    Divider().padding(.leading, 40)
                    accountSummaryRow
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: "keyboard",
                        label: "Компьютер и ввод",
                        value: computerAndKeyboardSummary
                    )
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: "lock.shield",
                        label: "BitLocker",
                        value: setupConfig.bitLockerPolicy.displayTitle
                    )
                    Divider().padding(.leading, 40)
                    summaryRow(
                        icon: "shippingbox",
                        label: "Автоустановка",
                        value: "\(AssetInventory.expectedSignedDriverCount) драйверов Apple Silicon (вкл. AppleBt, AppleMedia+MFT, AppleAne) · AppleAgxWddm/Borealis UMDs · Прошивки · BootGuard · Авто-возврат ASIWIN_TMP"
                    )
                }
                .background(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .fill(Color.primary.opacity(0.035))
                        .overlay(
                            RoundedRectangle(cornerRadius: 12, style: .continuous)
                                .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                        )
                )

                // Clean Mode Selector
                VStack(alignment: .leading, spacing: 8) {
                    Text("Режим")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.secondary)

                    Picker("", selection: $controller.options.mode) {
                        Text("Пробная проверка (без записи)").tag(ExecutionMode.dryRun)
                        Text("Установить на диск").tag(ExecutionMode.live)
                    }
                    .pickerStyle(.segmented)
                    .labelsHidden()
                    .onChange(of: controller.options.mode) { _, _ in
                        controller.recomputePlanAndPreflight()
                    }

                    Text(
                        controller.options.mode == .dryRun
                            ? "Проверит совместимость, образ и разметку диска без внесения изменений."
                            : "Безопасно сожмёт раздел macOS и установит Windows 11 после подтверждения."
                    )
                    .font(.system(size: 12))
                    .foregroundStyle(.secondary)
                }

                if controller.hasAccountValidationErrors {
                    HStack(spacing: 8) {
                        Image(systemName: "exclamationmark.octagon.fill")
                            .foregroundStyle(AsiTheme.danger)
                        Text(controller.accountValidationErrors.map(\.message).joined(separator: " "))
                            .font(.system(size: 12))
                            .lineLimit(2)
                        Spacer()
                    }
                    .padding(11)
                    .background(AsiTheme.danger.opacity(0.08), in: RoundedRectangle(cornerRadius: 9))
                } else if let blocker = controller.preflightChecks.first(where: { $0.severity == .blocker }) {
                    HStack(spacing: 8) {
                        Image(systemName: "exclamationmark.octagon.fill")
                            .foregroundStyle(AsiTheme.danger)
                        Text(blocker.detail.isEmpty ? blocker.title : blocker.detail)
                            .font(.system(size: 12))
                            .lineLimit(2)
                        Spacer()
                    }
                    .padding(11)
                    .background(AsiTheme.danger.opacity(0.08), in: RoundedRectangle(cornerRadius: 9))
                }
            }
            .padding(.bottom, 6)
        }
    }

    private var targetVolumeSummary: String {
        guard let disk = controller.selectedContainer else { return "Не определён" }
        return "\(disk.volumeName) (\(disk.apfsPhysicalStore), свободно \(ByteFormat.gib(disk.freeBytes)))"
    }

    private var partitionSummary: String {
        guard let plan = controller.partitionPlan else { return "Недостаточно свободного места" }
        let espMiB = plan.winEspBytes / SafetyPolicy.mibBytes
        let vaultSummary: String = plan.el2VaultBytes > 0
            ? " + \(plan.el2VaultVolumeName) \(plan.el2VaultBytes / SafetyPolicy.mibBytes) МБ (fTPM/NVRAM)"
            : ""
        return "\(plan.stagingVolumeName) \(ByteFormat.gib(plan.stagingBytes)) (временный) + WINESP \(espMiB) МБ (A/B слоты)\(vaultSummary) + WIN11 \(ByteFormat.gib(plan.win11Bytes)) (4Kn NTFS) + \(plan.stubOsVolumeName) \(ByteFormat.gib(plan.stubOsBytes)) (APFS Stub). Остаток macOS: \(ByteFormat.gib(plan.macOSRemainingFreeBytes))"
    }

    private var bootProfileSummary: String {
        let profile = controller.bootProfile
        let fallbackNote = profile.requiresThinEl2FallbackBcdEntry ? " · BCD fallback {asiwin-thin-el2}" : ""
        return "\(profile.displayTitle) · WIN_FLAGS \(controller.options.resolvedWinFlagsHex) · hypervisor=\(profile.bcdHypervisorLaunchType)\(fallbackNote)"
    }

    private var computerAndKeyboardSummary: String {
        let layouts = setupConfig.keyboardLayouts.map(\.shortCode).joined(separator: ", ")
        return "ПК: \(setupConfig.computerName) · Локаль: \(setupConfig.locale) · Раскладки: \(layouts.isEmpty ? "US" : layouts)"
    }

    private var accountSummaryRow: some View {
        let displayDiffers = !setupConfig.displayName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty &&
            setupConfig.effectiveDisplayName != setupConfig.username.trimmingCharacters(in: .whitespacesAndNewlines)
        let userLabel = displayDiffers
            ? "\(setupConfig.username) (\(setupConfig.effectiveDisplayName))"
            : setupConfig.username
        let hasPassword = setupConfig.hasPasswordConfigured

        return HStack(spacing: 12) {
            Image(systemName: "person.crop.circle")
                .font(.system(size: 15))
                .foregroundStyle(AsiTheme.fluentBlue)
                .frame(width: 22)
            Text("Учётная запись")
                .font(.system(size: 13, weight: .medium))
                .foregroundStyle(.secondary)
                .frame(width: 118, alignment: .leading)
            HStack(spacing: 8) {
                Text(userLabel)
                    .font(.system(size: 13))
                    .lineLimit(1)
                Text(hasPassword ? "Пароль задан" : "Без пароля")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(hasPassword ? AsiTheme.success : .secondary)
                    .padding(.horizontal, 7)
                    .padding(.vertical, 2)
                    .background(
                        (hasPassword ? AsiTheme.success : Color.secondary).opacity(0.12),
                        in: Capsule()
                    )
            }
            Spacer()
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
    }

    private func summaryRow(icon: String, label: String, value: String) -> some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: icon)
                .font(.system(size: 15))
                .foregroundStyle(AsiTheme.fluentBlue)
                .frame(width: 22)
                .padding(.top, 1)
            Text(label)
                .font(.system(size: 13, weight: .medium))
                .foregroundStyle(.secondary)
                .frame(width: 118, alignment: .leading)
            Text(value)
                .font(.system(size: 13))
                .lineLimit(3)
                .fixedSize(horizontal: false, vertical: true)
            Spacer()
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
    }
}
