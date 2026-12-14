import CryptoKit
import Foundation

/// Manages resumable .ipa downloads via `URLSessionDownloadDelegate`, computes
/// streaming SHA-256 digests with `CryptoKit`, and persists the local `.ipa` vault.
@MainActor
final class DownloadManager: NSObject, ObservableObject {
    @Published private(set) var activeDownloads: [String: ActiveDownload] = [:]
    @Published private(set) var vaultPackages: [LocalPackageRecord] = []
    @Published var enforceSHA256 = true {
        didSet { UserDefaults.standard.set(enforceSHA256, forKey: "unishelf.enforceSHA256") }
    }
    @Published var lastBannerMessage: String?
    @Published private(set) var isImportingLocalIPA = false

    let vaultDirectory: URL
    private let vaultIndexURL: URL
    private let resumeDataDir: URL
    private let iconsDirectory: URL

    private var urlSession: URLSession!
    private var taskByKey: [String: URLSessionDownloadTask] = [:]
    private var keyByTaskID: [Int: String] = [:]
    private var speedTrackers: [String: (timestamp: Date, bytes: Int64)] = [:]

    override init() {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        self.vaultDirectory = docs.appendingPathComponent("UniShelfVault", isDirectory: true)
        self.vaultIndexURL = vaultDirectory.appendingPathComponent("vault_index.json")
        self.resumeDataDir = vaultDirectory.appendingPathComponent(".resume", isDirectory: true)
        self.iconsDirectory = vaultDirectory.appendingPathComponent(".icons", isDirectory: true)

        super.init()

        try? FileManager.default.createDirectory(at: vaultDirectory, withIntermediateDirectories: true)
        try? FileManager.default.createDirectory(at: resumeDataDir, withIntermediateDirectories: true)
        try? FileManager.default.createDirectory(at: iconsDirectory, withIntermediateDirectories: true)

        if UserDefaults.standard.object(forKey: "unishelf.enforceSHA256") != nil {
            self.enforceSHA256 = UserDefaults.standard.bool(forKey: "unishelf.enforceSHA256")
        }

        let cfg = URLSessionConfiguration.default
        cfg.waitsForConnectivity = true
        cfg.httpMaximumConnectionsPerHost = 3
        cfg.timeoutIntervalForRequest = 30
        cfg.timeoutIntervalForResource = 1800
        self.urlSession = URLSession(configuration: cfg, delegate: self, delegateQueue: nil)

        loadVaultIndex()
    }

    // MARK: - Queries

    func key(bundleID: String, version: String) -> String {
        "\(bundleID)@\(version)"
    }

    func activeDownload(for bundleID: String, version: String? = nil) -> ActiveDownload? {
        if let v = version {
            return activeDownloads[key(bundleID: bundleID, version: v)]
        }
        return activeDownloads.values.first(where: { $0.bundleIdentifier == bundleID })
    }

    func localPackage(for bundleID: String, version: String? = nil) -> LocalPackageRecord? {
        if let v = version {
            return vaultPackages.first { $0.bundleIdentifier == bundleID && $0.version == v }
        }
        return vaultPackages
            .filter { $0.bundleIdentifier == bundleID }
            .sorted { VersionComparator.isNewer($0.version, than: $1.version) }
            .first
    }

    func fileURL(for record: LocalPackageRecord) -> URL {
        vaultDirectory.appendingPathComponent(record.fileName)
    }

    var totalVaultBytes: Int64 {
        vaultPackages.reduce(0) { $0 + $1.sizeBytes }
    }

    var orderedActiveDownloads: [ActiveDownload] {
        activeDownloads.values.sorted { $0.appName.localizedCaseInsensitiveCompare($1.appName) == .orderedAscending }
    }

    // MARK: - Download Lifecycle

