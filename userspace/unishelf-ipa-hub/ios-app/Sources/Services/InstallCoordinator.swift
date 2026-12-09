import Foundation
import SwiftUI
import UIKit

/// Coordinates installing self-hosted / self-signed `.ipa` packages through clean,
/// user-selectable mechanisms:
///   1. Remote/LAN `itms-services://?action=download-manifest&url=...` OTA manifest link
///   2. On-device loopback `LocalOTAServer` (`NWListener`) manifest + `.ipa` handoff
///   3. Configurable local HTTP installer webhook (for devices with a companion installer daemon)
///   4. Standard iPadOS Share Sheet / Files export (`UIActivityViewController`)
@MainActor
final class InstallCoordinator: ObservableObject {
    @Published var defaultMethod: AppInstallMethod {
        didSet { UserDefaults.standard.set(defaultMethod.rawValue, forKey: "unishelf.defaultInstallMethod") }
    }
    @Published var localEndpointURL: String {
        didSet { UserDefaults.standard.set(localEndpointURL, forKey: "unishelf.localEndpointURL") }
    }
    @Published private(set) var installedApps: [String: InstalledAppRecord] = [:]
    @Published private(set) var activeInstallBundleIDs: Set<String> = []
    @Published var alertTitle: String?
    @Published var alertMessage: String?
    @Published var pendingExportURL: URL?

    private let installedKey = "unishelf.installedApps.v1"

    init() {
        if let raw = UserDefaults.standard.string(forKey: "unishelf.defaultInstallMethod"),
           let parsed = AppInstallMethod(rawValue: raw) {
            self.defaultMethod = parsed
        } else {
            self.defaultMethod = .remoteOTA
        }
        self.localEndpointURL = UserDefaults.standard.string(forKey: "unishelf.localEndpointURL")
            ?? "http://127.0.0.1:8766/install"
        loadInstalledRecords()
    }

    func installedRecord(for bundleID: String) -> InstalledAppRecord? {
        installedApps[bundleID]
    }

    func markInstalled(bundleID: String, appName: String, version: String, urlScheme: String? = nil) {
        installedApps[bundleID] = InstalledAppRecord(
            bundleIdentifier: bundleID,
            appName: appName,
            version: version,
            urlScheme: urlScheme,
            recordedAt: Date()
        )
        persistInstalledRecords()
    }

    func removeInstalledRecord(for bundleID: String) {
        installedApps.removeValue(forKey: bundleID)
        persistInstalledRecords()
    }

    func canOpenInstalled(bundleID: String) -> URL? {
        guard let scheme = installedApps[bundleID]?.urlScheme, !scheme.isEmpty,
              let url = URL(string: "\(scheme)://") else {
            return nil
        }
        return UIApplication.shared.canOpenURL(url) ? url : nil
    }

    func install(
        app: CatalogApp,
        versionItem: AppVersionItem? = nil,
        localRecord: LocalPackageRecord? = nil,
        downloadManager: DownloadManager,
        localOTAServer: LocalOTAServer,
        method overrideMethod: AppInstallMethod? = nil
    ) async {
        let method = overrideMethod ?? defaultMethod
        let versionStr = localRecord?.version ?? versionItem?.version ?? app.version

        if let rec = localRecord,
           rec.verificationState == .mismatch,
           downloadManager.enforceSHA256 {
            presentAlert(
                title: "SHA-256 校验未通过",
                message: "\(app.name) v\(versionStr) 的本地文件摘要与软件源声明不一致。已按安全设置阻止安装；请删除后重新下载。"
            )
            return
        }

        switch method {
        case .remoteOTA:
            let manifestStr = localRecord?.remoteManifestURL
                .nilIfEmpty
                ?? versionItem?.installManifestURL?.nilIfEmpty
                ?? app.installManifestURL
            await triggerItmsServices(manifestURLString: manifestStr, appName: app.name, version: versionStr, bundleID: app.bundleIdentifier)

        case .localLoopbackOTA:
            guard let rec = localRecord else {
                presentAlert(
                    title: "需要先下载 .ipa",
                    message: "本机 loopback OTA 安装需要先将 \(app.name) v\(versionStr) 下载到本地包库。"
                )
                return
            }
            let fileURL = downloadManager.fileURL(for: rec)
            if !localOTAServer.isRunning {
                localOTAServer.start()
                try? await Task.sleep(nanoseconds: 250_000_000)
            }
            guard let urls = localOTAServer.register(record: rec, fileURL: fileURL) else {
                presentAlert(
                    title: "本机 OTA 服务未就绪",
                    message: "请稍后重试，或在「设置」中检查 loopback 服务状态。"
                )
                return
            }
            await triggerItmsServices(
                manifestURLString: urls.manifestURL.absoluteString,
                appName: app.name,
                version: versionStr,
                bundleID: app.bundleIdentifier,
                extraNote: "本地清单地址：\(urls.manifestURL.absoluteString)\n注意：标准 iPadOS 系统 OTA 安装通常要求受信任的 HTTPS 证书；若为开发/自建环境，也可使用「推送至本地安装器服务」或「导出 .ipa」。"
            )

        case .localDaemonEndpoint:
            await postToLocalInstallerEndpoint(
                bundleID: app.bundleIdentifier,
                appName: app.name,
                version: versionStr,
                localRecord: localRecord,
                remoteDownloadURL: versionItem?.downloadURL ?? app.downloadURL,
                downloadManager: downloadManager,
                localOTAServer: localOTAServer
            )

        case .shareExport:
            guard let rec = localRecord else {
                presentAlert(
                    title: "需要先下载 .ipa",
                    message: "请先点击「获取」下载 \(app.name) v\(versionStr)，再导出或分享 .ipa 文件。"
                )
                return
            }
            let fileURL = downloadManager.fileURL(for: rec)
            guard FileManager.default.fileExists(atPath: fileURL.path) else {
                presentAlert(title: "文件不存在", message: "本地安装包已被移除，请重新下载。")
                return
            }
            pendingExportURL = fileURL
        }
    }

