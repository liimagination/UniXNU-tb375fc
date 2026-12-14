import SwiftUI
import UIKit

/// Animated GET / Download Progress Ring / RESUME / VERIFYING / INSTALL / UPDATE / OPEN pill button.
struct ActionPillButton: View {
    let app: CatalogApp
    var versionItem: AppVersionItem? = nil
    var prominent: Bool = false
    var onDarkSurface: Bool = false

    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var installCoordinator: InstallCoordinator
    @EnvironmentObject private var localOTAServer: LocalOTAServer
    @EnvironmentObject private var appSettings: AppSettingsStore

    private var targetVersion: String {
        versionItem?.version ?? app.version
    }

    private var downloadKey: String {
        downloadManager.key(bundleID: app.bundleIdentifier, version: targetVersion)
    }

    private var activeDownload: ActiveDownload? {
        downloadManager.activeDownload(for: app.bundleIdentifier, version: targetVersion)
    }

    private var localRecord: LocalPackageRecord? {
        downloadManager.localPackage(for: app.bundleIdentifier, version: targetVersion)
    }

    private var installedRecord: InstalledAppRecord? {
        installCoordinator.installedRecord(for: app.bundleIdentifier)
    }

    private var isInstalling: Bool {
        installCoordinator.activeInstallBundleIDs.contains(app.bundleIdentifier)
    }

    private var l10n: L10n { appSettings.l10n }

    var body: some View {
        Group {
            if isInstalling {
                let statusText = installCoordinator.activeInstallStatuses[app.bundleIdentifier] ?? l10n.actionInstalling
                pillLabel(text: statusText, showSpinner: true, accent: UniShelfTheme.teal)
            } else if let dl = activeDownload {
                if dl.isVerifying {
                    pillLabel(text: l10n.actionVerifying, showSpinner: true, accent: UniShelfTheme.indigo)
                } else if dl.isPaused {
                    Button {
                        downloadManager.resumeDownload(key: downloadKey)
                    } label: {
                        HStack(spacing: 4) {
                            Image(systemName: "arrow.clockwise")
                                .font(.system(size: 11, weight: .bold))
                            Text(l10n.actionResume)
                        }
                        .font(.system(size: 13, weight: .bold, design: .rounded))
                        .foregroundStyle(foregroundColor(for: .secondary))
                        .padding(.horizontal, 14)
                        .frame(minWidth: 78)
                        .frame(height: 32)
                        .background(Capsule().fill(backgroundColor(for: .secondary)))
                    }
                    .buttonStyle(.plain)
                } else {
                    Button {
                        downloadManager.pauseDownload(key: downloadKey)
                    } label: {
                        ZStack {
                            Circle()
                                .stroke(ringTrackColor, lineWidth: 2.8)
                            Circle()
                                .trim(from: 0, to: max(0.06, dl.fractionCompleted))
                                .stroke(
                                    onDarkSurface ? Color.white : UniShelfTheme.indigo,
                                    style: StrokeStyle(lineWidth: 2.8, lineCap: .round)
                                )
                                .rotationEffect(.degrees(-90))
                                .animation(.linear(duration: 0.2), value: dl.fractionCompleted)
                            RoundedRectangle(cornerRadius: 2.2, style: .continuous)
                                .fill(onDarkSurface ? Color.white : UniShelfTheme.indigo)
                                .frame(width: 9, height: 9)
                        }
                        .frame(width: 32, height: 32)
                        .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("\(l10n.actionPause) \(Int(dl.fractionCompleted * 100))%")
                }
            } else if let rec = localRecord {
                Button {
                    Task {
                        await installCoordinator.install(
                            app: app,
                            versionItem: versionItem,
                            localRecord: rec,
                            downloadManager: downloadManager,
                            localOTAServer: localOTAServer
                        )
                    }
                } label: {
                    let isInstalledSame = installedRecord?.version == rec.version
                    let text = isInstalledSame ? l10n.actionReinstall : l10n.actionInstall
                    let style: PillStyle = rec.verificationState == .mismatch ? .warning : .install
                    HStack(spacing: 4) {
                        if rec.verificationState == .matched {
                            Image(systemName: "checkmark.shield.fill")
                                .font(.system(size: 11, weight: .semibold))
                        } else if rec.verificationState == .mismatch {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.system(size: 11, weight: .semibold))
                        }
                        Text(text)
                    }
                    .font(.system(size: 13, weight: .bold, design: .rounded))
                    .foregroundStyle(foregroundColor(for: style))
                    .padding(.horizontal, 14)
                    .frame(minWidth: 78)
                    .frame(height: 32)
                    .background(Capsule().fill(backgroundColor(for: style)))
                }
                .buttonStyle(.plain)
            } else if let inst = installedRecord,
                      VersionComparator.isNewer(targetVersion, than: inst.version) {
                Button {
                    downloadManager.startDownload(app: app, versionItem: versionItem)
                } label: {
                    Text(l10n.actionUpdate)
                        .font(.system(size: 13, weight: .bold, design: .rounded))
                        .foregroundStyle(foregroundColor(for: .primary))
                        .padding(.horizontal, 16)
                        .frame(minWidth: 76)
                        .frame(height: 32)
                        .background(Capsule().fill(backgroundColor(for: .primary)))
                }
                .buttonStyle(.plain)
            } else if let inst = installedRecord,
                      inst.version == targetVersion,
                      let openURL = installCoordinator.canOpenInstalled(bundleID: app.bundleIdentifier) {
                Button {
                    UIApplication.shared.open(openURL)
                } label: {
                    Text(l10n.actionOpen)
                        .font(.system(size: 13, weight: .bold, design: .rounded))
                        .foregroundStyle(foregroundColor(for: .secondary))
                        .padding(.horizontal, 16)
                        .frame(minWidth: 74)
                        .frame(height: 32)
                        .background(Capsule().fill(backgroundColor(for: .secondary)))
                }
                .buttonStyle(.plain)
            } else {
                Button {
                    downloadManager.startDownload(app: app, versionItem: versionItem)
                } label: {
                    Text(l10n.actionGet)
                        .font(.system(size: 13, weight: .bold, design: .rounded))
                        .foregroundStyle(foregroundColor(for: prominent ? .primary : .secondary))
                        .padding(.horizontal, 18)
                        .frame(minWidth: 74)
                        .frame(height: 32)
                        .background(Capsule().fill(backgroundColor(for: prominent ? .primary : .secondary)))
                }
                .buttonStyle(.plain)
            }
        }
        .animation(.spring(response: 0.28, dampingFraction: 0.85), value: activeDownload != nil)
        .animation(.spring(response: 0.28, dampingFraction: 0.85), value: localRecord?.id)
    }

