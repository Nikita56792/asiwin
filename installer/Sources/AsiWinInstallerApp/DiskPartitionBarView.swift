import SwiftUI
import AsiWinInstallerCore

struct DiskPartitionBarView: View {
    @ObservedObject var controller: InstallerController

    private var selectedVolumeBinding: Binding<String> {
        Binding(
            get: {
                controller.selectedContainer?.id ?? ""
            },
            set: { newId in
                if let match = controller.availableContainers.first(where: { $0.id == newId }) {
                    controller.selectTargetContainer(match)
                }
            }
        )
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Том и разметка диска")
                        .font(.system(size: 22, weight: .bold))
                    Text("Выберите целевой том APFS и размер раздела Windows 11. Резерв macOS >= 25 ГБ защищён автоматически.")
                        .font(.system(size: 13))
                        .foregroundStyle(.secondary)
                }

                // Target Volume Selector (all eligible APFS containers, defaulting to internal Macintosh HD)
                if !controller.availableContainers.isEmpty {
                    VStack(alignment: .leading, spacing: 8) {
                        HStack {
                            Text("Целевой том macOS (APFS)")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(.secondary)
                            Spacer()
                            if let disk = controller.selectedContainer {
                                Text(disk.isInternal ? "Внутренний SSD" : "Внешний / образ APFS")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundStyle(disk.isInternal ? AsiTheme.fluentBlue : .secondary)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                                    .background((disk.isInternal ? AsiTheme.fluentBlue : Color.secondary).opacity(0.12), in: Capsule())
                            }
                        }

                        HStack(spacing: 12) {
                            Image(systemName: (controller.selectedContainer?.isInternal ?? true) ? "internaldrive.fill" : "externaldrive.fill")
                                .font(.system(size: 18))
                                .foregroundStyle(AsiTheme.fluentBlue)

                            Picker("", selection: selectedVolumeBinding) {
                                ForEach(controller.availableContainers) { container in
                                    Text(containerLabel(container)).tag(container.id)
                                }
                            }
                            .labelsHidden()
                            .frame(maxWidth: .infinity, alignment: .leading)
                        }
                        .padding(.horizontal, 12)
                        .padding(.vertical, 9)
                        .background(
                            RoundedRectangle(cornerRadius: 10, style: .continuous)
                                .fill(Color.primary.opacity(0.035))
                                .overlay(
                                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                                        .strokeBorder(Color.primary.opacity(0.09), lineWidth: 1)
                                )
                        )
                    }
                }

                if controller.detectedLeftoverResidue != nil {
                    LeftoverResidueBannerView(controller: controller)
                } else if controller.detectedStagingPartition != nil {
                    StagingReclaimBannerView(controller: controller)
                }