    private func triggerItmsServices(
        manifestURLString: String,
        appName: String,
        version: String,
        bundleID: String,
        extraNote: String? = nil
    ) async {
        guard !manifestURLString.isEmpty,
              let encoded = manifestURLString.addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed),
              let itmsURL = URL(string: "itms-services://?action=download-manifest&url=\(encoded)") else {
            presentAlert(
                title: "缺少 OTA 清单地址",
                message: "该软件源条目未提供 manifest.plist 地址（例如外部 AltStore 源）。请先下载 .ipa 后使用「导出 / 共享」或「本机安装器服务」。"
            )
            return
        }

        activeInstallBundleIDs.insert(bundleID)
        defer { activeInstallBundleIDs.remove(bundleID) }

        let opened = await UIApplication.shared.open(itmsURL)
        if opened {
            markInstalled(bundleID: bundleID, appName: appName, version: version)
        } else {
            var details = "无法拉起系统 OTA 安装链接：\n\(itmsURL.absoluteString)"
            if let extraNote {
                details += "\n\n\(extraNote)"
            }
            presentAlert(title: "未能启动 OTA 安装", message: details)
        }
    }

    private func postToLocalInstallerEndpoint(
        bundleID: String,
        appName: String,
        version: String,
        localRecord: LocalPackageRecord?,
        remoteDownloadURL: String,
        downloadManager: DownloadManager,
        localOTAServer: LocalOTAServer
    ) async {
        let trimmed = localEndpointURL.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let endpoint = URL(string: trimmed),
              let scheme = endpoint.scheme?.lowercased(),
              scheme == "http" || scheme == "https" else {
            presentAlert(title: "无效的 Endpoint", message: "请在「设置」中配置有效的本地安装器 HTTP 地址。")
            return
        }

        activeInstallBundleIDs.insert(bundleID)
        defer { activeInstallBundleIDs.remove(bundleID) }

        var payload: [String: String] = [
            "bundleIdentifier": bundleID,
            "name": appName,
            "version": version,
            "downloadURL": remoteDownloadURL,
        ]
        if let rec = localRecord {
            let fileURL = downloadManager.fileURL(for: rec)
            payload["localPath"] = fileURL.path
            payload["sha256"] = rec.computedSHA256
            if !localOTAServer.isRunning {
                localOTAServer.start()
                try? await Task.sleep(nanoseconds: 200_000_000)
            }
            if let urls = localOTAServer.register(record: rec, fileURL: fileURL) {
                payload["loopbackPackageURL"] = urls.packageURL.absoluteString
                payload["loopbackManifestURL"] = urls.manifestURL.absoluteString
            }
        }

        do {
            var req = URLRequest(url: endpoint)
            req.httpMethod = "POST"
            req.timeoutInterval = 15
            req.setValue("application/json; charset=utf-8", forHTTPHeaderField: "Content-Type")
            req.httpBody = try JSONSerialization.data(withJSONObject: payload, options: [])

            let (data, response) = try await URLSession.shared.data(for: req)
            let code = (response as? HTTPURLResponse)?.statusCode ?? 0
            let bodyText = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            if (200...299).contains(code) {
                markInstalled(bundleID: bundleID, appName: appName, version: version)
                presentAlert(
                    title: "已提交至本地安装器",
                    message: "\(app.displaySummary(name: appName, version: version))\n服务响应 (HTTP \(code))：\(bodyText.isEmpty ? "OK" : bodyText)"
                )
            } else {
                presentAlert(
                    title: "本地安装器返回错误 (HTTP \(code))",
                    message: bodyText.isEmpty ? "请检查本地安装服务日志。" : bodyText
                )
            }
        } catch {
            presentAlert(
                title: "无法连接本地安装器",
                message: "地址：\(trimmed)\n错误：\(error.localizedDescription)\n\n提示：您可以在「设置」中切换为 OTA 清单安装或使用「导出 .ipa」。"
            )
        }
    }

    func presentAlert(title: String, message: String) {
        self.alertTitle = title
        self.alertMessage = message
    }

    private func loadInstalledRecords() {
        guard let data = UserDefaults.standard.data(forKey: installedKey),
              let decoded = try? JSONDecoder().decode([InstalledAppRecord].self, from: data) else {
            return
        }
        installedApps = Dictionary(uniqueKeysWithValues: decoded.map { ($0.bundleIdentifier, $0) })
    }

    private func persistInstalledRecords() {
        let list = Array(installedApps.values)
        if let data = try? JSONEncoder().encode(list) {
            UserDefaults.standard.set(data, forKey: installedKey)
        }
    }
}

private enum app {
    static func displaySummary(name: String, version: String) -> String {
        "\(name) v\(version)"
    }
}

private extension String {
    var nilIfEmpty: String? {
        isEmpty ? nil : self
    }
}

/// Standard iPadOS UIActivityViewController bridge for exporting `.ipa` files to Files / AirDrop.
struct ShareSheetView: UIViewControllerRepresentable {
    let items: [Any]

    func makeUIViewController(context: Context) -> UIActivityViewController {
        UIActivityViewController(activityItems: items, applicationActivities: nil)
    }

    func updateUIViewController(_ uiViewController: UIActivityViewController, context: Context) {}
}
