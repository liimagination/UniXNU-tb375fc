import SwiftUI

/// Compares catalog app versions against local vault packages and recorded installed versions.
struct UpdatesView: View {
    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var installCoordinator: InstallCoordinator

    private var l10n: L10n { appSettings.l10n }

    private var pendingUpdates: [(app: CatalogApp, currentVersion: String)] {
        repository.apps.compactMap { app in
            let installedVer = installCoordinator.installedRecord(for: app.bundleIdentifier)?.version
            let localVer = downloadManager.localPackage(for: app.bundleIdentifier)?.version
            guard let baseline = installedVer ?? localVer else { return nil }
            if VersionComparator.isNewer(app.version, than: baseline) {
                return (app, baseline)
            }
            return nil
        }
    }

    private var trackedRecords: [InstalledAppRecord] {
        installCoordinator.installedApps.values.sorted { $0.recordedAt > $1.recordedAt }
    }

    var body: some View {
        Group {
            if pendingUpdates.isEmpty && trackedRecords.isEmpty {
                ContentUnavailableView(
                    l10n.updatesAllCurrent,
                    systemImage: "checkmark.seal.fill",
                    description: Text(l10n.updatesAllCurrentHint)
                )
            } else {
                List {
                    if !pendingUpdates.isEmpty {
                        Section(l10n.updatesTitle) {
                            ForEach(pendingUpdates, id: \.app.id) { entry in
                                NavigationLink(value: entry.app) {
                                    VStack(alignment: .leading, spacing: 8) {
                                        HStack(spacing: 12) {
                                            AppIconView(
                                                iconURL: entry.app.iconURL,
                                                primaryHex: entry.app.primaryHex,
                                                accentHex: entry.app.accentHex,
                                                category: entry.app.category,
                                                size: 52
                                            )
                                            VStack(alignment: .leading, spacing: 3) {
                                                Text(entry.app.name)
                                                    .font(.headline)
                                                Text("v\(entry.currentVersion) → v\(entry.app.version)")
                                                    .font(.system(size: 12, weight: .semibold, design: .monospaced))
                                                    .foregroundStyle(UniShelfTheme.teal)
                                            }
                                            Spacer()
                                            ActionPillButton(app: entry.app, prominent: true)
                                        }
                                        Text(entry.app.latestReleaseNotes)
                                            .font(.subheadline)
                                            .foregroundStyle(.secondary)
                                            .lineLimit(2)
                                    }
                                    .padding(.vertical, 6)
                                }
                            }
                        }
                    }

                    if !trackedRecords.isEmpty {
                        Section(l10n.updatesTrackedSection) {
                            ForEach(trackedRecords) { rec in
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(rec.appName)
                                            .font(.headline)
                                        Text("\(rec.bundleIdentifier) • v\(rec.version)")
                                            .font(.system(size: 12, design: .monospaced))
                                            .foregroundStyle(.secondary)
                                    }
                                    Spacer()
                                    if let catalogApp = repository.app(for: rec.bundleIdentifier) {
                                        if VersionComparator.isNewer(catalogApp.version, than: rec.version) {
                                            Text("v\(catalogApp.version)")
                                                .font(.caption.weight(.bold))
                                                .foregroundStyle(UniShelfTheme.indigo)
                                        } else {
                                            Image(systemName: "checkmark.circle.fill")
                                                .foregroundStyle(UniShelfTheme.success)
                                        }
                                    }
                                }
                            }
                            .onDelete { offsets in
                                for i in offsets {
                                    installCoordinator.removeInstalledRecord(for: trackedRecords[i].bundleIdentifier)
                                }
                            }
                        }
                    }
                }
                .listStyle(.insetGrouped)
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(l10n.updatesTitle)
        .toolbar {
            ToolbarItem(placement: .topBarTrailing) {
                Button {
                    Task { await repository.refreshAll() }
                } label: {
                    if repository.isRefreshing {
                        ProgressView()
                    } else {
                        Label(l10n.actionRefresh, systemImage: "arrow.clockwise")
                    }
                }
            }
        }
        .refreshable {
            await repository.refreshAll()
        }
    }
}
