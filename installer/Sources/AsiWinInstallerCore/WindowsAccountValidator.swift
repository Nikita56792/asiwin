// SPDX-License-Identifier: MIT
// Copyright (c) 2026 AsiWin Project Contributors

import Foundation

/// Strict pre-install validator and UTF-16LE Base64 password encoder for upfront
/// Windows 11 ARM64 local account, NetBIOS computer name, locale, and keyboard layout setup.
public enum WindowsAccountValidator {

    /// Windows SAM reserved account names, built-in principals, special profile folders,
    /// and DOS device names that break `oobeSystem` / `Microsoft-Windows-Shell-Setup` if used.
    public static let reservedUsernamesLower: Set<String> = [
        "administrator", "admin", "guest", "defaultaccount", "wdagutilityaccount",
        "system", "local service", "network service",
        "public", "default", "default user", "all users", "users", "everyone", "none",
        "homegroupuser$",
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    ]

    public static let reservedDosDevicesLower: Set<String> = [
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    ]

    public static let maxUsernameLength = 20
    public static let maxComputerNameLength = 15
    public static let maxDisplayNameLength = 64
    public static let maxPasswordLength = 127

    // MARK: - Full Config Validation

    public static func validate(_ config: WindowsSetupConfig) -> [AccountValidationError] {
        var errors: [AccountValidationError] = []

        errors.append(contentsOf: validateUsername(config.username))
        errors.append(contentsOf: validateDisplayName(config.displayName))
        errors.append(contentsOf: validateComputerName(config.computerName))

        // Windows SAM strictly rejects a local user with the same name as the computer NetBIOS name.
        let trimmedUser = config.username.trimmingCharacters(in: .whitespacesAndNewlines)
        let trimmedComp = config.computerName.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmedUser.isEmpty && !trimmedComp.isEmpty &&
            trimmedUser.caseInsensitiveCompare(trimmedComp) == .orderedSame {
            errors.append(AccountValidationError(
                field: .username,
                code: "matches_computer_name",
                message: "Имя пользователя не может совпадать с именем компьютера («\(trimmedComp)»)."
            ))
        }

        errors.append(contentsOf: validatePasswords(
            password: config.password,
            confirmation: config.passwordConfirmation
        ))
        errors.append(contentsOf: validateLocale(config.locale))
        errors.append(contentsOf: validateKeyboardLayouts(config.keyboardLayouts))

        if config.timezone.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            errors.append(AccountValidationError(
                field: .timezone,
                code: "empty",
                message: "Укажите часовой пояс Windows."
            ))
        }