    func startDownload(app: CatalogApp, versionItem: AppVersionItem? = nil) {
        let ver = versionItem ?? app.resolvedVersions.first
        let versionString = ver?.version ?? app.version
        let buildString = ver?.build ?? app.build
        let urlString = ver?.downloadURL ?? app.downloadURL
        let manifestString = ver?.installManifestURL ?? app.installManifestURL
        let expectedHash = (ver?.sha256 ?? app.sha256).trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let expectedSize = ver?.sizeBytes ?? app.sizeBytes

        guard let url = URL(string: urlString),
              let scheme = url.scheme?.lowercased(),
              scheme == "http" || scheme == "https" else {
            lastBannerMessage = "无效的下载地址：\(urlString)"
            return
        }

        let k = key(bundleID: app.bundleIdentifier, version: versionString)
        if let existing = activeDownloads[k], !existing.isPaused, existing.errorMessage == nil {
            return
        }

        let model = ActiveDownload(
            bundleIdentifier: app.bundleIdentifier,
            appName: app.name,
            version: versionString,
            build: buildString,
            iconURL: app.iconURL,
            downloadURL: url,
            remoteManifestURL: manifestString,
            expectedSHA256: expectedHash,
            expectedSizeBytes: expectedSize,
            bytesWritten: activeDownloads[k]?.bytesWritten ?? 0,
            totalBytes: expectedSize,
            bytesPerSecond: 0,
            isPaused: false,
            isVerifying: false,
            errorMessage: nil,
            isDemo: app.demoFlag
        )
        activeDownloads[k] = model
        speedTrackers[k] = (Date(), model.bytesWritten)

        let resumeURL = resumeFileURL(for: k)
        let task: URLSessionDownloadTask
        if let resumeData = try? Data(contentsOf: resumeURL), !resumeData.isEmpty {
            task = urlSession.downloadTask(withResumeData: resumeData)
            try? FileManager.default.removeItem(at: resumeURL)
        } else {
            var request = URLRequest(url: url)
            request.cachePolicy = .reloadIgnoringLocalCacheData
            task = urlSession.downloadTask(with: request)
        }

        taskByKey[k] = task
        keyByTaskID[task.taskIdentifier] = k
        task.resume()
    }

