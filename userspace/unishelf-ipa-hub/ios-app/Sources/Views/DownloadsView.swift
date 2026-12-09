import SwiftUI
import UIKit

/// Active resumable downloads and downloaded local `.ipa` package vault.
struct DownloadsView: View {
    @State private var showClearConfirmation = false
    @State private var inspectedRecord: LocalPackageRecord?

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var installCoordinator: InstallCoordinator
    @EnvironmentObject private var localOTAServer: LocalOTAServer

    private var l10n: L10n { appSettings.l10n }

    var body: some View {
        Group {
            if downloadManager.orderedActiveDownloads.isEmpty && downloadManager.vaultPackages.isEmpty {
                ContentUnavailableView(
                    l10n.downloadsEmpty,
                    systemImage: "arrow.down.circle",
                    description: Text(l10n.downloadsEmptyHint)
                )
            } else {
                List {
                    if !downloadManager.orderedActiveDownloads.isEmpty {
                        Section(l10n.downloadsActive) {
                            ForEach(downloadManager.orderedActiveDownloads) { dl in
                                activeDownloadRow(dl)
                            }
                        }
                    }

                    if !downloadManager.vaultPackages.isEmpty {
                        Section {
                            ForEach(downloadManager.vaultPackages) { rec in
                                vaultRow(rec)
                            }
                            .onDelete { offsets in
                                for idx in offsets {
                                    downloadManager.deletePackage(downloadManager.vaultPackages[idx])
                                }
                            }
                        } header: {
                            HStack {
                                Text(l10n.downloadsVault)
                                Spacer()
                                Text("\(l10n.downloadsStorageUsed): \(ByteFormatting.string(from: downloadManager.totalVaultBytes))")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                }
                .listStyle(.insetGrouped)
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(l10n.downloadsTitle)
        .toolbar {
            if !downloadManager.vaultPackages.isEmpty {
                ToolbarItem(placement: .topBarTrailing) {
                    Button(l10n.downloadsClearAll, role: .destructive) {
                        showClearConfirmation = true
                    }
                }
            }
        }
        .confirmationDialog(
            l10n.downloadsClearAll,
            isPresented: $showClearConfirmation,
            titleVisibility: .visible
        ) {
            Button(l10n.actionDelete, role: .destructive) {
                downloadManager.clearVault()
            }
            Button(l10n.actionCancel, role: .cancel) {}
        }
        .sheet(item: $inspectedRecord) { rec in
            NavigationStack {
                List {
                    Section("Package") {
                        LabeledContent("Name", value: rec.appName)
                        LabeledContent("Bundle ID", value: rec.bundleIdentifier)
                        LabeledContent("Version", value: "\(rec.version) (\(rec.build))")
                        LabeledContent("File", value: rec.fileName)
                        LabeledContent("Size", value: ByteFormatting.string(from: rec.sizeBytes))
                    }
                    Section(l10n.detailActualHash) {
                        Text(rec.computedSHA256)
                            .font(.system(size: 12, design: .monospaced))
                            .textSelection(.enabled)
                        Button {
                            UIPasteboard.general.string = rec.computedSHA256
                        } label: {
                            Label(l10n.actionCopy, systemImage: "doc.on.doc")
                        }
                    }
                    if !rec.expectedSHA256.isEmpty {
                        Section(l10n.detailExpectedHash) {
                            Text(rec.expectedSHA256)
                                .font(.system(size: 12, design: .monospaced))
                                .textSelection(.enabled)
                        }
                    }
                }
                .navigationTitle(l10n.detailSHA256Title)
                .navigationBarTitleDisplayMode(.inline)
                .toolbar {
                    ToolbarItem(placement: .confirmationAction) {
                        Button(l10n.actionDone) { inspectedRecord = nil }
                    }
                }
            }
        }
    }

    private func activeDownloadRow(_ dl: ActiveDownload) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 12) {
                AppIconView(
                    iconURL: dl.iconURL,
                    primaryHex: "#4F46E5",
                    accentHex: "#0D9488",
                    category: "utilities",
                    size: 46,
                    showDemoBadge: dl.isDemo
                )
                VStack(alignment: .leading, spacing: 2) {
                    Text("\(dl.appName) v\(dl.version)")
                        .font(.headline)
                    if let err = dl.errorMessage {
                        Text(err)
                            .font(.caption)
                            .foregroundStyle(UniShelfTheme.danger)
                    } else if dl.isVerifying {
                        Text(l10n.actionVerifying)
                            .font(.caption)
                            .foregroundStyle(UniShelfTheme.indigo)
                    } else {
                        Text("\(ByteFormatting.string(from: dl.bytesWritten)) / \(ByteFormatting.string(from: max(dl.totalBytes, dl.expectedSizeBytes))) • \(ByteFormatting.speedString(bytesPerSecond: dl.bytesPerSecond))")
                            .font(.system(size: 12, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                }
                Spacer()
                if dl.isPaused {
                    Button {
                        downloadManager.resumeDownload(key: dl.id)
                    } label: {
                        Image(systemName: "play.circle.fill")
                            .font(.title2)
                            .foregroundStyle(UniShelfTheme.indigo)
                    }
                    .buttonStyle(.plain)
                } else if !dl.isVerifying {
                    Button {
                        downloadManager.pauseDownload(key: dl.id)
                    } label: {
                        Image(systemName: "pause.circle.fill")
                            .font(.title2)
                            .foregroundStyle(UniShelfTheme.indigo)
                    }
                    .buttonStyle(.plain)
                }
                Button(role: .destructive) {
                    downloadManager.cancelDownload(key: dl.id)
                } label: {
                    Image(systemName: "xmark.circle.fill")
                        .font(.title2)
                        .foregroundStyle(.secondary)
                }
                .buttonStyle(.plain)
            }
            ProgressView(value: dl.fractionCompleted)
                .tint(dl.isPaused ? .secondary : UniShelfTheme.indigo)
        }
        .padding(.vertical, 6)
    }

    private func vaultRow(_ rec: LocalPackageRecord) -> some View {
        let matchedApp = repository.app(for: rec.bundleIdentifier) ?? CatalogApp(
            bundleIdentifier: rec.bundleIdentifier,
            name: rec.appName,
            subtitle: rec.bundleIdentifier,
            developerName: "",
            category: "utilities",
            version: rec.version,
            build: rec.build,
            releaseDate: "",
            sizeBytes: rec.sizeBytes,
            sha256: rec.expectedSHA256,
            minOSVersion: "16.0",
            iconURL: rec.iconURL,
            bannerColorHex: "#4F46E5",
            bannerAccentHex: "#0D9488",
            screenshots: [],
            localizedDescription: "",
            versions: [],
            downloadURL: "",
            installManifestURL: rec.remoteManifestURL,
            license: "",
            homepageURL: "",
            isDemo: rec.isDemo
        )

        return HStack(spacing: 14) {
            AppIconView(
                iconURL: rec.iconURL,
                primaryHex: matchedApp.primaryHex,
                accentHex: matchedApp.accentHex,
                category: matchedApp.category,
                size: 50,
                showDemoBadge: rec.isDemo
            )

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 6) {
                    Text(rec.appName)
                        .font(.headline)
                    verificationBadge(rec.verificationState)
                }
                Text("v\(rec.version) (Build \(rec.build)) • \(ByteFormatting.string(from: rec.sizeBytes))")
                    .font(.system(size: 12, design: .monospaced))
                    .foregroundStyle(.secondary)
                Text("SHA-256: \(String(rec.computedSHA256.prefix(16)))…")
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.tertiary)
            }

            Spacer()

            Button {
                Task {
                    await installCoordinator.install(
                        app: matchedApp,
                        localRecord: rec,
                        downloadManager: downloadManager,
                        localOTAServer: localOTAServer
                    )
                }
            } label: {
                Text(l10n.actionInstall)
                    .font(.system(size: 13, weight: .bold, design: .rounded))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 14)
                    .frame(height: 30)
                    .background(Capsule().fill(rec.verificationState == .mismatch ? UniShelfTheme.warning : UniShelfTheme.teal))
            }
            .buttonStyle(.plain)

            Menu {
                ForEach(AppInstallMethod.allCases) { method in
                    Button {
                        Task {
                            await installCoordinator.install(
                                app: matchedApp,
                                localRecord: rec,
                                downloadManager: downloadManager,
                                localOTAServer: localOTAServer,
                                method: method
                            )
                        }
                    } label: {
                        Label(method.title(l10n: l10n), systemImage: method.symbol)
                    }
                }
                Divider()
                Button {
                    inspectedRecord = rec
                } label: {
                    Label(l10n.detailSHA256Title, systemImage: "lock.shield")
                }
                Button(role: .destructive) {
                    downloadManager.deletePackage(rec)
                } label: {
                    Label(l10n.actionDelete, systemImage: "trash")
                }
            } label: {
                Image(systemName: "ellipsis.circle")
                    .font(.title3)
                    .foregroundStyle(.secondary)
            }
        }
        .padding(.vertical, 6)
    }

    @ViewBuilder
    private func verificationBadge(_ state: HashVerificationState) -> some View {
        switch state {
        case .matched:
            Label(l10n.detailVerified, systemImage: "checkmark.shield.fill")
                .font(.system(size: 10, weight: .bold))
                .foregroundStyle(UniShelfTheme.success)
                .padding(.horizontal, 6)
                .padding(.vertical, 2)
                .background(Capsule().fill(UniShelfTheme.success.opacity(0.14)))
        case .mismatch:
            Label("Mismatch", systemImage: "exclamationmark.triangle.fill")
                .font(.system(size: 10, weight: .bold))
                .foregroundStyle(UniShelfTheme.danger)
                .padding(.horizontal, 6)
                .padding(.vertical, 2)
                .background(Capsule().fill(UniShelfTheme.danger.opacity(0.14)))
        case .unavailable:
            Text("SHA-256")
                .font(.system(size: 10, weight: .semibold, design: .monospaced))
                .foregroundStyle(.secondary)
                .padding(.horizontal, 6)
                .padding(.vertical, 2)
                .background(Capsule().fill(UniShelfTheme.tertiaryFill))
        }
    }
}
