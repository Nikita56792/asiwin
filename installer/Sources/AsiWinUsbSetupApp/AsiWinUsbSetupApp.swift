import AppKit
import AsiWinInstallerCore
import SwiftUI

final class UsbSetupAppDelegate: NSObject, NSApplicationDelegate {
    var controller: UsbSetupController?

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    func applicationWillTerminate(_ notification: Notification) {
        controller?.shutdown()
    }
}

@main
struct AsiWinUsbSetupApp: App {
    @NSApplicationDelegateAdaptor(UsbSetupAppDelegate.self) private var delegate
    @StateObject private var controller = UsbSetupController()

    var body: some Scene {
        WindowGroup("AsiWin USB-C Помощник") {
            UsbSetupWindowView(controller: controller)
                .frame(minWidth: 560, minHeight: 480)
                .onAppear {
                    delegate.controller = controller
                    controller.start()
                }
        }
        .windowResizability(.contentMinSize)
    }
}

struct UsbSetupWindowView: View {
    @ObservedObject var controller: UsbSetupController

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            // Header
            HStack(spacing: 12) {
                Image(systemName: "cable.connector.horizontal")
                    .font(.system(size: 30, weight: .semibold))
                    .foregroundStyle(.blue)
                    .frame(width: 46, height: 46)
                    .background(Color.blue.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))