        return errors
    }

    // MARK: - Username Validation

    /// Strictly enforces `^[A-Za-z][A-Za-z0-9._-]{0,19}$`, rejects trailing `.`, and rejects all
    /// Windows reserved account names and DOS device names.
    public static func validateUsername(_ raw: String) -> [AccountValidationError] {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            return [AccountValidationError(
                field: .username,
                code: "empty",
                message: "Введите имя пользователя Windows (латиница, 1–20 символов)."
            )]
        }

        // Check reserved names BEFORE regex so multi-word reserved names like "All Users" yield the exact reserved error.
        let lower = trimmed.lowercased()
        let baseBeforeDot = lower.split(separator: ".", maxSplits: 1, omittingEmptySubsequences: false).first.map(String.init) ?? lower
        if reservedUsernamesLower.contains(lower) || reservedDosDevicesLower.contains(baseBeforeDot) {
            return [AccountValidationError(
                field: .username,
                code: "reserved_name",
                message: "Имя «\(trimmed)» зарезервировано системой Windows. Выберите другое имя."
            )]
        }

        if trimmed != raw {
            return [AccountValidationError(
                field: .username,
                code: "leading_or_trailing_whitespace",
                message: "Имя пользователя не должно содержать пробелов в начале или конце."
            )]
        }

        if trimmed.hasSuffix(".") {
            return [AccountValidationError(
                field: .username,
                code: "trailing_dot",
                message: "Имя пользователя Windows не может заканчиваться точкой."
            )]
        }

        if trimmed.count > maxUsernameLength {
            return [AccountValidationError(
                field: .username,
                code: "too_long",
                message: "Имя пользователя не должно превышать \(maxUsernameLength) символов."
            )]
        }

        let isValidRegex = trimmed.range(
            of: #"^[A-Za-z][A-Za-z0-9._-]{0,19}$"#,
            options: .regularExpression
        ) != nil
        guard isValidRegex else {
            return [AccountValidationError(
                field: .username,
                code: "invalid_characters",
                message: "Имя пользователя должно начинаться с латинской буквы и содержать только ASCII A–Z, 0–9, '.', '_' или '-' (кириллицу можно указать в «Отображаемом имени»)."
            )]
        }

        return []
    }

    // MARK: - Display Name Validation (Optional Unicode)

    public static func validateDisplayName(_ raw: String) -> [AccountValidationError] {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return [] }
        if trimmed.count > maxDisplayNameLength {
            return [AccountValidationError(
                field: .displayName,
                code: "too_long",
                message: "Отображаемое имя не должно превышать \(maxDisplayNameLength) символа."
            )]
        }
        if trimmed.unicodeScalars.contains(where: { $0.value < 0x20 || $0.value == 0x7F }) {
            return [AccountValidationError(
                field: .displayName,
                code: "control_characters",
                message: "Отображаемое имя не должно содержать управляющих символов."
            )]
        }
        return []
    }

    // MARK: - NetBIOS Computer Name Validation

    /// Enforces 1–15 ASCII `[A-Za-z0-9-]`, not all digits, no leading/trailing `-`, no DOS device names.
    public static func validateComputerName(_ raw: String) -> [AccountValidationError] {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            return [AccountValidationError(
                field: .computerName,
                code: "empty",
                message: "Введите имя компьютера NetBIOS (1–15 символов ASCII)."
            )]
        }

        if trimmed != raw {
            return [AccountValidationError(
                field: .computerName,
                code: "leading_or_trailing_whitespace",
                message: "Имя компьютера не должно содержать пробелов."
            )]
        }

        if trimmed.count > maxComputerNameLength {
            return [AccountValidationError(
                field: .computerName,
                code: "too_long",
                message: "Имя компьютера NetBIOS не должно превышать \(maxComputerNameLength) символов."
            )]
        }

        if trimmed.hasPrefix("-") || trimmed.hasSuffix("-") {
            return [AccountValidationError(
                field: .computerName,
                code: "leading_or_trailing_hyphen",
                message: "Имя компьютера не может начинаться или заканчиваться дефисом «-»."
            )]
        }

        let isAsciiNetBIOS = trimmed.range(
            of: #"^[A-Za-z0-9-]{1,15}$"#,
            options: .regularExpression
        ) != nil
        guard isAsciiNetBIOS else {
            return [AccountValidationError(
                field: .computerName,
                code: "invalid_characters",
                message: "Имя компьютера должно состоять только из латинских букв, цифр и дефиса (1–15 символов)."
            )]
        }

        if trimmed.allSatisfy({ $0.isASCII && $0.isNumber }) {
            return [AccountValidationError(
                field: .computerName,
                code: "all_digits",
                message: "Имя компьютера Windows не может состоять исключительно из цифр."
            )]
        }

        if reservedDosDevicesLower.contains(trimmed.lowercased()) {
            return [AccountValidationError(
                field: .computerName,
                code: "reserved_device",
                message: "Имя компьютера «\(trimmed)» совпадает с зарезервированным именем устройства Windows."
            )]
        }

        return []
    }

    // MARK: - Password Validation & UTF-16LE Base64 Unattend Encoding

    public static func validatePasswords(
        password: RedactedSecret,
        confirmation: RedactedSecret
    ) -> [AccountValidationError] {
        var errors: [AccountValidationError] = []

        if password != confirmation {
            errors.append(AccountValidationError(
                field: .passwordConfirmation,
                code: "password_mismatch",
                message: "Пароль и подтверждение пароля не совпадают."
            ))
        }

        if !password.isEmpty {
            let raw = password.rawValue
            if raw.count > maxPasswordLength {
                errors.append(AccountValidationError(
                    field: .password,
                    code: "too_long",
                    message: "Пароль не должен превышать \(maxPasswordLength) символов."
                ))
            }
            if raw.contains("\0") || raw.contains("\r") || raw.contains("\n") {
                errors.append(AccountValidationError(
                    field: .password,
                    code: "control_characters",
                    message: "Пароль не может содержать переводы строк или нулевой байт."
                ))
            }
        }

        return errors
    }

    /// Encodes a Windows local account / AutoLogon password for `Unattend.xml` (`<PlainText>false</PlainText>`):
    /// appends Microsoft's literal `"Password"` suffix, encodes as raw UTF-16LE (NO BOM), and Base64-encodes.
    public static func encodeUnattendPasswordBase64(
        _ secret: RedactedSecret,
        suffix: String = "Password"
    ) -> String {
        guard !secret.isEmpty else { return "" }
        let combined = secret.rawValue + suffix
        guard let utf16le = combined.data(using: .utf16LittleEndian) else {
            return ""
        }
        return utf16le.base64EncodedString()
    }

    // MARK: - Locale & Keyboard Layout (KLID) Validation

    public static func validateLocale(_ raw: String) -> [AccountValidationError] {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        let ok = trimmed.range(
            of: #"^[A-Za-z]{2,3}(-[A-Za-z0-9]{2,8})+$"#,
            options: .regularExpression
        ) != nil
        guard ok else {
            return [AccountValidationError(
                field: .locale,
                code: "invalid_locale",
                message: "Некорректный код локали Windows («\(trimmed)»). Ожидается формат ru-RU или en-US."
            )]
        }
        return []
    }

    /// Validates a Windows InputLocale / KLID string (`0409:00000409` or bare 8-hex `00000409`).
    public static func isValidKLID(_ raw: String) -> Bool {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.range(
            of: #"^([0-9A-Fa-f]{4}:[0-9A-Fa-f]{8}|[0-9A-Fa-f]{8})$"#,
            options: .regularExpression
        ) != nil
    }

    public static func validateKeyboardLayouts(_ layouts: [WindowsKeyboardLayout]) -> [AccountValidationError] {
        guard !layouts.isEmpty else {
            return [AccountValidationError(
                field: .keyboardLayouts,
                code: "empty",
                message: "Выберите хотя бы одну раскладку клавиатуры (например, English US)."
            )]
        }
        var errors: [AccountValidationError] = []
        for layout in layouts where !isValidKLID(layout.klid) {
            errors.append(AccountValidationError(
                field: .keyboardLayouts,
                code: "invalid_klid",
                message: "Некорректный идентификатор раскладки клавиатуры KLID: «\(layout.klid)»."
            ))
        }
        return errors
    }

    // MARK: - Safe Sanitization Fallbacks

    public static func fallbackSafeUsername(_ raw: String) -> String {
        if validateUsername(raw).isEmpty {
            return raw.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        let filtered = raw.unicodeScalars.filter { scalar in
            let v = scalar.value
            return (0x41...0x5A).contains(v) || (0x61...0x7A).contains(v) ||
                (0x30...0x39).contains(v) || v == 0x5F || v == 0x2D
        }
        var candidate = String(String.UnicodeScalarView(filtered).prefix(maxUsernameLength))
        while let first = candidate.first, !(first.isASCII && first.isLetter) {
            candidate.removeFirst()
        }
        if candidate.isEmpty || !validateUsername(candidate).isEmpty {
            return WindowsSetupConfig.defaultUsername
        }
        return candidate
    }

    public static func fallbackSafeComputerName(_ raw: String, boardId: String? = nil) -> String {
        if validateComputerName(raw).isEmpty {
            return raw.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        return WindowsSetupConfig.defaultComputerName(forBoardId: boardId)
    }
}