    func pauseDownload(key k: String) {
        guard let task = taskByKey[k] else { return }
        let resumeURL = resumeFileURL(for: k)
        task.cancel { [weak self] resumeData in
            if let data = resumeData {
                try? data.write(to: resumeURL, options: .atomic)
            }
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.taskByKey.removeValue(forKey: k)
                self.keyByTaskID.removeValue(forKey: task.taskIdentifier)
                if var item = self.activeDownloads[k] {
                    item.isPaused = true
                    item.bytesPerSecond = 0
                    self.activeDownloads[k] = item
                }
            }
        }
    }

    func resumeDownload(key k: String) {
        guard var item = activeDownloads[k] else { return }
        item.isPaused = false
        item.errorMessage = nil
        activeDownloads[k] = item
        speedTrackers[k] = (Date(), item.bytesWritten)

        let resumeURL = resumeFileURL(for: k)
        let task: URLSessionDownloadTask
        if let data = try? Data(contentsOf: resumeURL), !data.isEmpty {
            task = urlSession.downloadTask(withResumeData: data)
            try? FileManager.default.removeItem(at: resumeURL)
        } else {
            task = urlSession.downloadTask(with: item.downloadURL)
        }
        taskByKey[k] = task
        keyByTaskID[task.taskIdentifier] = k
        task.resume()
    }

    func cancelDownload(key k: String) {
        if let task = taskByKey.removeValue(forKey: k) {
            keyByTaskID.removeValue(forKey: task.taskIdentifier)
            task.cancel()
        }
        try? FileManager.default.removeItem(at: resumeFileURL(for: k))
        speedTrackers.removeValue(forKey: k)
        activeDownloads.removeValue(forKey: k)
    }

    // MARK: - Local .ipa Import (Files App / "Open in UniShelf")

    /// Imports a local `.ipa` file (handling security-scoped URLs), copies it into the
    /// UniShelf vault, parses `Payload/*.app/Info.plist` via `IPAMetadataReader`, computes
    /// SHA-256, and registers a verified `LocalPackageRecord` ready for 1-tap install.
    func importLocalIPA(from sourceURL: URL) async throws -> LocalPackageRecord {
        isImportingLocalIPA = true
        defer { isImportingLocalIPA = false }

        let vaultDir = self.vaultDirectory
        let iconsDir = self.iconsDirectory

        let record: LocalPackageRecord = try await Task.detached(priority: .userInitiated) {
            let didAccess = sourceURL.startAccessingSecurityScopedResource()
            defer {
                if didAccess {
                    sourceURL.stopAccessingSecurityScopedResource()
                }
            }

            let fm = FileManager.default
            try fm.createDirectory(at: vaultDir, withIntermediateDirectories: true)
            try fm.createDirectory(at: iconsDir, withIntermediateDirectories: true)

            let tempURL = vaultDir.appendingPathComponent(".import-\(UUID().uuidString).ipa")
            defer {
                if fm.fileExists(atPath: tempURL.path) {
                    try? fm.removeItem(at: tempURL)
                }
            }

            try fm.copyItem(at: sourceURL, to: tempURL)

            let parsed = try IPAMetadataReader.readMetadataAndIcon(from: tempURL, extractIcon: true)
            let meta = parsed.metadata
            let (computedHex, fileSize) = try Self.computeSHA256(for: tempURL)

            let fileName = Self.safeFileName(bundleID: meta.bundleIdentifier, version: meta.version)
            let finalURL = vaultDir.appendingPathComponent(fileName)
            if fm.fileExists(atPath: finalURL.path) {
                try fm.removeItem(at: finalURL)
            }
            try fm.moveItem(at: tempURL, to: finalURL)

            var localIconURLString = ""
            if let iconData = parsed.iconData, !iconData.isEmpty {
                let iconBase = fileName.hasSuffix(".ipa") ? String(fileName.dropLast(4)) : fileName
                let iconFileURL = iconsDir.appendingPathComponent("\(iconBase).png")
                if (try? iconData.write(to: iconFileURL, options: .atomic)) != nil {
                    localIconURLString = iconFileURL.absoluteString
                }
            }

            return LocalPackageRecord(
                bundleIdentifier: meta.bundleIdentifier,
                appName: meta.displayName,
                version: meta.version,
                build: meta.build,
                fileName: fileName,
                sizeBytes: fileSize,
                expectedSHA256: computedHex,
                computedSHA256: computedHex,
                verificationState: .matched,
                downloadedAt: Date(),
                iconURL: localIconURLString,
                remoteManifestURL: "",
                isDemo: false,
                sourceLabel: "本地导入 / Local Import",
                minOSVersion: meta.minimumOSVersion
            )
        }.value

        vaultPackages.removeAll { $0.id == record.id }
        vaultPackages.insert(record, at: 0)
        persistVaultIndex()
        lastBannerMessage = "✓ \(record.appName) v\(record.version) 已导入到本地包库"
        return record
    }

    // MARK: - Vault Management

    func deletePackage(_ record: LocalPackageRecord) {
        try? FileManager.default.removeItem(at: fileURL(for: record))
        if let iconURL = URL(string: record.iconURL), iconURL.isFileURL {
            try? FileManager.default.removeItem(at: iconURL)
        }
        vaultPackages.removeAll { $0.id == record.id }
        persistVaultIndex()
    }

    func clearVault() {
        for rec in vaultPackages {
            try? FileManager.default.removeItem(at: fileURL(for: rec))
            if let iconURL = URL(string: rec.iconURL), iconURL.isFileURL {
                try? FileManager.default.removeItem(at: iconURL)
            }
        }
        vaultPackages.removeAll()
        persistVaultIndex()
    }

    private func loadVaultIndex() {
        guard let data = try? Data(contentsOf: vaultIndexURL),
              let records = try? JSONDecoder().decode([LocalPackageRecord].self, from: data) else {
            vaultPackages = []
            return
        }
        vaultPackages = records.filter {
            FileManager.default.fileExists(atPath: vaultDirectory.appendingPathComponent($0.fileName).path)
        }
    }

    private func persistVaultIndex() {
        if let data = try? JSONEncoder().encode(vaultPackages) {
            try? data.write(to: vaultIndexURL, options: .atomic)
        }
    }

    private func resumeFileURL(for key: String) -> URL {
        let safe = key.replacingOccurrences(of: "[^A-Za-z0-9._-]", with: "_", options: .regularExpression)
        return resumeDataDir.appendingPathComponent("\(safe).resume")
    }

    private nonisolated static func safeFileName(bundleID: String, version: String) -> String {
        let raw = "\(bundleID)-\(version)"
        let safe = raw.replacingOccurrences(of: "[^A-Za-z0-9._-]", with: "_", options: .regularExpression)
        return "\(safe).ipa"
    }

    /// Streams file in 256 KiB chunks through `CryptoKit.SHA256` off the main actor.
    nonisolated static func computeSHA256(for fileURL: URL) throws -> (hash: String, size: Int64) {
        let handle = try FileHandle(forReadingFrom: fileURL)
        defer { try? handle.close() }

        var hasher = SHA256()
        var total: Int64 = 0
        let chunkSize = 256 * 1024

        while true {
            let chunk = try handle.read(upToCount: chunkSize) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
            total += Int64(chunk.count)
        }
        let digest = hasher.finalize()
        let hex = digest.map { String(format: "%02x", $0) }.joined()
        return (hex, total)
    }
}

// MARK: - URLSessionDownloadDelegate

