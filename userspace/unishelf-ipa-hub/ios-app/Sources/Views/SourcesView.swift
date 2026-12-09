import SwiftUI

/// Manage self-hosted UniShelf v1 & standard AltStore `source.json` feeds.
struct SourcesView: View {
    @State private var showAddSheet = false
    @State private var newURL = ""
    @State private var newName = ""
    @State private var lanHostInput = "192.168.1.10"
    @State private var lanPortInput = "8765"
    @State private var validationError: String?

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository

    private var l10n: L10n { appSettings.l10n }

    var body: some View {
        List {
            Section {
                ForEach(repository.sources) { source in
                    sourceRow(source)
                }
                .onDelete { offsets in
                    for i in offsets {
                        let s = repository.sources[i]
                        if !s.isBundledDemo {
                            repository.removeSource(id: s.id)
                        }
                    }
                }
            } header: {
                Text(l10n.sourcesTitle)
            } footer: {
                Text(l10n.sourcesSupportsHint)
            }

            if let err = repository.lastErrorBanner {
                Section {
                    Label(err, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(UniShelfTheme.warning)
                }
            }
        }
        .listStyle(.insetGrouped)
        .navigationTitle(l10n.sourcesTitle)
        .toolbar {
            ToolbarItemGroup(placement: .topBarTrailing) {
                Button {
                    Task { await repository.refreshAll() }
                } label: {
                    if repository.isRefreshing {
                        ProgressView()
                    } else {
                        Label(l10n.sourcesRefreshAll, systemImage: "arrow.clockwise")
                    }
                }
                Button {
                    validationError = nil
                    newURL = ""
                    newName = ""
                    showAddSheet = true
                } label: {
                    Label(l10n.actionAdd, systemImage: "plus")
                }
            }
        }
        .refreshable {
            await repository.refreshAll()
        }
        .sheet(isPresented: $showAddSheet) {
            addSourceSheet
        }
    }

    private func sourceRow(_ source: SourceRecord) -> some View {
        HStack(spacing: 14) {
            ZStack {
                RoundedRectangle(cornerRadius: 11, style: .continuous)
                    .fill(source.isBundledDemo ? UniShelfTheme.teal.opacity(0.15) : UniShelfTheme.indigo.opacity(0.15))
                    .frame(width: 42, height: 42)
                Image(systemName: source.isBundledDemo ? "shippingbox.fill" : "server.rack")
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundStyle(source.isBundledDemo ? UniShelfTheme.teal : UniShelfTheme.indigo)
            }

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 6) {
                    Text(source.displayName)
                        .font(.headline)
                    Text(source.schemaKind.rawValue)
                        .font(.system(size: 10, weight: .bold, design: .rounded))
                        .foregroundStyle(source.isBundledDemo ? UniShelfTheme.teal : UniShelfTheme.indigo)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(
                            Capsule().fill((source.isBundledDemo ? UniShelfTheme.teal : UniShelfTheme.indigo).opacity(0.12))
                        )
                }

                Text(source.urlString)
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)

                HStack(spacing: 8) {
                    Text("\(source.appCount) \(l10n.appsCountSuffix)")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    if let synced = source.lastSynced {
                        Text("• \(synced.formatted(date: .omitted, time: .shortened))")
                            .font(.caption)
                            .foregroundStyle(.tertiary)
                    }
                }

                if let err = source.lastError {
                    Text(err)
                        .font(.caption2)
                        .foregroundStyle(UniShelfTheme.danger)
                        .lineLimit(2)
                }
            }

            Spacer()

            if !source.isBundledDemo {
                Button {
                    Task { await repository.refreshSource(id: source.id) }
                } label: {
                    Image(systemName: "arrow.clockwise")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(UniShelfTheme.indigo)
                }
                .buttonStyle(.borderless)
            }

            Toggle("", isOn: Binding(
                get: { source.isEnabled },
                set: { repository.toggleSource(id: source.id, enabled: $0) }
            ))
            .labelsHidden()
        }
        .padding(.vertical, 4)
        .swipeActions(edge: .trailing) {
            if !source.isBundledDemo {
                Button(role: .destructive) {
                    repository.removeSource(id: source.id)
                } label: {
                    Label(l10n.actionDelete, systemImage: "trash")
                }
            }
        }
    }

    private var addSourceSheet: some View {
        NavigationStack {
            Form {
                Section {
                    TextField(l10n.sourcesURLPlaceholder, text: $newURL)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    TextField("Display Name (Optional)", text: $newName)
                } header: {
                    Text("JSON Source URL")
                } footer: {
                    Text(l10n.sourcesSupportsHint)
                }

                Section(l10n.sourcesQuickLAN) {
                    HStack {
                        TextField("IP / Host", text: $lanHostInput)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                        Text(":")
                        TextField("8765", text: $lanPortInput)
                            .keyboardType(.numberPad)
                            .frame(width: 68)
                    }
                    HStack(spacing: 12) {
                        Button("UniShelf v1") {
                            newURL = "http://\(lanHostInput):\(lanPortInput)/api/v1/catalog.json"
                            if newName.isEmpty { newName = "LAN UniShelf (\(lanHostInput))" }
                        }
                        .buttonStyle(.bordered)
                        Button("AltStore source.json") {
                            newURL = "http://\(lanHostInput):\(lanPortInput)/source.json"
                            if newName.isEmpty { newName = "LAN Source (\(lanHostInput))" }
                        }
                        .buttonStyle(.bordered)
                    }
                }

                if let err = validationError {
                    Section {
                        Text(err)
                            .font(.footnote)
                            .foregroundStyle(UniShelfTheme.danger)
                    }
                }
            }
            .navigationTitle(l10n.sourcesAddTitle)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button(l10n.actionCancel) { showAddSheet = false }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button(l10n.actionAdd) {
                        Task {
                            if let err = await repository.addSource(urlString: newURL, displayName: newName) {
                                validationError = err
                            } else {
                                showAddSheet = false
                            }
                        }
                    }
                    .disabled(newURL.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                }
            }
        }
    }
}