                if let disk = controller.selectedContainer, let plan = controller.partitionPlan {
                    // Big clean selected size header
                    HStack(alignment: .firstTextBaseline) {
                        Text("\(Int(controller.options.windowsSizeGiB.rounded())) ГБ")
                            .font(.system(size: 32, weight: .bold, design: .rounded))
                            .foregroundStyle(AsiTheme.fluentBlue)

                        Text("для Windows 11")
                            .font(.system(size: 14))
                            .foregroundStyle(.secondary)

                        Spacer()

                        Button("Автовыбор") {
                            controller.autoSelectOptimalPartition()
                        }
                        .controlSize(.regular)
                    }

                    // 5-segment proportional disk bar (macOS used | macOS free | ASIWIN_TMP | WINESP + VAULT | WIN11 + AsiWin Stub)
                    let winEspMiB = plan.winEspBytes / SafetyPolicy.mibBytes
                    let el2VaultMiB = plan.el2VaultBytes / SafetyPolicy.mibBytes
                    VStack(spacing: 10) {
                        GeometryReader { geo in
                            let total = max(1.0, Double(disk.effectiveTotalBytesAfterCleanup))
                            let gaps: CGFloat = 8 // 4 gaps * 2pt
                            let usableWidth = max(72, geo.size.width - gaps)

                            let rawUsed = usableWidth * (Double(disk.usedBytes) / total)
                            let rawFree = usableWidth * (Double(plan.macOSRemainingFreeBytes) / total)
                            let rawStage = usableWidth * (Double(plan.stagingBytes) / total)
                            let rawBootVault = usableWidth * (Double(plan.winEspBytes + plan.el2VaultBytes) / total)
                            let rawWin = usableWidth * (Double(plan.win11Bytes + plan.stubOsBytes) / total)

                            let usedW = max(12, rawUsed)
                            let freeW = max(18, rawFree)
                            let stageW = max(22, rawStage)
                            let bootVaultW = max(14, rawBootVault)
                            let winW = max(28, rawWin)
                            let scale = usableWidth / max(1, usedW + freeW + stageW + bootVaultW + winW)

                            let bootVaultHelp = plan.el2VaultBytes > 0
                                ? "WINESP (\(winEspMiB) МБ, A/B слоты) + \(plan.el2VaultVolumeName) (\(el2VaultMiB) МБ, fTPM/NVRAM)"
                                : "WINESP (\(winEspMiB) МБ, A/B слоты)"

                            HStack(spacing: 2) {
                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                    .fill(AsiTheme.macIndigo.opacity(0.85))
                                    .frame(width: max(8, usedW * scale))
                                    .help("macOS занято: \(ByteFormat.gib(disk.usedBytes))")

                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                    .fill(Color.secondary.opacity(0.24))
                                    .frame(width: max(8, freeW * scale))
                                    .help("macOS свободно (резерв >= 25 ГБ): \(ByteFormat.gib(plan.macOSRemainingFreeBytes))")

                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                    .fill(AsiTheme.stagingAmber)
                                    .frame(width: max(14, stageW * scale))
                                    .help("\(plan.stagingVolumeName) (\(ByteFormat.gib(plan.stagingBytes)), сразу после macOS) — временный раздел, удалится автоматически после установки")

                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                    .fill(AsiTheme.vaultTeal)
                                    .frame(width: max(10, bootVaultW * scale))
                                    .help(bootVaultHelp)

                                RoundedRectangle(cornerRadius: 6, style: .continuous)
                                    .fill(AsiTheme.primaryGradient)
                                    .frame(width: max(18, winW * scale))
                                    .help("WIN11 \(ByteFormat.gib(plan.win11Bytes)) (4Kn NTFS) + \(plan.stubOsVolumeName) \(ByteFormat.gib(plan.stubOsBytes)) (APFS Stub)")
                            }
                        }
                        .frame(height: 28)

                        // Clean 2-column legend reflecting WINESP (512 MiB A/B) & ASIWIN_EL2_VAULT (64 MiB fTPM/NVRAM)
                        LazyVGrid(
                            columns: [GridItem(.flexible(), alignment: .leading), GridItem(.flexible(), alignment: .leading)],
                            alignment: .leading,
                            spacing: 6
                        ) {
                            legendDot(AsiTheme.macIndigo.opacity(0.85), "macOS занято (\(ByteFormat.gib(disk.usedBytes)))")
                            legendDot(Color.secondary.opacity(0.4), "macOS свободно (\(ByteFormat.gib(plan.macOSRemainingFreeBytes)))")
                            legendDot(AsiTheme.stagingAmber, "\(plan.stagingVolumeName) (\(ByteFormat.gib(plan.stagingBytes)) · временный)")
                            legendDot(AsiTheme.vaultTeal, "WINESP (\(winEspMiB) МБ, A/B слоты)")
                            if plan.el2VaultBytes > 0 {
                                legendDot(AsiTheme.vaultTeal.opacity(0.7), "\(plan.el2VaultVolumeName) (\(el2VaultMiB) МБ, fTPM/NVRAM)")
                            }
                            legendDot(AsiTheme.fluentBlue, "WIN11 (\(ByteFormat.gib(plan.win11Bytes))) + \(plan.stubOsVolumeName) (\(ByteFormat.gib(plan.stubOsBytes)))")
                        }
                        .font(.system(size: 11.5))
                        .foregroundStyle(.secondary)

                        // Auto-reclaim explanation note
                        HStack(spacing: 8) {
                            Image(systemName: "arrow.triangle.2.circlepath.circle.fill")
                                .font(.system(size: 14))
                                .foregroundStyle(AsiTheme.stagingAmber)
                            Text("\(plan.stagingVolumeName) (\(ByteFormat.gib(plan.stagingBytes))) автоматически удалится после установки и вернёт место в macOS (после возврата: \(ByteFormat.gib(plan.macOSFreeAfterReclaimBytes)) свободно).")
                                .font(.system(size: 11.5))
                                .foregroundStyle(.secondary)
                        }
                        .padding(.horizontal, 10)
                        .padding(.vertical, 8)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(AsiTheme.stagingAmber.opacity(0.08), in: RoundedRectangle(cornerRadius: 8))
                    }

                    // Single clean slider
                    if controller.maxSafeWindowsGiB > controller.minSafeWindowsGiB {
                        VStack(spacing: 6) {
                            Slider(
                                value: $controller.options.windowsSizeGiB,
                                in: controller.minSafeWindowsGiB...controller.maxSafeWindowsGiB,
                                step: 1
                            )
                            .tint(AsiTheme.fluentBlue)
                            .onChange(of: controller.options.windowsSizeGiB) { _, _ in
                                controller.recomputePlanAndPreflight()
                            }

                            HStack {
                                Text("\(Int(controller.minSafeWindowsGiB)) ГБ")
                                Spacer()
                                Text("Безопасный резерв macOS ≥ 25 ГБ сохранён")
                                    .foregroundStyle(AsiTheme.success)
                                Spacer()
                                Text("\(Int(controller.maxSafeWindowsGiB)) ГБ")
                            }
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                        }
                    }
                } else {
                    let stagingNeeded = controller.currentStagingBytes
                    let vaultBytes = controller.options.provisionEl2Vault ? PartitionPlan.defaultEl2VaultBytes : 0
                    let stubBytes = PartitionPlan.recommendedStubOsBytes(forMacOSVersion: controller.hardware?.macOSVersion)
                    let minCarve = PartitionPlan.minWindowsSizeBytes + PartitionPlan.defaultWinEspBytes + vaultBytes + stagingNeeded + stubBytes
                    let minTotal = minCarve + PartitionPlan.minMacOSFreeReserveBytes
                    let apfsPinned = (controller.selectedContainer?.effectiveFreeBytesAfterCleanup ?? 0) >= minTotal &&
                        (controller.selectedContainer?.physicalShrinkableBytes ?? minCarve) < minCarve
                    VStack(spacing: 10) {
                        Image(systemName: "externaldrive.badge.exclamationmark")
                            .font(.system(size: 32))
                            .foregroundStyle(AsiTheme.warning)
                        Text(apfsPinned ? "APFS временно блокирует сжатие диска" : "Недостаточно свободного места на выбранном томе")
                            .font(.system(size: 15, weight: .semibold))
                        if apfsPinned, let disk = controller.selectedContainer, let phys = disk.physicalShrinkableBytes {
                            Text("Логически свободно \(ByteFormat.gib(disk.effectiveFreeBytesAfterCleanup)), но APFS сейчас даёт сжать том только на \(ByteFormat.gib(phys)) (обычно из-за локальных снимков Time Machine или очищаемого кэша). Выполните в Терминале: tmutil thinlocalsnapshots / 50000000000 4")
                                .font(.system(size: 12.5))
                                .foregroundStyle(.secondary)
                                .multilineTextAlignment(.center)
                                .frame(maxWidth: 460)
                                .textSelection(.enabled)
                        } else {
                            Text("Требуется минимум \(ByteFormat.gib(minTotal)) свободного пространства (40 ГБ WIN11 + 512 МБ WINESP (A/B слоты) + 64 МБ ASIWIN_EL2_VAULT (fTPM/NVRAM) + \(ByteFormat.gib(stagingNeeded)) ASIWIN_TMP + \(ByteFormat.gib(stubBytes)) AsiWin Stub + 25 ГБ обязательный резерв macOS).")
                                .font(.system(size: 12.5))
                                .foregroundStyle(.secondary)
                                .multilineTextAlignment(.center)
                                .frame(maxWidth: 460)
                        }
                    }
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 24)
                }
            }
            .padding(.bottom, 6)
        }
    }

    private func containerLabel(_ container: DiskContainerInfo) -> String {
        let kind = container.isInternal ? "внутр." : "APFS"
        if container.reclaimableResidueBytes > 0 {
            return "\(container.volumeName) (\(container.apfsPhysicalStore), \(kind)) — свободно \(ByteFormat.gib(container.freeBytes)) (+\(ByteFormat.gib(container.reclaimableResidueBytes)) из прошлой установки)"
        }
        return "\(container.volumeName) (\(container.apfsPhysicalStore), \(kind)) — свободно \(ByteFormat.gib(container.freeBytes)) из \(ByteFormat.gib(container.totalBytes))"
    }

    private func legendDot(_ color: Color, _ label: String) -> some View {
        HStack(spacing: 6) {
            Circle().fill(color).frame(width: 8, height: 8)
            Text(label)
                .lineLimit(1)
        }
    }
}
