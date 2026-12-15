import SwiftUI
import AppKit
import AsiWinInstallerCore

struct DevTraceSheetView: View {
    @ObservedObject var controller: InstallerController
    let onClose: () -> Void
    var onToast: ((String) -> Void)? = nil

    @State private var minLevel: TraceLevel = .trace
    @State private var selectedStage: PipelineStage? = nil
    @State private var searchText: String = ""
    @State private var autoScroll: Bool = true
    @State private var exportFeedback: String? = nil

    private var filteredEntries: [TraceEntry] {
        let query = searchText.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return controller.traceEntries.filter { entry in
            if entry.level < minLevel { return false }
            if let stage = selectedStage, entry.stage != stage { return false }
            if !query.isEmpty {
                let formatted = TraceLogger.formatEntry(entry).lowercased()
                if !formatted.contains(query) { return false }
            }
            return true
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            headerBar
            Divider()
            filterBar
            Divider()
            logStreamView
            Divider()
            footerBar
        }
        .frame(width: 780, height: 520)
        .background(Color(nsColor: .windowBackgroundColor))
    }

    // MARK: - Header

    private var headerBar: some View {
        HStack(spacing: 12) {
            Image(systemName: "terminal.fill")
                .font(.system(size: 18))
                .foregroundStyle(AsiTheme.fluentBlue)

            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 8) {
                    Text("Консоль трассировки (Dev Trace)")
                        .font(.system(size: 15, weight: .bold))

                    Text("⌘⌥D")
                        .font(.system(size: 10.5, weight: .medium, design: .monospaced))
                        .foregroundStyle(.secondary)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 5, style: .continuous))
                }

                HStack(spacing: 10) {
                    Text("Профиль: \(controller.bootProfile.shortTitle) (\(controller.bootProfile.rawValue))")
                    Text("·")
                    Text("WIN_FLAGS: \(controller.options.resolvedWinFlagsHex)")
                        .font(.system(size: 11, weight: .medium, design: .monospaced))
                    if controller.remoteBridgeConnected, let port = controller.remoteBridgePort {
                        Text("·")
                        HStack(spacing: 4) {
                            Circle()
                                .fill(AsiTheme.success)
                                .frame(width: 6, height: 6)
                            Text("Bridge :\(port)")
                                .font(.system(size: 11, design: .monospaced))
                        }
                    }
                }
                .font(.system(size: 11.5))
                .foregroundStyle(.secondary)
            }

            Spacer()

            Button {
                onClose()
            } label: {
                Image(systemName: "xmark.circle.fill")
                    .font(.system(size: 16))
                    .foregroundStyle(.secondary)
            }
            .buttonStyle(.plain)
            .keyboardShortcut("d", modifiers: [.command, .option])
            .help("Закрыть консоль (⌘⌥D)")
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 12)
    }

    // MARK: - Filter Bar

    private var filterBar: some View {
        HStack(spacing: 10) {
            Picker("Уровень", selection: $minLevel) {
                ForEach(TraceLevel.allCases, id: \.self) { level in
                    Text(level.rawValue).tag(level)
                }
            }
            .labelsHidden()
            .frame(width: 98)

            Picker("Этап", selection: $selectedStage) {
                Text("Все этапы").tag(PipelineStage?.none)
                ForEach(PipelineStage.allCases) { stage in
                    Text(stage.rawValue).tag(PipelineStage?.some(stage))
                }
            }
            .labelsHidden()
            .frame(width: 120)

            TextField("Поиск по трассировке…", text: $searchText)
                .textFieldStyle(.roundedBorder)
                .font(.system(size: 12))

            Toggle("Автопрокрутка", isOn: $autoScroll)
                .toggleStyle(.checkbox)
                .font(.system(size: 11.5))

            Text("\(filteredEntries.count)/\(controller.traceEntries.count)")
                .font(.system(size: 11, design: .monospaced))
                .foregroundStyle(.secondary)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 8)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.45))
    }

    // MARK: - Live Trace Log List

    private var logStreamView: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 3) {
                    if filteredEntries.isEmpty {
                        Text("Записи трассировки отсутствуют для выбранного фильтра.")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                            .frame(maxWidth: .infinity, alignment: .center)
                            .padding(.vertical, 48)
                    } else {
                        ForEach(filteredEntries) { entry in
                            Text(TraceLogger.formatEntry(entry))
                                .font(.system(size: 11, design: .monospaced))
                                .foregroundStyle(color(for: entry.level))
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .id(entry.id)
                        }
                    }
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 10)
            }
            .background(Color.primary.opacity(0.025))
            .onChange(of: controller.traceEntries.count) { _, _ in
                guard autoScroll, let lastId = filteredEntries.last?.id else { return }
                proxy.scrollTo(lastId, anchor: .bottom)
            }
            .onAppear {
                if autoScroll, let lastId = filteredEntries.last?.id {
                    proxy.scrollTo(lastId, anchor: .bottom)
                }
            }
        }
    }

    // MARK: - Footer

    private var footerBar: some View {
        HStack(spacing: 10) {
            Button("Очистить") {
                controller.clearTrace()
            }
            .controlSize(.regular)

            Button("Копировать") {
                let text = filteredEntries.map(TraceLogger.formatEntry).joined(separator: "\n")
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(text, forType: .string)
                exportFeedback = "Скопировано строк: \(filteredEntries.count)"
                onToast?("Лог трассировки скопирован")
            }
            .controlSize(.regular)
            .disabled(filteredEntries.isEmpty)

            if let feedback = exportFeedback {
                Text(feedback)
                    .font(.system(size: 11))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            } else if let exported = controller.lastExportedTraceURL {
                Button {
                    NSWorkspace.shared.activateFileViewerSelecting([exported])
                } label: {
                    Label(exported.lastPathComponent, systemImage: "folder")
                        .font(.system(size: 11))
                }
                .buttonStyle(.borderless)
                .foregroundStyle(AsiTheme.fluentBlue)
                .help("Показать последний экспорт в Finder")
            }

            Spacer()

            Button {
                if let url = controller.exportTraceBundle() {
                    exportFeedback = "Экспортировано: \(url.lastPathComponent)"
                    onToast?("Лог трассировки экспортирован на Рабочий стол")
                } else {
                    exportFeedback = "Не удалось экспортировать лог"
                }
            } label: {
                Label("Экспорт лога", systemImage: "square.and.arrow.up")
            }
            .buttonStyle(.borderedProminent)
            .tint(AsiTheme.fluentBlue)
            .controlSize(.regular)

            Button("Закрыть", action: onClose)
                .keyboardShortcut(.cancelAction)
                .controlSize(.regular)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 11)
        .background(Color(nsColor: .controlBackgroundColor).opacity(0.45))
    }

    private func color(for level: TraceLevel) -> Color {
        switch level {
        case .error, .assert:
            return AsiTheme.danger
        case .warn, .stderr:
            return AsiTheme.warning
        case .cmd:
            return AsiTheme.fluentBlue
        case .info:
            return .primary
        case .trace, .debug, .stdout:
            return .secondary
        }
    }
}
