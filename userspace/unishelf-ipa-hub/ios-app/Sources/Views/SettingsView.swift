import SwiftUI

/// Language, installation coordinator, local NWListener OTA server, cache, and About UniShelf.
struct SettingsView: View {
    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var localOTAServer: LocalOTAServer
    @EnvironmentObject private var installCoordinator: InstallCoordinator

    private var l10n: L10n { appSettings.l10n }

    var body: some View {
        Form {
            Section(l10n.settingsAppearance) {
                Picker(l10n.settingsLanguage, selection: $appSettings.language) {
                    ForEach(AppLanguage.allCases) { lang in
                        Text(lang.displayName).tag(lang)
                    }
                }
            }

            Section {
                Picker(l10n.settingsDefaultMethod, selection: $installCoordinator.defaultMethod) {
                    ForEach(AppInstallMethod.allCases) { method in
                        Label(method.title(l10n: l10n), systemImage: method.symbol)
                            .tag(method)
                    }
                }

                VStack(alignment: .leading, spacing: 6) {
                    Text(l10n.settingsLocalEndpoint)
                        .font(.subheadline)
                    TextField("http://127.0.0.1:8766/install", text: $installCoordinator.localEndpointURL)
                        .font(.system(size: 13, design: .monospaced))
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                        .textFieldStyle(.roundedBorder)
                }
                .padding(.vertical, 4)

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
                        Text(installCoordinator.daemonURL(path: "/health")?.absoluteString ?? "http://127.0.0.1:8766/health")
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                    Button {
                        Task { await installCoordinator.checkLocalDaemonHealth() }
                    } label: {
                        if installCoordinator.isCheckingDaemonHealth {
                            ProgressView()
                                .controlSize(.small)
                        } else {
                            Label(l10n.actionRefresh, systemImage: "arrow.clockwise")
                                .font(.caption.weight(.semibold))
                        }
                    }
                    .buttonStyle(.bordered)
                    .disabled(installCoordinator.isCheckingDaemonHealth)
                }
                .padding(.vertical, 2)

                Toggle(isOn: $downloadManager.enforceSHA256) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(l10n.settingsVerifyHash)
                        Text(l10n.settingsVerifyHashDesc)
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                }
            } header: {
                Text(l10n.settingsInstaller)
            }

            Section(l10n.settingsLocalOTAServer) {
                HStack {
                    Circle()
                        .fill(localOTAServer.isRunning ? UniShelfTheme.success : Color.secondary.opacity(0.4))
                        .frame(width: 10, height: 10)
                    VStack(alignment: .leading, spacing: 2) {
                        Text(localOTAServer.isRunning ? l10n.settingsServerRunning : l10n.settingsServerStopped)
                            .font(.subheadline.weight(.semibold))
                        if !localOTAServer.lastStatusMessage.isEmpty {
                            Text(localOTAServer.lastStatusMessage)
                                .font(.system(size: 11, design: .monospaced))
                                .foregroundStyle(.secondary)
                        }
                    }
                    Spacer()
                    Button(localOTAServer.isRunning ? "Stop" : "Start") {
                        if localOTAServer.isRunning {
                            localOTAServer.stop()
                        } else {
                            localOTAServer.start()
                        }
                    }
                    .buttonStyle(.bordered)
                }
            }

            Section(l10n.settingsStorage) {
                LabeledContent(l10n.downloadsStorageUsed, value: ByteFormatting.string(from: downloadManager.totalVaultBytes))
                LabeledContent(l10n.vaultPackagesLabel, value: "\(downloadManager.vaultPackages.count)")
                Button("Clear Cached Remote Catalogs") {
                    repository.clearSourceCache()
                }
                Button(l10n.downloadsClearAll, role: .destructive) {
                    downloadManager.clearVault()
                }
                .disabled(downloadManager.vaultPackages.isEmpty)
            }

            Section(l10n.settingsAbout) {
                HStack(spacing: 14) {
                    UniShelfMark(size: 52)
                    VStack(alignment: .leading, spacing: 3) {
                        Text(l10n.brandBannerTitle)
                            .font(.headline)
                        Text("Version \(Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "1.0.0") (Build \(Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "1")) • dev.unishelf.hub")
                            .font(.system(size: 12, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                }
                .padding(.vertical, 4)

                Text(l10n.brandDisclaimer)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
        }
        .navigationTitle(l10n.settingsTitle)
        .task {
            await installCoordinator.checkLocalDaemonHealth()
        }
    }
}
