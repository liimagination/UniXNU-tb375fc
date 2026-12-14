import SwiftUI
import UIKit
import UniformTypeIdentifiers

/// Active resumable downloads, local 8766 daemon health banner, direct `.ipa` import,
/// and downloaded/imported local `.ipa` package vault.
struct DownloadsView: View {
    @State private var showClearConfirmation = false
    @State private var showFileImporter = false
    @State private var inspectedRecord: LocalPackageRecord?

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var installCoordinator: InstallCoordinator
    @EnvironmentObject private var localOTAServer: LocalOTAServer

    private var l10n: L10n { appSettings.l10n }

    private var ipaContentTypes: [UTType] {
        var types: [UTType] = [.zip, .archive, .data]
        if let ipa = UTType(filenameExtension: "ipa") {
            types.insert(ipa, at: 0)
        }
        return types
    }

    var body: some View {
        Group {
            if downloadManager.orderedActiveDownloads.isEmpty &&
                downloadManager.vaultPackages.isEmpty &&
                !downloadManager.isImportingLocalIPA {
                VStack(spacing: 16) {
                    daemonStatusCard
                        .padding(.horizontal, 20)
                        .padding(.top, 12)

                    Spacer(minLength: 0)

                    ContentUnavailableView {
                        Label(l10n.downloadsEmpty, systemImage: "arrow.down.circle")
                    } description: {
                        Text(l10n.downloadsEmptyHint)
                    } actions: {
                        Button {
                            showFileImporter = true
                        } label: {
                            Label(l10n.downloadsImportIPA, systemImage: "square.and.arrow.down")
                                .font(.system(size: 15, weight: .semibold, design: .rounded))
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(UniShelfTheme.indigo)
                    }

                    Spacer(minLength: 0)
                }
            } else {
                List {
                    Section {
                        daemonStatusRow
                    }

                    if downloadManager.isImportingLocalIPA {
                        Section {
                            HStack(spacing: 12) {
                                ProgressView()
                                    .tint(UniShelfTheme.indigo)
                                Text(l10n.downloadsImportingIPA)
                                    .font(.subheadline.weight(.medium))
                                    .foregroundStyle(.secondary)
                            }
                            .padding(.vertical, 4)
                        }
                    }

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
        .task {
            await installCoordinator.checkLocalDaemonHealth()
        }
        .toolbar {
            ToolbarItemGroup(placement: .topBarTrailing) {
                Button {
                    showFileImporter = true
                } label: {
                    Label(l10n.downloadsImportIPA, systemImage: "square.and.arrow.down")
                }
                .disabled(downloadManager.isImportingLocalIPA)

                if !downloadManager.vaultPackages.isEmpty {
                    Button(l10n.downloadsClearAll, role: .destructive) {
                        showClearConfirmation = true
                    }
                }
            }
        }
        .fileImporter(
            isPresented: $showFileImporter,
            allowedContentTypes: ipaContentTypes,
            allowsMultipleSelection: false
        ) { result in
            switch result {
            case .success(let urls):
                guard let url = urls.first else { return }
                Task {
                    do {
                        let rec = try await downloadManager.importLocalIPA(from: url)
                        installCoordinator.pendingImportedRecord = rec
                    } catch {
                        installCoordinator.presentAlert(
                            title: "导入 .ipa 失败",
                            message: error.localizedDescription
                        )
                    }
                }
            case .failure(let err):
                installCoordinator.presentAlert(
                    title: "未能打开文件选择器",
                    message: err.localizedDescription
                )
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
                        if let minOS = rec.minOSVersion, !minOS.isEmpty {
                            LabeledContent("Min OS", value: minOS)
                        }
                        if let src = rec.sourceLabel, !src.isEmpty {
                            LabeledContent("Source", value: src)
                        }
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

    // MARK: - Local Daemon Status Banner

    private var daemonStatusCard: some View {
        daemonStatusRow
            .padding(.horizontal, 14)
            .padding(.vertical, 10)
            .background(
                RoundedRectangle(cornerRadius: 14, style: .continuous)
                    .fill(UniShelfTheme.cardBackground)
                    .overlay(
                        RoundedRectangle(cornerRadius: 14, style: .continuous)
                            .strokeBorder(
                                (installCoordinator.localDaemonOnline ? UniShelfTheme.success : Color.secondary).opacity(0.22),
                                lineWidth: 1
                            )
                    )
            )
    }

    private var daemonStatusRow: some View {
        HStack(spacing: 12) {
            Circle()
                .fill(installCoordinator.localDaemonOnline ? UniShelfTheme.success : Color.secondary.opacity(0.45))
                .frame(width: 10, height: 10)

            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 6) {
                    Text(l10n.daemonSectionTitle)
                        .font(.subheadline.weight(.semibold))
                    Text(installCoordinator.localDaemonOnline ? l10n.daemonOnline : l10n.daemonOffline)
                        .font(.system(size: 10, weight: .bold))
                        .foregroundStyle(installCoordinator.localDaemonOnline ? UniShelfTheme.success : .secondary)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(
                            Capsule().fill(
                                (installCoordinator.localDaemonOnline ? UniShelfTheme.success : Color.secondary).opacity(0.14)
                            )
                        )
                    if let ver = installCoordinator.localDaemonVersion, installCoordinator.localDaemonOnline {
                        Text(ver)
                            .font(.system(size: 10, weight: .semibold, design: .monospaced))
                            .foregroundStyle(UniShelfTheme.indigo)
                            .padding(.horizontal, 6)
                            .padding(.vertical, 2)
                            .background(Capsule().fill(UniShelfTheme.indigo.opacity(0.12)))
                    }
                    if installCoordinator.localDaemonBusy {
                        Text(l10n.daemonBusy)
                            .font(.system(size: 10, weight: .bold))
                            .foregroundStyle(UniShelfTheme.warning)
                            .padding(.horizontal, 6)
                            .padding(.vertical, 2)
                            .background(Capsule().fill(UniShelfTheme.warning.opacity(0.14)))
                    }
                }
                Text(installCoordinator.localEndpointURL)
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }

            Spacer()

            Button {
                Task { await installCoordinator.checkLocalDaemonHealth() }
            } label: {
                if installCoordinator.isCheckingDaemonHealth {
                    ProgressView()
                        .controlSize(.small)
                } else {
                    Image(systemName: "arrow.clockwise")
                        .font(.system(size: 14, weight: .semibold))
                }
            }
            .buttonStyle(.bordered)
            .controlSize(.small)
            .disabled(installCoordinator.isCheckingDaemonHealth)
            .accessibilityLabel(l10n.actionRefresh)
        }
    }

    // MARK: - Active Downloads & Vault Rows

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
        let matchedApp = repository.app(for: rec.bundleIdentifier)
        let isInstalling = installCoordinator.activeInstallBundleIDs.contains(rec.bundleIdentifier)
        let liveStatus = installCoordinator.activeInstallStatuses[rec.bundleIdentifier] ?? l10n.actionInstalling

        return HStack(spacing: 14) {
            AppIconView(
                iconURL: rec.iconURL,
                primaryHex: matchedApp?.primaryHex ?? "#4F46E5",
                accentHex: matchedApp?.accentHex ?? "#0D9488",
                category: matchedApp?.category ?? "utilities",
                size: 50,
                showDemoBadge: rec.isDemo
            )

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 6) {
                    Text(rec.appName)
                        .font(.headline)
                        .lineLimit(1)
                    verificationBadge(rec.verificationState)
                    if rec.sourceLabel != nil {
                        Text(l10n.downloadsLocalImportBadge)
                            .font(.system(size: 10, weight: .semibold))
                            .foregroundStyle(UniShelfTheme.indigo)
                            .padding(.horizontal, 6)
                            .padding(.vertical, 2)
                            .background(Capsule().fill(UniShelfTheme.indigo.opacity(0.12)))
                    }
                }
                Text("v\(rec.version) (Build \(rec.build)) • \(ByteFormatting.string(from: rec.sizeBytes))")
                    .font(.system(size: 12, design: .monospaced))
                    .foregroundStyle(.secondary)
                Text("\(rec.bundleIdentifier) • SHA-256: \(String(rec.computedSHA256.prefix(12)))…")
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.tertiary)
                    .lineLimit(1)
            }

            Spacer()

            if isInstalling {
                HStack(spacing: 5) {
                    ProgressView()
                        .controlSize(.mini)
                        .tint(UniShelfTheme.teal)
                    Text(liveStatus)
                        .font(.system(size: 12, weight: .semibold, design: .rounded))
                        .foregroundStyle(UniShelfTheme.teal)
                }
                .padding(.horizontal, 12)
                .frame(height: 30)
                .background(Capsule().fill(UniShelfTheme.teal.opacity(0.14)))
            } else {
                Button {
                    Task {
                        await installCoordinator.installLocalRecord(
                            rec,
                            repository: repository,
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
            }

            Menu {
                ForEach(AppInstallMethod.allCases) { method in
                    Button {
                        Task {
                            await installCoordinator.installLocalRecord(
                                rec,
                                repository: repository,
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
