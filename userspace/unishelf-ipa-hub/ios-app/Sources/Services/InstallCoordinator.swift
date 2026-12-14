import Foundation
import SwiftUI
import UIKit

/// Coordinates installing self-hosted / self-signed `.ipa` packages through clean,
/// user-selectable mechanisms:
///   1. Local HTTP installer daemon (`http://127.0.0.1:8766/install`) with `/health` probe & async `/status/<jobId>` polling
///   2. Remote/LAN `itms-services://?action=download-manifest&url=...` OTA manifest link
///   3. On-device loopback `LocalOTAServer` (`NWListener`) manifest + `.ipa` handoff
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
    @Published private(set) var activeInstallStatuses: [String: String] = [:]

    // Local 127.0.0.1:8766 installer daemon health state
    @Published private(set) var localDaemonOnline: Bool = false
    @Published private(set) var localDaemonVersion: String? = nil
    @Published private(set) var localDaemonBusy: Bool = false
    @Published private(set) var isCheckingDaemonHealth: Bool = false

    // Prompt shown after importing a local .ipa via Files app or "Open in UniShelf"
    @Published var pendingImportedRecord: LocalPackageRecord?
    @Published var shouldNavigateToDownloads: Bool = false

    @Published var alertTitle: String?
    @Published var alertMessage: String?
    @Published var pendingExportURL: URL?

    private let installedKey = "unishelf.installedApps.v1"

    private struct DaemonHealthResponse: Decodable {
        let ok: Bool?
        let service: String?
        let version: String?
        let port: Int?
        let busy: Bool?
    }

    private struct DaemonJobResponse: Decodable {
        let ok: Bool?
        let jobId: String?
        let status: String?
        let bundleIdentifier: String?
        let name: String?
        let version: String?
        let message: String?
        let error: String?
    }

    init() {
        if let raw = UserDefaults.standard.string(forKey: "unishelf.defaultInstallMethod"),
           let parsed = AppInstallMethod(rawValue: raw) {
            self.defaultMethod = parsed
        } else {
            self.defaultMethod = .localDaemonEndpoint
        }
        self.localEndpointURL = UserDefaults.standard.string(forKey: "unishelf.localEndpointURL")
            ?? "http://127.0.0.1:8766/install"
        loadInstalledRecords()
    }

    func daemonURL(path: String) -> URL? {
        let trimmed = localEndpointURL.trimmingCharacters(in: .whitespacesAndNewlines)
        guard var comps = URLComponents(string: trimmed),
              let scheme = comps.scheme?.lowercased(),
              scheme == "http" || scheme == "https",
              let host = comps.host, !host.isEmpty else {
            return nil
        }
        comps.path = path.hasPrefix("/") ? path : "/\(path)"
        comps.query = nil
        comps.fragment = nil
        return comps.url
    }

    /// Probes `GET /health` on the configured local installer daemon (e.g. `http://127.0.0.1:8766/health`).
    func checkLocalDaemonHealth() async {
        guard let healthURL = daemonURL(path: "/health") else {
            localDaemonOnline = false
            localDaemonVersion = nil
            localDaemonBusy = false
            return
        }

        isCheckingDaemonHealth = true
        defer { isCheckingDaemonHealth = false }

        do {
            var req = URLRequest(url: healthURL)
            req.httpMethod = "GET"
            req.timeoutInterval = 3.0
            req.cachePolicy = .reloadIgnoringLocalCacheData

            let (data, response) = try await URLSession.shared.data(for: req)
            let code = (response as? HTTPURLResponse)?.statusCode ?? 0
            if code == 200, let decoded = try? JSONDecoder().decode(DaemonHealthResponse.self, from: data), decoded.ok == true {
                localDaemonOnline = true
                localDaemonVersion = decoded.version
                localDaemonBusy = decoded.busy ?? false
            } else {
                localDaemonOnline = false
                localDaemonVersion = nil
                localDaemonBusy = false
            }
        } catch {
            localDaemonOnline = false
            localDaemonVersion = nil
            localDaemonBusy = false
        }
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

    func installLocalRecord(
        _ rec: LocalPackageRecord,
        repository: SourceRepository,
        downloadManager: DownloadManager,
        localOTAServer: LocalOTAServer,
        method overrideMethod: AppInstallMethod? = nil
    ) async {
        let matchedApp = repository.app(for: rec.bundleIdentifier) ?? CatalogApp(
            bundleIdentifier: rec.bundleIdentifier,
            name: rec.appName,
            subtitle: rec.sourceLabel ?? rec.bundleIdentifier,
            developerName: "",
            category: "utilities",
            version: rec.version,
            build: rec.build,
            releaseDate: "",
            sizeBytes: rec.sizeBytes,
            sha256: rec.expectedSHA256,
            minOSVersion: rec.minOSVersion ?? "16.0",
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
        await install(
            app: matchedApp,
            localRecord: rec,
            downloadManager: downloadManager,
            localOTAServer: localOTAServer,
            method: overrideMethod
        )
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
        activeInstallStatuses[bundleID] = "正在提交…"
        defer {
            activeInstallBundleIDs.remove(bundleID)
            activeInstallStatuses.removeValue(forKey: bundleID)
        }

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
            req.cachePolicy = .reloadIgnoringLocalCacheData
            req.setValue("application/json; charset=utf-8", forHTTPHeaderField: "Content-Type")
            req.httpBody = try JSONSerialization.data(withJSONObject: payload, options: [])

            let (data, response) = try await URLSession.shared.data(for: req)
            let code = (response as? HTTPURLResponse)?.statusCode ?? 0
            let decoded = try? JSONDecoder().decode(DaemonJobResponse.self, from: data)
            let bodyText = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""

            // Async job flow (HTTP 202 Accepted with {"jobId": "..."} from tb375fc-ipa-install v20as)
            if (200...299).contains(code), let jobId = decoded?.jobId, !jobId.isEmpty {
                localDaemonOnline = true
                localDaemonBusy = true
                await pollInstallJob(
                    jobId: jobId,
                    bundleID: bundleID,
                    appName: appName,
                    version: version
                )
                return
            }

            // Backward-compatible immediate 200 OK flow
            if (200...299).contains(code) {
                localDaemonOnline = true
                markInstalled(bundleID: bundleID, appName: appName, version: version)
                let summaryMsg = decoded?.message?.nilIfEmpty ?? (bodyText.isEmpty ? "OK" : bodyText)
                presentAlert(
                    title: "安装完成",
                    message: "\(app.displaySummary(name: appName, version: version))\n服务响应 (HTTP \(code))：\(summaryMsg)"
                )
            } else {
                let errMsg = decoded?.error?.nilIfEmpty
                    ?? decoded?.message?.nilIfEmpty
                    ?? (bodyText.isEmpty ? "请检查本地安装服务日志。" : bodyText)
                presentAlert(
                    title: "本地安装器返回错误 (HTTP \(code))",
                    message: errMsg
                )
            }
        } catch {
            localDaemonOnline = false
            presentAlert(
                title: "无法连接本地安装器",
                message: "地址：\(trimmed)\n错误：\(error.localizedDescription)\n\n提示：请确认本机守护进程 (127.0.0.1:8766) 已运行，或在「设置」中刷新状态 / 切换安装方式。"
            )
        }
    }

    private func pollInstallJob(
        jobId: String,
        bundleID: String,
        appName: String,
        version: String
    ) async {
        guard let statusURL = daemonURL(path: "/status/\(jobId)") else {
            presentAlert(title: "安装状态查询失败", message: "无法构造状态查询地址（jobId=\(jobId)）。")
            return
        }

        activeInstallStatuses[bundleID] = "排队中…"
        var consecutiveErrors = 0

        for _ in 0..<300 {
            do {
                var req = URLRequest(url: statusURL)
                req.httpMethod = "GET"
                req.timeoutInterval = 10
                req.cachePolicy = .reloadIgnoringLocalCacheData

                let (data, response) = try await URLSession.shared.data(for: req)
                let code = (response as? HTTPURLResponse)?.statusCode ?? 0
                if code == 200, let job = try? JSONDecoder().decode(DaemonJobResponse.self, from: data) {
                    consecutiveErrors = 0
                    let st = (job.status ?? "").lowercased()
                    let msg = job.message?.nilIfEmpty ?? job.error?.nilIfEmpty ?? ""
                    let effectiveBid = job.bundleIdentifier?.nilIfEmpty ?? bundleID

                    switch st {
                    case "queued":
                        activeInstallStatuses[bundleID] = "排队中…"
                    case "staging":
                        activeInstallStatuses[bundleID] = "正在暂存…"
                    case "installing":
                        activeInstallStatuses[bundleID] = "正在安装…"
                    case "succeeded":
                        activeInstallStatuses[bundleID] = "安装完成"
                        markInstalled(bundleID: effectiveBid, appName: appName, version: version)
                        Task { await checkLocalDaemonHealth() }
                        presentAlert(
                            title: "安装完成",
                            message: "\(app.displaySummary(name: appName, version: version)) 已成功安装到主屏幕。\n\(msg)"
                        )
                        return
                    case "failed":
                        Task { await checkLocalDaemonHealth() }
                        presentAlert(
                            title: "安装失败",
                            message: "\(app.displaySummary(name: appName, version: version)) 安装失败：\n\(msg.isEmpty ? "未知错误，请查看守护进程日志。" : msg)"
                        )
                        return
                    default:
                        if !st.isEmpty {
                            activeInstallStatuses[bundleID] = st
                        }
                    }
                } else if code == 404 {
                    presentAlert(
                        title: "安装任务已失效",
                        message: "本地安装服务未找到任务 \(jobId)（可能服务刚重启）。请重试安装。"
                    )
                    return
                } else {
                    consecutiveErrors += 1
                }
            } catch {
                consecutiveErrors += 1
                if consecutiveErrors >= 6 {
                    localDaemonOnline = false
                    presentAlert(
                        title: "安装状态轮询中断",
                        message: "无法获取任务 \(jobId) 状态：\(error.localizedDescription)"
                    )
                    return
                }
            }

            try? await Task.sleep(nanoseconds: 1_000_000_000)
        }

        Task { await checkLocalDaemonHealth() }
        presentAlert(
            title: "等待安装超时",
            message: "\(app.displaySummary(name: appName, version: version)) 超过 300 秒仍未返回结果（任务 \(jobId)）。大体积应用可能仍在后台完成安装。"
        )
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