                VStack(alignment: .leading, spacing: 3) {
                    Text("AsiWin USB-C Помощник установки")
                        .font(.system(size: 19, weight: .bold))
                    Text("\(controller.socName) (\(controller.modelIdentifier)) · S/N \(controller.serialNumber)")
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                }
                Spacer()
                VStack(alignment: .trailing, spacing: 2) {
                    Text("Код сессии")
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                    Text(controller.pairingShortCode)
                        .font(.system(size: 14, weight: .bold, design: .monospaced))
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 6))
                }
            }

            // Connection & Admin Status Cards
            HStack(spacing: 12) {
                statusCard(
                    icon: controller.bridgeConnected ? "checkmark.circle.fill" : (controller.allowLocalNetwork && controller.lanIPv4 != nil ? "wifi" : "clock.fill"),
                    color: controller.bridgeConnected ? .green : (controller.allowLocalNetwork && controller.lanIPv4 != nil ? .blue : .orange),
                    title: controller.bridgeConnected
                        ? "USB-C кабель подключён"
                        : (controller.allowLocalNetwork && controller.lanIPv4 != nil ? "Доступен по Wi-Fi / LAN" : "Ожидание USB-C кабеля"),
                    detail: controller.bridgeIPv4.map { "Thunderbolt Bridge: \($0):\(controller.boundPort)" }
                        ?? (controller.allowLocalNetwork ? controller.lanIPv4.map { "Wi-Fi / LAN: \($0):\(controller.boundPort) · код \(controller.pairingShortCode)" } : nil)
                        ?? "Соедините два Mac кабелем USB-C / Thunderbolt"
                )
                statusCard(
                    icon: controller.adminAuthorized ? "lock.open.fill" : "touchid",
                    color: controller.adminAuthorized ? .green : .blue,
                    title: controller.adminAuthorized ? "Полный доступ (root) активен" : "Ожидание Touch ID",
                    detail: controller.adminAuthorized
                        ? "Основной Mac может выполнять команды, настраивать разделы и устанавливать Windows 11"
                        : "Нажмите кнопку ниже один раз — обычный просмотр уже доступен, Touch ID откроет полную настройку"
                )
            }

            // Optional Wi-Fi / LAN fallback toggle (OFF by default, gated by 6-char session code)
            Toggle(isOn: $controller.allowLocalNetwork) {
                VStack(alignment: .leading, spacing: 1) {
                    Text("Резервный доступ по локальной сети (Wi-Fi / LAN), если USB-C кабель без Thunderbolt")
                        .font(.system(size: 11.5, weight: .medium))
                    Text(
                        controller.allowLocalNetwork
                            ? "Активно (\(controller.lanIPv4 ?? "поиск IP…"):\(controller.boundPort)) — для подключения по Wi-Fi нужен код \(controller.pairingShortCode)"
                            : "Выключено: принимаются только прямые подключения по кабелю USB-C / Thunderbolt"
                    )
                    .font(.system(size: 10.5))
                    .foregroundStyle(.secondary)
                }
            }
            .toggleStyle(.switch)
            .controlSize(.small)
            .padding(.horizontal, 10)
            .padding(.vertical, 7)
            .background(Color.primary.opacity(0.03), in: RoundedRectangle(cornerRadius: 8))

            // Primary Action Row
            HStack(spacing: 12) {
                if !controller.adminAuthorized {
                    Button {
                        controller.requestAdminAuthorization()
                    } label: {
                        HStack(spacing: 8) {
                            if controller.isRequestingAdmin {
                                ProgressView().controlSize(.small)
                            } else {
                                Image(systemName: "touchid")
                            }
                            Text(controller.isRequestingAdmin ? "Ожидание подтверждения…" : "Разрешить настройку по USB-C (Touch ID)")
                        }
                        .frame(maxWidth: .infinity)
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.large)
                    .disabled(controller.isRequestingAdmin)
                } else {
                    if controller.busy {
                        Button(role: .destructive) {
                            controller.cancelCurrentOperation()
                        } label: {
                            Label("Отменить текущую операцию", systemImage: "xmark.circle.fill")
                        }
                        .controlSize(.large)
                    }

                    Button(role: .destructive) {
                        controller.stopAdminWorker()
                    } label: {
                        Label("Остановить и отключить доступ", systemImage: "stop.circle.fill")
                    }
                    .controlSize(.large)
                }

                Button {
                    controller.refreshHostSummary()
                } label: {
                    Image(systemName: "arrow.clockwise")
                }
                .controlSize(.large)
                .help("Обновить статус USB-C")
            }

            if controller.busy, let op = controller.activeOp {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Text("Выполняется: \(op)")
                            .font(.system(size: 12, weight: .semibold))
                        Spacer()
                        Text("\(Int((controller.progress * 100).rounded()))%")
                            .font(.system(size: 12, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                    ProgressView(value: controller.progress, total: 1.0)
                }
                .padding(10)
                .background(Color.blue.opacity(0.08), in: RoundedRectangle(cornerRadius: 8))
            }

            if let err = controller.lastError, !err.isEmpty {
                HStack(spacing: 8) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundStyle(.red)
                    Text(err)
                        .font(.system(size: 12))
                        .textSelection(.enabled)
                }
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(Color.red.opacity(0.08), in: RoundedRectangle(cornerRadius: 8))
            }

            // Live Transparent Command Log
            VStack(alignment: .leading, spacing: 6) {
                HStack {
                    Text("Журнал команд и вывода в реальном времени:")
                        .font(.system(size: 11.5, weight: .semibold))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Button("Копировать лог") {
                        let text = controller.logs.map { "[\($0.level)] \($0.text)" }.joined(separator: "\n")
                        NSPasteboard.general.clearContents()
                        NSPasteboard.general.setString(text, forType: .string)
                    }
                    .controlSize(.mini)
                }

                ScrollViewReader { proxy in
                    ScrollView {
                        LazyVStack(alignment: .leading, spacing: 3) {
                            ForEach(controller.logs) { line in
                                Text("[\(line.level)] \(line.text)")
                                    .font(.system(size: 11, design: .monospaced))
                                    .foregroundStyle(color(for: line.level))
                                    .textSelection(.enabled)
                                    .id(line.id)
                            }
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(10)
                    }
                    .background(Color.black.opacity(0.04), in: RoundedRectangle(cornerRadius: 10))
                    .overlay(
                        RoundedRectangle(cornerRadius: 10)
                            .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                    )
                    .onChange(of: controller.logs.count) { _, _ in
                        if let last = controller.logs.last {
                            proxy.scrollTo(last.id, anchor: .bottom)
                        }
                    }
                }
            }
        }
        .padding(22)
    }

    private func statusCard(icon: String, color: Color, title: String, detail: String) -> some View {
        HStack(spacing: 10) {
            Image(systemName: icon)
                .font(.system(size: 18))
                .foregroundStyle(color)
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(.system(size: 12.5, weight: .semibold))
                Text(detail)
                    .font(.system(size: 11))
                    .foregroundStyle(.secondary)
                    .lineLimit(2)
            }
            Spacer(minLength: 0)
        }
        .padding(11)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(Color.primary.opacity(0.035), in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
        )
    }

    private func color(for level: String) -> Color {
        switch level {
        case "ERR": return .red
        case "WARN": return .orange
        case "OP": return .blue
        case "EXEC": return .purple
        default: return .primary
        }
    }
}
