import SwiftUI
import AsiWinInstallerCore

struct ConfigureWindowsStepView: View {
    @ObservedObject var controller: InstallerController

    private var config: WindowsSetupConfig {
        controller.windowsSetupConfig
    }

    private var usernameBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.username },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.username else { return }
                var updated = controller.windowsSetupConfig
                updated.username = newValue
                controller.updateWindowsSetupConfig(updated)
            }
        )
    }

    private var displayNameBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.displayName },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.displayName else { return }
                var updated = controller.windowsSetupConfig
                updated.displayName = newValue
                controller.updateWindowsSetupConfig(updated)
            }
        )
    }

    private var computerNameBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.computerName },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.computerName else { return }
                var updated = controller.windowsSetupConfig
                updated.computerName = newValue
                controller.updateWindowsSetupConfig(updated)
            }
        )
    }

    private var localeBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.locale },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.locale else { return }
                var updated = controller.windowsSetupConfig
                updated.locale = newValue
                controller.updateWindowsSetupConfig(updated)
            }
        )
    }

    private var passwordBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.password.rawValue },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.password.rawValue else { return }
                controller.setWindowsPassword(
                    newValue,
                    confirmation: controller.windowsSetupConfig.passwordConfirmation.rawValue
                )
            }
        )
    }

    private var passwordConfirmationBinding: Binding<String> {
        Binding(
            get: { controller.windowsSetupConfig.passwordConfirmation.rawValue },
            set: { newValue in
                guard newValue != controller.windowsSetupConfig.passwordConfirmation.rawValue else { return }
                controller.setWindowsPassword(
                    controller.windowsSetupConfig.password.rawValue,
                    confirmation: newValue
                )
            }
        )
    }

    private var localeChoices: [(code: String, label: String)] {
        var base: [(String, String)] = [
            ("ru-RU", "Русский (ru-RU)"),
            ("en-US", "English (en-US)")
        ]
        if !base.contains(where: { $0.0.caseInsensitiveCompare(config.locale) == .orderedSame }) {
            base.append((config.locale, config.locale))
        }
        return base
    }

    private var detectedWimLanguage: String? {
        let raw = config.detectedWimUILanguage ?? controller.selectedImage?.detectedUILanguage
        let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return trimmed.isEmpty ? nil : trimmed
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                headerView
                bootProfileSection
                accountAndLocalizationSection
                if controller.hasAccountValidationErrors {
                    validationSummaryBanner
                }
            }
            .padding(.bottom, 8)
        }
    }

    // MARK: - Header

    private var headerView: some View {
        VStack(alignment: .leading, spacing: 4) {
            Text("Профиль загрузки и учётная запись")
                .font(.system(size: 22, weight: .bold))
            Text("Выберите режим гипервизора Apple Silicon и параметры локальной учётной записи Windows 11 для автоустановки без OOBE.")
                .font(.system(size: 13))
                .foregroundStyle(.secondary)
        }
    }

    // MARK: - Section 1: Boot Security / Performance Profile

    private var bootProfileSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("Профиль загрузки (выбирается до установки)")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(.secondary)
                Spacer()
                Text("WIN_FLAGS: \(controller.options.resolvedWinFlagsHex)")
                    .font(.system(size: 10.5, weight: .medium, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 3)
                    .background(Color.primary.opacity(0.05), in: Capsule())
            }

            HStack(alignment: .top, spacing: 12) {
                ForEach(BootSecurityProfile.allCases) { profile in
                    bootProfileCard(profile)
                }
            }
            .fixedSize(horizontal: false, vertical: true)
        }
    }

    private func bootProfileCard(_ profile: BootSecurityProfile) -> some View {
        let isSelected = controller.bootProfile == profile
        let accentColor = profile == .gamingPerformance ? AsiTheme.fluentBlue : AsiTheme.macIndigo

        return Button {
            controller.selectBootProfile(profile)
        } label: {
            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 7) {
                    Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                        .font(.system(size: 16))
                        .foregroundStyle(isSelected ? accentColor : .secondary.opacity(0.5))

                    Image(systemName: profile.sfSymbol)
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(accentColor)

                    Spacer(minLength: 4)

                    Text(profile.badgeText)
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(accentColor)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2)
                        .background(accentColor.opacity(0.13), in: Capsule())
                        .fixedSize()
                }

                Text(profile.displayTitle)
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(.primary)
                    .fixedSize(horizontal: false, vertical: true)

                Text(profile.subtitle)
                    .font(.system(size: 11.5))
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)

                VStack(alignment: .leading, spacing: 4) {
                    ForEach(profile.highlights, id: \.self) { bullet in
                        HStack(alignment: .top, spacing: 6) {
                            Image(systemName: "checkmark")
                                .font(.system(size: 9.5, weight: .bold))
                                .foregroundStyle(isSelected ? accentColor : AsiTheme.success)
                                .padding(.top, 3)
                            Text(bullet)
                                .font(.system(size: 11))
                                .foregroundStyle(.primary.opacity(0.85))
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }

                Spacer(minLength: 2)

                VStack(alignment: .leading, spacing: 4) {
                    Text("WIN_FLAGS: \(profile.canonicalM4WinFlagsHex)")
                        .font(.system(size: 10, weight: .medium, design: .monospaced))
                        .foregroundStyle(isSelected ? accentColor : .secondary)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2.5)
                        .background((isSelected ? accentColor : Color.primary).opacity(0.08), in: RoundedRectangle(cornerRadius: 5, style: .continuous))

                    Text("BCD: hypervisorlaunchtype=\(profile.bcdHypervisorLaunchType)")
                        .font(.system(size: 10, design: .monospaced))
                        .foregroundStyle(.secondary)

                    if profile.requiresThinEl2FallbackBcdEntry {
                        Label("Резервная запись BCD: {asiwin-thin-el2}", systemImage: "lifepreserver")
                            .font(.system(size: 10.5, weight: .medium))
                            .foregroundStyle(AsiTheme.macIndigo)
                    }
                }
            }
            .padding(13)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .background(
                RoundedRectangle(cornerRadius: 12, style: .continuous)
                    .fill(isSelected ? accentColor.opacity(0.08) : Color.primary.opacity(0.03))
                    .overlay(
                        RoundedRectangle(cornerRadius: 12, style: .continuous)
                            .strokeBorder(
                                isSelected ? accentColor.opacity(0.75) : Color.primary.opacity(0.09),
                                lineWidth: isSelected ? 1.5 : 1
                            )
                    )
            )
        }
        .buttonStyle(.plain)
    }

    // MARK: - Section 2: Windows Account, Keyboards, Locale & BitLocker

    private var accountAndLocalizationSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text("Учётная запись Windows и локализация (автоустановка без OOBE)")
                .font(.system(size: 12.5, weight: .semibold))
                .foregroundStyle(.secondary)

            VStack(alignment: .leading, spacing: 15) {
                // Username + Computer Name row
                HStack(alignment: .top, spacing: 14) {
                    VStack(alignment: .leading, spacing: 5) {
                        Text("Имя пользователя Windows (ASCII)")
                            .font(.system(size: 12, weight: .medium))

                        TextField("User", text: usernameBinding)
                            .textFieldStyle(.roundedBorder)
                            .font(.system(size: 13))

                        let folderPreview = config.username.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                            ? "User"
                            : config.username.trimmingCharacters(in: .whitespacesAndNewlines)
                        Text("Папка профиля: C:\\Users\\\(folderPreview) (только ASCII A–Z, 0–9, '.', '_', '-')")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)

                        inlineFieldErrors(for: .username)
                    }
                    .frame(maxWidth: .infinity, alignment: .topLeading)

                    VStack(alignment: .leading, spacing: 5) {
                        Text("Имя компьютера (NetBIOS)")
                            .font(.system(size: 12, weight: .medium))

                        TextField("ASIWIN-MAC", text: computerNameBinding)
                            .textFieldStyle(.roundedBorder)
                            .font(.system(size: 13, design: .monospaced))

                        Text("1–15 символов ASCII (A–Z, 0–9, '-'), не только цифры.")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)

                        inlineFieldErrors(for: .computerName)
                    }
                    .frame(maxWidth: .infinity, alignment: .topLeading)
                }

                // Display Name (optional Unicode)
                VStack(alignment: .leading, spacing: 5) {
                    Text("Отображаемое имя (необязательно, любой алфавит)")
                        .font(.system(size: 12, weight: .medium))

                    TextField("Например, Иван Петров (по умолчанию: \(config.effectiveDisplayName))", text: displayNameBinding)
                        .textFieldStyle(.roundedBorder)
                        .font(.system(size: 13))

                    Text("Отображается на экране входа Windows; безопасная ASCII-папка C:\\Users сохраняется неизменной.")
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)

                    inlineFieldErrors(for: .displayName)
                }

                Divider()

                // Optional Password + Confirmation (NEVER displayed or logged in plaintext)
                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        Text("Пароль учётной записи (необязательно)")
                            .font(.system(size: 12, weight: .medium))

                        Text(config.hasPasswordConfigured ? "Пароль задан" : "Без пароля")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(config.hasPasswordConfigured ? AsiTheme.success : .secondary)
                            .padding(.horizontal, 7)
                            .padding(.vertical, 2)
                            .background(
                                (config.hasPasswordConfigured ? AsiTheme.success : Color.secondary).opacity(0.12),
                                in: Capsule()
                            )

                        Spacer()

                        if config.hasPasswordConfigured || !config.passwordConfirmation.isEmpty {
                            Button("Очистить пароль") {
                                controller.setWindowsPassword("", confirmation: "")
                            }
                            .buttonStyle(.borderless)
                            .font(.system(size: 11))
                            .foregroundStyle(AsiTheme.fluentBlue)
                        }
                    }

                    HStack(alignment: .top, spacing: 14) {
                        VStack(alignment: .leading, spacing: 4) {
                            SecureField("Пароль (оставьте пустым для входа без пароля)", text: passwordBinding)
                                .textFieldStyle(.roundedBorder)
                                .font(.system(size: 13))
                            inlineFieldErrors(for: .password)
                        }
                        .frame(maxWidth: .infinity)

                        VStack(alignment: .leading, spacing: 4) {
                            SecureField("Подтверждение пароля", text: passwordConfirmationBinding)
                                .textFieldStyle(.roundedBorder)
                                .font(.system(size: 13))
                            inlineFieldErrors(for: .passwordConfirmation)
                        }
                        .frame(maxWidth: .infinity)
                    }

                    HStack(spacing: 6) {
                        Image(systemName: "lock.shield")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                        Text("Пароль никогда не записывается в логи или JSON — кодируется в UTF-16LE Base64 для Unattend.xml и автоматически очищается после OOBE.")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                    }
                }

                Divider()

                // Keyboard Layouts
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Text("Раскладки клавиатуры")
                            .font(.system(size: 12, weight: .medium))
                        Spacer()
                        Text("Выбрано: \(config.keyboardLayouts.map(\.shortCode).joined(separator: " → "))")
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(AsiTheme.fluentBlue)
                    }

                    LazyVGrid(
                        columns: [GridItem(.adaptive(minimum: 150), spacing: 8)],
                        alignment: .leading,
                        spacing: 8
                    ) {
                        ForEach(WindowsKeyboardLayout.allPresets) { layout in
                            keyboardLayoutChip(layout)
                        }
                    }

                    Text("InputLocale: \(config.inputLocaleString) · Минимум 1 раскладка должна оставаться выбранной.")
                        .font(.system(size: 10.5, design: .monospaced))
                        .foregroundStyle(.secondary)

                    inlineFieldErrors(for: .keyboardLayouts)
                }

                Divider()

                // Locale + Detected WIM UI Language
                VStack(alignment: .leading, spacing: 8) {
                    HStack(alignment: .center, spacing: 12) {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("Язык и локаль Windows")
                                .font(.system(size: 12, weight: .medium))

                            Picker("", selection: localeBinding) {
                                ForEach(localeChoices, id: \.code) { choice in
                                    Text(choice.label).tag(choice.code)
                                }
                            }
                            .labelsHidden()
                            .frame(width: 210)
                        }

                        VStack(alignment: .leading, spacing: 4) {
                            Text("Автоопределение языка образа ISO/WIM")
                                .font(.system(size: 12, weight: .medium))

                            if let wimLang = detectedWimLanguage {
                                let matched = config.matchedUILanguageForUnattend != nil
                                HStack(spacing: 6) {
                                    Label("WIM UILanguage: \(wimLang)", systemImage: matched ? "checkmark.seal.fill" : "info.circle.fill")
                                        .font(.system(size: 11, weight: .semibold))
                                        .foregroundStyle(matched ? AsiTheme.success : AsiTheme.fluentBlue)
                                        .padding(.horizontal, 8)
                                        .padding(.vertical, 3)
                                        .background((matched ? AsiTheme.success : AsiTheme.fluentBlue).opacity(0.12), in: Capsule())

                                    Text(matched ? "Совпадает с локалью" : "Автозащита OOBE")
                                        .font(.system(size: 11))
                                        .foregroundStyle(.secondary)
                                }
                            } else {
                                Text("Язык ISO/WIM не определён заранее — UILanguage подбирается автоматически для защиты от сбоя OOBE.")
                                    .font(.system(size: 11))
                                    .foregroundStyle(.secondary)
                            }
                        }
                        Spacer()
                    }

                    Text(
                        detectedWimLanguage != nil
                            ? "Автосовпадение UILanguage с языком образа предотвращает критический сбой Windows OOBE на одноязычных ISO. Часовой пояс: \(config.timezone)."
                            : "Часовой пояс Windows синхронизируется с macOS: \(config.timezone)."
                    )
                    .font(.system(size: 11))
                    .foregroundStyle(.secondary)

                    inlineFieldErrors(for: .locale)
                    inlineFieldErrors(for: .timezone)
                }

                Divider()

                // BitLocker Policy
                VStack(alignment: .leading, spacing: 8) {
                    Text("Шифрование диска (BitLocker)")
                        .font(.system(size: 12, weight: .medium))

                    HStack(alignment: .top, spacing: 10) {
                        ForEach(BitLockerPolicy.allCases) { policy in
                            bitLockerPolicyCard(policy)
                        }
                    }
                    .fixedSize(horizontal: false, vertical: true)

                    HStack(spacing: 6) {
                        Image(systemName: "key.fill")
                            .font(.system(size: 10.5))
                            .foregroundStyle(.secondary)
                        Text("Startup PIN (дополнительный ПИН-код перед загрузкой) можно в любой момент включить позже в настройках BitLocker внутри Windows.")
                            .font(.system(size: 11))
                            .foregroundStyle(.secondary)
                    }
                }
            }
            .padding(14)
            .background(
                RoundedRectangle(cornerRadius: 12, style: .continuous)
                    .fill(Color.primary.opacity(0.035))
                    .overlay(
                        RoundedRectangle(cornerRadius: 12, style: .continuous)
                            .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                    )
            )
        }
    }

    private func keyboardLayoutChip(_ layout: WindowsKeyboardLayout) -> some View {
        let isSelected = config.keyboardLayouts.contains {
            $0.klid.caseInsensitiveCompare(layout.klid) == .orderedSame
        }
        let isOnlySelected = isSelected && config.keyboardLayouts.count == 1

        return Button {
            toggleKeyboardLayout(layout)
        } label: {
            HStack(spacing: 7) {
                Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                    .font(.system(size: 13))
                    .foregroundStyle(isSelected ? AsiTheme.fluentBlue : .secondary.opacity(0.5))

                Text(layout.shortCode)
                    .font(.system(size: 10.5, weight: .bold, design: .monospaced))
                    .foregroundStyle(isSelected ? AsiTheme.fluentBlue : .secondary)
                    .padding(.horizontal, 5)
                    .padding(.vertical, 1.5)
                    .background((isSelected ? AsiTheme.fluentBlue : Color.secondary).opacity(0.12), in: RoundedRectangle(cornerRadius: 4, style: .continuous))

                Text(layout.displayName)
                    .font(.system(size: 11.5, weight: isSelected ? .medium : .regular))
                    .foregroundStyle(.primary)
                    .lineLimit(1)

                Spacer(minLength: 0)
            }
            .padding(.horizontal, 9)
            .padding(.vertical, 7)
            .background(
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .fill(isSelected ? AsiTheme.fluentBlue.opacity(0.09) : Color.primary.opacity(0.03))
                    .overlay(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .strokeBorder(
                                isSelected ? AsiTheme.fluentBlue.opacity(0.55) : Color.primary.opacity(0.09),
                                lineWidth: 1
                            )
                    )
            )
        }
        .buttonStyle(.plain)
        .help(isOnlySelected ? "Должна остаться выбранной хотя бы одна раскладка" : "\(layout.displayName) (\(layout.klid))")
    }

    private func bitLockerPolicyCard(_ policy: BitLockerPolicy) -> some View {
        let isSelected = config.bitLockerPolicy == policy
        let accentColor = policy == .tpmAutoUnlockWithVault ? AsiTheme.vaultTeal : AsiTheme.fluentBlue

        return Button {
            guard config.bitLockerPolicy != policy else { return }
            var updated = controller.windowsSetupConfig
            updated.bitLockerPolicy = policy
            controller.updateWindowsSetupConfig(updated)
        } label: {
            HStack(alignment: .top, spacing: 8) {
                Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                    .font(.system(size: 15))
                    .foregroundStyle(isSelected ? accentColor : .secondary.opacity(0.5))
                    .padding(.top, 1)

                VStack(alignment: .leading, spacing: 3) {
                    Text(policy.displayTitle)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.primary)
                        .fixedSize(horizontal: false, vertical: true)
                    Text(policy.subtitle)
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                Spacer(minLength: 0)
            }
            .padding(10)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            .background(
                RoundedRectangle(cornerRadius: 9, style: .continuous)
                    .fill(isSelected ? accentColor.opacity(0.08) : Color.primary.opacity(0.025))
                    .overlay(
                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                            .strokeBorder(
                                isSelected ? accentColor.opacity(0.6) : Color.primary.opacity(0.08),
                                lineWidth: isSelected ? 1.3 : 1
                            )
                    )
            )
        }
        .buttonStyle(.plain)
    }

    // MARK: - Inline & Summary Validation Views

    @ViewBuilder
    private func inlineFieldErrors(for field: AccountValidationField) -> some View {
        let matching = controller.accountValidationErrors.filter { $0.field == field }
        if !matching.isEmpty {
            VStack(alignment: .leading, spacing: 3) {
                ForEach(matching) { err in
                    HStack(alignment: .top, spacing: 5) {
                        Image(systemName: "exclamationmark.circle.fill")
                            .font(.system(size: 11))
                            .foregroundStyle(AsiTheme.danger)
                            .padding(.top, 1)
                        Text(err.message)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(AsiTheme.danger)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }
            .padding(.top, 1)
        }
    }

    private var validationSummaryBanner: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                Image(systemName: "exclamationmark.octagon.fill")
                    .font(.system(size: 15))
                    .foregroundStyle(AsiTheme.danger)
                Text("Исправьте ошибки в параметрах учётной записи перед продолжением (\(controller.accountValidationErrors.count)):")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(AsiTheme.danger)
                Spacer()
            }

            VStack(alignment: .leading, spacing: 3) {
                ForEach(controller.accountValidationErrors) { err in
                    Text("• \(err.message)")
                        .font(.system(size: 11.5))
                        .foregroundStyle(.primary.opacity(0.85))
                }
            }
            .padding(.leading, 23)
        }
        .padding(11)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(
            RoundedRectangle(cornerRadius: 10, style: .continuous)
                .fill(AsiTheme.danger.opacity(0.08))
                .overlay(
                    RoundedRectangle(cornerRadius: 10, style: .continuous)
                        .strokeBorder(AsiTheme.danger.opacity(0.32), lineWidth: 1)
                )
        )
    }

    // MARK: - Actions

    private func toggleKeyboardLayout(_ layout: WindowsKeyboardLayout) {
        var updated = controller.windowsSetupConfig
        if let idx = updated.keyboardLayouts.firstIndex(where: { $0.klid.caseInsensitiveCompare(layout.klid) == .orderedSame }) {
            guard updated.keyboardLayouts.count > 1 else { return }
            updated.keyboardLayouts.remove(at: idx)
        } else {
            updated.keyboardLayouts.append(layout)
        }
        controller.updateWindowsSetupConfig(updated)
    }
}