    private enum PillStyle {
        case primary
        case secondary
        case install
        case warning
    }

    private var ringTrackColor: Color {
        onDarkSurface ? Color.white.opacity(0.28) : UniShelfTheme.indigo.opacity(0.18)
    }

    private func foregroundColor(for style: PillStyle) -> Color {
        if onDarkSurface {
            switch style {
            case .warning: return .white
            default: return .white
            }
        }
        switch style {
        case .primary, .install, .warning: return .white
        case .secondary: return UniShelfTheme.indigo
        }
    }

    private func backgroundColor(for style: PillStyle) -> AnyShapeStyle {
        if onDarkSurface {
            switch style {
            case .warning: return AnyShapeStyle(UniShelfTheme.warning)
            case .install: return AnyShapeStyle(UniShelfTheme.teal.opacity(0.92))
            default: return AnyShapeStyle(Color.white.opacity(0.24))
            }
        }
        switch style {
        case .primary:
            return AnyShapeStyle(UniShelfTheme.brandGradient)
        case .install:
            return AnyShapeStyle(LinearGradient(colors: [UniShelfTheme.teal, UniShelfTheme.success], startPoint: .leading, endPoint: .trailing))
        case .warning:
            return AnyShapeStyle(UniShelfTheme.warning)
        case .secondary:
            return AnyShapeStyle(UniShelfTheme.indigo.opacity(0.12))
        }
    }

    private func pillLabel(text: String, showSpinner: Bool, accent: Color) -> some View {
        HStack(spacing: 5) {
            if showSpinner {
                ProgressView()
                    .controlSize(.mini)
                    .tint(onDarkSurface ? .white : accent)
            }
            Text(text)
                .font(.system(size: 12, weight: .semibold, design: .rounded))
                .foregroundStyle(onDarkSurface ? .white : accent)
        }
        .padding(.horizontal, 12)
        .frame(height: 32)
        .background(Capsule().fill(onDarkSurface ? Color.white.opacity(0.22) : accent.opacity(0.14)))
    }
}