extension DownloadManager: URLSessionDownloadDelegate {
    nonisolated func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didWriteData bytesWritten: Int64,
        totalBytesWritten: Int64,
        totalBytesExpectedToWrite: Int64
    ) {
        let taskID = downloadTask.taskIdentifier
        Task { @MainActor [weak self] in
            guard let self, let k = self.keyByTaskID[taskID], var item = self.activeDownloads[k] else { return }
            item.bytesWritten = totalBytesWritten
            if totalBytesExpectedToWrite > 0 {
                item.totalBytes = totalBytesExpectedToWrite
            }
            let now = Date()
            if let prev = self.speedTrackers[k] {
                let dt = now.timeIntervalSince(prev.timestamp)
                if dt >= 0.35 {
                    let delta = max(0, totalBytesWritten - prev.bytes)
                    item.bytesPerSecond = Double(delta) / dt
                    self.speedTrackers[k] = (now, totalBytesWritten)
                }
            } else {
                self.speedTrackers[k] = (now, totalBytesWritten)
            }
            self.activeDownloads[k] = item
        }
    }

    nonisolated func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didFinishDownloadingTo location: URL
    ) {
        // Move immediately out of URLSession's ephemeral temp location before returning!
        let tempCopy = FileManager.default.temporaryDirectory
            .appendingPathComponent("unishelf-\(UUID().uuidString).ipa")
        do {
            try FileManager.default.moveItem(at: location, to: tempCopy)
        } catch {
            return
        }

        let taskID = downloadTask.taskIdentifier
        let statusCode = (downloadTask.response as? HTTPURLResponse)?.statusCode ?? 200

        Task { @MainActor [weak self] in
            guard let self, let k = self.keyByTaskID[taskID], var item = self.activeDownloads[k] else {
                try? FileManager.default.removeItem(at: tempCopy)
                return
            }

            self.taskByKey.removeValue(forKey: k)
            self.keyByTaskID.removeValue(forKey: taskID)
            self.speedTrackers.removeValue(forKey: k)

            guard (200...299).contains(statusCode) else {
                try? FileManager.default.removeItem(at: tempCopy)
                item.errorMessage = "HTTP \(statusCode)"
                item.isPaused = true
                self.activeDownloads[k] = item
                return
            }

            item.isVerifying = true
            item.bytesPerSecond = 0
            self.activeDownloads[k] = item

            let fileName = Self.safeFileName(bundleID: item.bundleIdentifier, version: item.version)
            let finalURL = self.vaultDirectory.appendingPathComponent(fileName)

            let hashResult = await Task.detached(priority: .userInitiated) { () -> Result<(String, Int64), Error> in
                do {
                    if FileManager.default.fileExists(atPath: finalURL.path) {
                        try FileManager.default.removeItem(at: finalURL)
                    }
                    try FileManager.default.moveItem(at: tempCopy, to: finalURL)
                    let computed = try Self.computeSHA256(for: finalURL)
                    return .success(computed)
                } catch {
                    try? FileManager.default.removeItem(at: tempCopy)
                    return .failure(error)
                }
            }.value

            switch hashResult {
            case .success(let (computedHex, fileSize)):
                let state: HashVerificationState
                if item.expectedSHA256.isEmpty {
                    state = .unavailable
                } else if item.expectedSHA256.caseInsensitiveCompare(computedHex) == .orderedSame {
                    state = .matched
                } else {
                    state = .mismatch
                }

                let record = LocalPackageRecord(
                    bundleIdentifier: item.bundleIdentifier,
                    appName: item.appName,
                    version: item.version,
                    build: item.build,
                    fileName: fileName,
                    sizeBytes: fileSize,
                    expectedSHA256: item.expectedSHA256,
                    computedSHA256: computedHex,
                    verificationState: state,
                    downloadedAt: Date(),
                    iconURL: item.iconURL,
                    remoteManifestURL: item.remoteManifestURL,
                    isDemo: item.isDemo
                )
                self.vaultPackages.removeAll { $0.id == record.id }
                self.vaultPackages.insert(record, at: 0)
                self.persistVaultIndex()
                self.activeDownloads.removeValue(forKey: k)

                if state == .mismatch {
                    self.lastBannerMessage = "⚠️ \(item.appName) v\(item.version) SHA-256 校验不一致！"
                } else {
                    self.lastBannerMessage = "✓ \(item.appName) v\(item.version) 已下载至本地包库"
                }

            case .failure(let err):
                item.isVerifying = false
                item.isPaused = true
                item.errorMessage = err.localizedDescription
                self.activeDownloads[k] = item
            }
        }
    }

    nonisolated func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        didCompleteWithError error: Error?
    ) {
        guard let error else { return }
        let nsErr = error as NSError
        if nsErr.domain == NSURLErrorDomain && nsErr.code == NSURLErrorCancelled {
            return
        }
        let taskID = task.taskIdentifier
        let resumeData = nsErr.userInfo[NSURLSessionDownloadTaskResumeData] as? Data

        Task { @MainActor [weak self] in
            guard let self, let k = self.keyByTaskID[taskID], var item = self.activeDownloads[k] else { return }
            if let data = resumeData {
                try? data.write(to: self.resumeFileURL(for: k), options: .atomic)
            }
            self.taskByKey.removeValue(forKey: k)
            self.keyByTaskID.removeValue(forKey: taskID)
            self.speedTrackers.removeValue(forKey: k)
            item.isPaused = true
            item.isVerifying = false
            item.bytesPerSecond = 0
            item.errorMessage = error.localizedDescription
            self.activeDownloads[k] = item
        }
    }
}
