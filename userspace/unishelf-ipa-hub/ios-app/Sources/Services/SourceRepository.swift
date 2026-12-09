import Foundation
import SwiftUI

/// Fetches, normalizes (UniShelf v1 + AltStore source.json), caches, and merges software sources.
@MainActor
final class SourceRepository: ObservableObject {
    @Published var sources: [SourceRecord] = []
    @Published private(set) var apps: [CatalogApp] = []
    @Published private(set) var featured: [FeaturedItem] = []
    @Published private(set) var categories: [CatalogCategory] = []
    @Published private(set) var isRefreshing = false
    @Published private(set) var isUsingOfflineFallback = true
    @Published var lastErrorBanner: String?

    private let sourcesStorageKey = "unishelf.sources.v1"
    private let cacheDirectory: URL
    private let session: URLSession

    init() {
        let caches = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        self.cacheDirectory = caches.appendingPathComponent("UniShelfSourceCache", isDirectory: true)
        try? FileManager.default.createDirectory(at: cacheDirectory, withIntermediateDirectories: true)

        let cfg = URLSessionConfiguration.default
        cfg.timeoutIntervalForRequest = 12
        cfg.timeoutIntervalForResource = 25
        cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
        self.session = URLSession(configuration: cfg)

        loadSources()
        rebuildMergedCatalogFromCache()
    }

    // MARK: - Source Management

    func loadSources() {
        if let data = UserDefaults.standard.data(forKey: sourcesStorageKey),
           let decoded = try? JSONDecoder().decode([SourceRecord].self, from: data),
           !decoded.isEmpty {
            self.sources = decoded
            return
        }
        self.sources = [
            SourceRecord(
                id: UUID(uuidString: "11111111-2222-3333-4444-555555555501") ?? UUID(),
                urlString: "unishelf://bundled-demo",
                displayName: "UniShelf Offline Demo",
                subtitle: "内置开源示例目录 · Built-in Demo",
                isEnabled: true,
                isBundledDemo: true,
                schemaKind: .bundledDemo,
                appCount: 4,
                lastSynced: Date(),
                lastError: nil
            ),
            SourceRecord(
                id: UUID(uuidString: "11111111-2222-3333-4444-555555555502") ?? UUID(),
                urlString: "http://172.20.10.3:8088/api/v1/catalog.json",
                displayName: "Mac UniShelf Server",
                subtitle: "局域网 Mac 自建源 (172.20.10.3:8088)",
                isEnabled: false,
                isBundledDemo: false,
                schemaKind: .unishelfV1,
                appCount: 0,
                lastSynced: nil,
                lastError: nil
            ),
        ]
        persistSources()
    }

    func persistSources() {
        if let data = try? JSONEncoder().encode(sources) {
            UserDefaults.standard.set(data, forKey: sourcesStorageKey)
        }
    }

    func addSource(urlString raw: String, displayName: String? = nil) async -> String? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let url = URL(string: trimmed),
              let scheme = url.scheme?.lowercased(),
              scheme == "http" || scheme == "https" else {
            return "请输入有效的 http:// 或 https:// JSON 源地址。"
        }
        if sources.contains(where: { $0.urlString.caseInsensitiveCompare(trimmed) == .orderedSame }) {
            return "该软件源已存在。"
        }

        let record = SourceRecord(
            id: UUID(),
            urlString: trimmed,
            displayName: (displayName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == false)
                ? displayName!.trimmingCharacters(in: .whitespacesAndNewlines)
                : (url.host ?? "Custom Source"),
            subtitle: trimmed,
            isEnabled: true,
            isBundledDemo: false,
            schemaKind: .unknown,
            appCount: 0,
            lastSynced: nil,
            lastError: nil
        )
        sources.insert(record, at: 0)
        persistSources()
        await refreshSource(id: record.id)
        return nil
    }

    func toggleSource(id: UUID, enabled: Bool) {
        guard let idx = sources.firstIndex(where: { $0.id == id }) else { return }
        sources[idx].isEnabled = enabled
        persistSources()
        rebuildMergedCatalogFromCache()
    }

    func removeSource(id: UUID) {
        guard let target = sources.first(where: { $0.id == id }), !target.isBundledDemo else { return }
        sources.removeAll { $0.id == id }
        try? FileManager.default.removeItem(at: cacheFileURL(for: id))
        persistSources()
        rebuildMergedCatalogFromCache()
    }

    func clearSourceCache() {
        if let files = try? FileManager.default.contentsOfDirectory(at: cacheDirectory, includingPropertiesForKeys: nil) {
            for f in files {
                try? FileManager.default.removeItem(at: f)
            }
        }
        for i in sources.indices where !sources[i].isBundledDemo {
            sources[i].lastSynced = nil
            sources[i].appCount = 0
            sources[i].lastError = nil
        }
        persistSources()
        rebuildMergedCatalogFromCache()
    }

    // MARK: - Refreshing

    func refreshAll() async {
        guard !isRefreshing else { return }
        isRefreshing = true
        lastErrorBanner = nil
        defer { isRefreshing = false }

        let enabledIDs = sources.filter { $0.isEnabled && !$0.isBundledDemo }.map(\.id)
        for id in enabledIDs {
            await fetchSingleSource(id: id)
        }
        persistSources()
        rebuildMergedCatalogFromCache()
    }

    func refreshSource(id: UUID) async {
        isRefreshing = true
        defer { isRefreshing = false }
        await fetchSingleSource(id: id)
        persistSources()
        rebuildMergedCatalogFromCache()
    }

    private func fetchSingleSource(id: UUID) async {
        guard let idx = sources.firstIndex(where: { $0.id == id }) else { return }
        let source = sources[idx]
        if source.isBundledDemo {
            sources[idx].lastSynced = Date()
            sources[idx].lastError = nil
            return
        }
        guard let url = URL(string: source.urlString) else {
            sources[idx].lastError = "Invalid URL"
            return
        }

        do {
            let (data, response) = try await session.data(from: url)
            if let http = response as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                throw URLError(.badServerResponse)
            }
            let (parsed, schema) = try Self.decodeCatalog(data: data, sourceURL: url)
            let encoded = try JSONEncoder().encode(parsed)
            try encoded.write(to: cacheFileURL(for: id), options: .atomic)

            sources[idx].displayName = parsed.sourceName
            sources[idx].subtitle = parsed.sourceSubtitle ?? source.urlString
            sources[idx].schemaKind = schema
            sources[idx].appCount = parsed.apps.count
            sources[idx].lastSynced = Date()
            sources[idx].lastError = nil
        } catch {
            sources[idx].lastError = error.localizedDescription
            lastErrorBanner = "\(source.displayName): \(error.localizedDescription)"
        }
    }

    // MARK: - Catalog Merging & Lookup

    func app(for bundleIdentifier: String) -> CatalogApp? {
        apps.first { $0.bundleIdentifier == bundleIdentifier }
    }

    func apps(in categoryID: String) -> [CatalogApp] {
        if categoryID == "all" { return apps }
        return apps.filter { $0.category.caseInsensitiveCompare(categoryID) == .orderedSame }
    }

    func categoryName(for id: String, language: AppLanguage) -> String {
        if let match = categories.first(where: { $0.id.caseInsensitiveCompare(id) == .orderedSame }) {
            return match.displayTitle(for: language)
        }
        return id.capitalized
    }

    private func cacheFileURL(for id: UUID) -> URL {
        cacheDirectory.appendingPathComponent("\(id.uuidString).json")
    }

    private func rebuildMergedCatalogFromCache() {
        var mergedApps: [CatalogApp] = []
        var seenBundleIDs = Set<String>()
        var mergedFeatured: [FeaturedItem] = []
        var seenFeaturedIDs = Set<String>()
        var mergedCategories: [CatalogCategory] = []
        var seenCatIDs = Set<String>()
        var loadedRemoteCount = 0

        for source in sources where source.isEnabled {
            let catalog: CatalogResponse?
            if source.isBundledDemo {
                catalog = Self.bundledOfflineCatalog()
            } else if let data = try? Data(contentsOf: cacheFileURL(for: source.id)),
                      let decoded = try? JSONDecoder().decode(CatalogResponse.self, from: data) {
                catalog = decoded
                loadedRemoteCount += 1
            } else {
                catalog = nil
            }
            guard let cat = catalog else { continue }

            for c in cat.categories ?? [] {
                let key = c.id.lowercased()
                if seenCatIDs.insert(key).inserted {
                    mergedCategories.append(c)
                }
            }
            for f in cat.featured ?? [] {
                if seenFeaturedIDs.insert(f.id).inserted {
                    mergedFeatured.append(f)
                }
            }
            for var app in cat.apps {
                if app.sourceName == nil { app.sourceName = cat.sourceName }
                if app.sourceURL == nil { app.sourceURL = source.urlString }
                if seenBundleIDs.insert(app.bundleIdentifier).inserted {
                    mergedApps.append(app)
                }
                let catKey = app.category.lowercased()
                if !catKey.isEmpty, seenCatIDs.insert(catKey).inserted {
                    mergedCategories.append(
                        CatalogCategory(
                            id: catKey,
                            name: catKey.capitalized,
                            englishName: catKey.capitalized,
                            symbol: CatalogCategory.defaultSymbol(for: catKey),
                            colorHex: CatalogCategory.defaultColor(for: catKey)
                        )
                    )
                }
            }
        }

        if mergedCategories.isEmpty {
            mergedCategories = Self.defaultCategories()
        }

        self.apps = mergedApps
        self.featured = mergedFeatured
        self.categories = mergedCategories
        self.isUsingOfflineFallback = (loadedRemoteCount == 0)
    }

    // MARK: - Dual-Schema Decoding (UniShelf v1 + AltStore source.json)

    nonisolated static func decodeCatalog(data: Data, sourceURL: URL) throws -> (CatalogResponse, SourceSchemaKind) {
        let decoder = JSONDecoder()
        let baseOrigin: String = {
            var comps = URLComponents(url: sourceURL, resolvingAgainstBaseURL: false)
            comps?.path = ""
            comps?.query = nil
            comps?.fragment = nil
            return comps?.string?.trimmingCharacters(in: CharacterSet(charactersIn: "/")) ?? ""
        }()

        // 1. Try UniShelf v1 format (`sourceName` + `apps`)
        if let uni = try? decoder.decode(CatalogResponse.self, from: data), !uni.sourceName.isEmpty {
            let normalized = expandRelativeURLs(in: uni, baseOrigin: baseOrigin, sourceURL: sourceURL.absoluteString)
            return (normalized, .unishelfV1)
        }

        // 2. Fallback to standard AltStore source.json (`name` + `apps`)
        let alt = try decoder.decode(AltStoreSourcePayload.self, from: data)
        let convertedApps: [CatalogApp] = alt.apps.map { item in
            let versions: [AppVersionItem] = (item.versions ?? []).map { v in
                AppVersionItem(
                    version: v.version,
                    build: v.buildVersion ?? v.version,
                    date: v.date ?? item.versionDate ?? "",
                    localizedDescription: v.localizedDescription ?? item.versionDescription ?? "",
                    sizeBytes: v.size ?? item.size ?? 0,
                    sha256: v.sha256 ?? "",
                    minOSVersion: v.minOSVersion ?? item.minOSVersion ?? "16.0",
                    downloadURL: resolveRelative(v.downloadURL, baseOrigin: baseOrigin),
                    installManifestURL: nil
                )
            }
            let topVer = versions.first
            let resolvedVer = topVer?.version ?? item.version ?? "1.0.0"
            let resolvedBuild = topVer?.build ?? resolvedVer
            let resolvedDL = topVer?.downloadURL ?? resolveRelative(item.downloadURL ?? "", baseOrigin: baseOrigin)
            let resolvedSize = topVer?.sizeBytes ?? item.size ?? 0
            let resolvedSHA = topVer?.sha256 ?? ""
            let resolvedMinOS = topVer?.minOSVersion ?? item.minOSVersion ?? "16.0"
            let tint = item.tintColor ?? alt.tintColor ?? "#4F46E5"

            return CatalogApp(
                bundleIdentifier: item.bundleIdentifier,
                name: item.name,
                subtitle: item.subtitle ?? (item.developerName ?? alt.name),
                developerName: item.developerName ?? alt.name,
                category: (item.category ?? "utilities").lowercased(),
                version: resolvedVer,
                build: resolvedBuild,
                releaseDate: topVer?.date ?? item.versionDate ?? "",
                sizeBytes: resolvedSize,
                sha256: resolvedSHA,
                minOSVersion: resolvedMinOS,
                iconURL: resolveRelative(item.iconURL ?? "", baseOrigin: baseOrigin),
                bannerColorHex: tint,
                bannerAccentHex: "#0D9488",
                screenshots: (item.screenshots ?? []).map { resolveRelative($0.urlString, baseOrigin: baseOrigin) },
                localizedDescription: item.localizedDescription ?? item.subtitle ?? "",
                versions: versions.isEmpty ? [
                    AppVersionItem(
                        version: resolvedVer,
                        build: resolvedBuild,
                        date: item.versionDate ?? "",
                        localizedDescription: item.versionDescription ?? "",
                        sizeBytes: resolvedSize,
                        sha256: resolvedSHA,
                        minOSVersion: resolvedMinOS,
                        downloadURL: resolvedDL,
                        installManifestURL: nil
                    )
                ] : versions,
                downloadURL: resolvedDL,
                installManifestURL: "",
                license: "External Source",
                homepageURL: alt.sourceURL ?? sourceURL.absoluteString,
                isDemo: false,
                sourceName: alt.name,
                sourceURL: sourceURL.absoluteString
            )
        }

        let featuredItems: [FeaturedItem] = (alt.featuredApps ?? []).compactMap { bid in
            guard let app = convertedApps.first(where: { $0.bundleIdentifier == bid }) else { return nil }
            return FeaturedItem(
                id: "alt-feat-\(bid)",
                bundleIdentifier: bid,
                eyebrow: alt.name.uppercased(),
                headline: app.name,
                tagline: app.subtitle,
                gradientStartHex: app.primaryHex,
                gradientEndHex: "#0D9488",
                artworkURL: nil
            )
        }

        let response = CatalogResponse(
            schemaVersion: 1,
            sourceName: alt.name,
            sourceSubtitle: alt.subtitle ?? alt.description,
            sourceDescription: alt.description,
            identifier: alt.identifier,
            sourceURL: sourceURL.absoluteString,
            iconURL: resolveRelative(alt.iconURL ?? "", baseOrigin: baseOrigin),
            tintColor: alt.tintColor ?? "#4F46E5",
            featured: featuredItems,
            categories: defaultCategories(),
            apps: convertedApps
        )
        return (response, .altStore)
    }

    private nonisolated static func resolveRelative(_ raw: String, baseOrigin: String) -> String {
        if raw.isEmpty { return "" }
        if raw.hasPrefix("http://") || raw.hasPrefix("https://") || raw.hasPrefix("itms-services://") {
            return raw
        }
        guard !baseOrigin.isEmpty else { return raw }
        if raw.hasPrefix("/") { return "\(baseOrigin)\(raw)" }
        return "\(baseOrigin)/\(raw)"
    }

    private nonisolated static func expandRelativeURLs(
        in catalog: CatalogResponse,
        baseOrigin: String,
        sourceURL: String
    ) -> CatalogResponse {
        var copy = catalog
        copy.sourceURL = sourceURL
        if let icon = copy.iconURL { copy.iconURL = resolveRelative(icon, baseOrigin: baseOrigin) }
        copy.apps = copy.apps.map { rawApp in
            var a = rawApp
            a.iconURL = resolveRelative(a.iconURL, baseOrigin: baseOrigin)
            a.screenshots = a.screenshots.map { resolveRelative($0, baseOrigin: baseOrigin) }
            a.downloadURL = resolveRelative(a.downloadURL, baseOrigin: baseOrigin)
            a.installManifestURL = resolveRelative(a.installManifestURL, baseOrigin: baseOrigin)
            a.versions = a.versions.map { v in
                var vc = v
                vc.downloadURL = resolveRelative(vc.downloadURL, baseOrigin: baseOrigin)
                if let m = vc.installManifestURL {
                    vc.installManifestURL = resolveRelative(m, baseOrigin: baseOrigin)
                }
                return vc
            }
            a.sourceName = catalog.sourceName
            a.sourceURL = sourceURL
            return a
        }
        return copy
    }

    // MARK: - Bundled Offline Demo Catalog

    nonisolated static func defaultCategories() -> [CatalogCategory] {
        [
            CatalogCategory(id: "productivity", name: "效率工具", englishName: "Productivity", symbol: "doc.text.fill", colorHex: "#4F46E5"),
            CatalogCategory(id: "developer", name: "开发工具", englishName: "Developer", symbol: "terminal.fill", colorHex: "#0D9488"),
            CatalogCategory(id: "graphics", name: "图形设计", englishName: "Graphics & Design", symbol: "paintbrush.pointed.fill", colorHex: "#7C3AED"),
            CatalogCategory(id: "utilities", name: "实用工具", englishName: "Utilities", symbol: "wrench.and.screwdriver.fill", colorHex: "#0284C7"),
        ]
    }

    nonisolated static func bundledOfflineCatalog() -> CatalogResponse {
        let base = "http://127.0.0.1:8765"
        let apps: [CatalogApp] = [
            CatalogApp(
                bundleIdentifier: "org.unishelf.demo.notecraft",
                name: "NoteCraft",
                subtitle: "本地 Markdown 与无限画布笔记（示例）",
                developerName: "UniShelf Open Demo",
                category: "productivity",
                version: "2.4.1",
                build: "241",
                releaseDate: "2026-11-28T09:30:00Z",
                sizeBytes: 980,
                sha256: "",
                minOSVersion: "16.0",
                iconURL: "",
                bannerColorHex: "#4F46E5",
                bannerAccentHex: "#0D9488",
                screenshots: [],
                localizedDescription: "【内置离线示例 · Demo】NoteCraft 演示本地自托管 Markdown 笔记本应用在 UniShelf 中的详情页、版本历史、变更日志与 SHA-256 校验体验。连接您的局域网 UniShelf Python 后端后即可加载真实图标、截图并断点续传下载 .ipa。",
                versions: [
                    AppVersionItem(version: "2.4.1", build: "241", date: "2026-11-28T09:30:00Z", localizedDescription: "优化 iPadOS 分屏键盘快捷键；修复大文档表格渲染偏移；新增本地导出 ZIP 归档。", sizeBytes: 980, sha256: "", minOSVersion: "16.0", downloadURL: "\(base)/packages/org.unishelf.demo.notecraft-2.4.1.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.notecraft/2.4.1.plist"),
                    AppVersionItem(version: "2.3.0", build: "230", date: "2026-10-14T15:00:00Z", localizedDescription: "新增 LaTeX 公式实时预览与暗色模式 Indigo 主题配色。", sizeBytes: 960, sha256: "", minOSVersion: "16.0", downloadURL: "\(base)/packages/org.unishelf.demo.notecraft-2.3.0.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.notecraft/2.3.0.plist"),
                    AppVersionItem(version: "2.1.2", build: "212", date: "2026-08-22T11:20:00Z", localizedDescription: "改进双向链接索引速度与 Pencil 手写批注响应。", sizeBytes: 940, sha256: "", minOSVersion: "15.0", downloadURL: "\(base)/packages/org.unishelf.demo.notecraft-2.1.2.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.notecraft/2.1.2.plist"),
                ],
                downloadURL: "\(base)/packages/org.unishelf.demo.notecraft-2.4.1.ipa",
                installManifestURL: "\(base)/manifest/org.unishelf.demo.notecraft/2.4.1.plist",
                license: "MIT",
                homepageURL: "https://example.org/unishelf-demos/notecraft",
                isDemo: true,
                sourceName: "UniShelf Offline Demo",
                sourceURL: "unishelf://bundled-demo"
            ),
            CatalogApp(
                bundleIdentifier: "org.unishelf.demo.packetlens",
                name: "PacketLens",
                subtitle: "局域网 HTTP / DNS 诊断与调试面板（示例）",
                developerName: "UniShelf Open Demo",
                category: "developer",
                version: "1.8.0",
                build: "180",
                releaseDate: "2026-12-01T14:15:00Z",
                sizeBytes: 960,
                sha256: "",
                minOSVersion: "17.0",
                iconURL: "",
                bannerColorHex: "#0F766E",
                bannerAccentHex: "#0284C7",
                screenshots: [],
                localizedDescription: "【内置离线示例 · Demo】PacketLens 演示自研局域网网络诊断工具的分发页面。启动 `python3 backend/server.py` 并在「软件源」中添加局域网地址即可在线同步。",
                versions: [
                    AppVersionItem(version: "1.8.0", build: "180", date: "2026-12-01T14:15:00Z", localizedDescription: "新增 Range 断点续传吞吐基准面板与 JSON Schema 格式化视图。", sizeBytes: 960, sha256: "", minOSVersion: "17.0", downloadURL: "\(base)/packages/org.unishelf.demo.packetlens-1.8.0.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.packetlens/1.8.0.plist"),
                    AppVersionItem(version: "1.7.4", build: "174", date: "2026-09-30T08:45:00Z", localizedDescription: "修复 IPv6 链路本地地址显示问题；降低后台轮询功耗。", sizeBytes: 940, sha256: "", minOSVersion: "16.0", downloadURL: "\(base)/packages/org.unishelf.demo.packetlens-1.7.4.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.packetlens/1.7.4.plist"),
                ],
                downloadURL: "\(base)/packages/org.unishelf.demo.packetlens-1.8.0.ipa",
                installManifestURL: "\(base)/manifest/org.unishelf.demo.packetlens/1.8.0.plist",
                license: "Apache-2.0",
                homepageURL: "https://example.org/unishelf-demos/packetlens",
                isDemo: true,
                sourceName: "UniShelf Offline Demo",
                sourceURL: "unishelf://bundled-demo"
            ),
            CatalogApp(
                bundleIdentifier: "org.unishelf.demo.pixelforge",
                name: "PixelForge",
                subtitle: "矢量网格、图标与像素精灵工坊（示例）",
                developerName: "UniShelf Open Demo",
                category: "graphics",
                version: "3.1.2",
                build: "312",
                releaseDate: "2026-11-19T18:00:00Z",
                sizeBytes: 970,
                sha256: "",
                minOSVersion: "17.0",
                iconURL: "",
                bannerColorHex: "#6D28D9",
                bannerAccentHex: "#EC4899",
                screenshots: [],
                localizedDescription: "【内置离线示例 · Demo】PixelForge 是一款面向独立开发者的图标与像素素材工坊示例，支持多分辨率 Asset Catalog 导出、对称绘制网格与 Display P3 色板。",
                versions: [
                    AppVersionItem(version: "3.1.2", build: "312", date: "2026-11-19T18:00:00Z", localizedDescription: "新增 SVG 路径精简导出；支持自定义圆角矩形蒙版预览。", sizeBytes: 970, sha256: "", minOSVersion: "17.0", downloadURL: "\(base)/packages/org.unishelf.demo.pixelforge-3.1.2.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.pixelforge/3.1.2.plist"),
                    AppVersionItem(version: "3.0.0", build: "300", date: "2026-09-05T10:10:00Z", localizedDescription: "全新 Metal 加速画布与 iPadOS 侧边栏工作区布局。", sizeBytes: 950, sha256: "", minOSVersion: "16.0", downloadURL: "\(base)/packages/org.unishelf.demo.pixelforge-3.0.0.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.pixelforge/3.0.0.plist"),
                ],
                downloadURL: "\(base)/packages/org.unishelf.demo.pixelforge-3.1.2.ipa",
                installManifestURL: "\(base)/manifest/org.unishelf.demo.pixelforge/3.1.2.plist",
                license: "GPL-3.0",
                homepageURL: "https://example.org/unishelf-demos/pixelforge",
                isDemo: true,
                sourceName: "UniShelf Offline Demo",
                sourceURL: "unishelf://bundled-demo"
            ),
            CatalogApp(
                bundleIdentifier: "org.unishelf.demo.wavepad",
                name: "WavePad",
                subtitle: "科学计算器与信号波形绘图纸（示例）",
                developerName: "UniShelf Open Demo",
                category: "utilities",
                version: "1.5.3",
                build: "153",
                releaseDate: "2026-11-08T12:00:00Z",
                sizeBytes: 950,
                sha256: "",
                minOSVersion: "16.0",
                iconURL: "",
                bannerColorHex: "#0369A1",
                bannerAccentHex: "#14B8A6",
                screenshots: [],
                localizedDescription: "【内置离线示例 · Demo】WavePad 面向工程与科研场景的本地离线计算器示例，提供 FFT 频谱对比、单位换算表与 CSV 数据快速绘图。",
                versions: [
                    AppVersionItem(version: "1.5.3", build: "153", date: "2026-11-08T12:00:00Z", localizedDescription: "新增复数矩阵求解器与双指缩放坐标轴吸附。", sizeBytes: 950, sha256: "", minOSVersion: "16.0", downloadURL: "\(base)/packages/org.unishelf.demo.wavepad-1.5.3.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.wavepad/1.5.3.plist"),
                    AppVersionItem(version: "1.4.0", build: "140", date: "2026-07-18T16:40:00Z", localizedDescription: "新增 CSV 拖放导入与 PNG 高清图表导出。", sizeBytes: 930, sha256: "", minOSVersion: "15.0", downloadURL: "\(base)/packages/org.unishelf.demo.wavepad-1.4.0.ipa", installManifestURL: "\(base)/manifest/org.unishelf.demo.wavepad/1.4.0.plist"),
                ],
                downloadURL: "\(base)/packages/org.unishelf.demo.wavepad-1.5.3.ipa",
                installManifestURL: "\(base)/manifest/org.unishelf.demo.wavepad/1.5.3.plist",
                license: "BSD-3-Clause",
                homepageURL: "https://example.org/unishelf-demos/wavepad",
                isDemo: true,
                sourceName: "UniShelf Offline Demo",
                sourceURL: "unishelf://bundled-demo"
            ),
        ]

        return CatalogResponse(
            schemaVersion: 1,
            sourceName: "UniShelf Offline Demo",
            sourceSubtitle: "内置开源示例目录 · Built-in Demo",
            sourceDescription: "Offline demonstration catalog.",
            identifier: "dev.unishelf.demo",
            sourceURL: "unishelf://bundled-demo",
            iconURL: "",
            tintColor: "#4F46E5",
            featured: [
                FeaturedItem(id: "feat-notecraft", bundleIdentifier: "org.unishelf.demo.notecraft", eyebrow: "编辑精选 · DEMO", headline: "NoteCraft 2.4", tagline: "本地离线 Markdown 与无限画布，演示多版本归档与 SHA-256 校验。", gradientStartHex: "#312E81", gradientEndHex: "#0D9488", artworkURL: nil),
                FeaturedItem(id: "feat-packetlens", bundleIdentifier: "org.unishelf.demo.packetlens", eyebrow: "开发者工具 · DEMO", headline: "PacketLens", tagline: "专为局域网自托管环境打造的 HTTP Range 与 DNS 诊断面板。", gradientStartHex: "#0F766E", gradientEndHex: "#0284C7", artworkURL: nil),
                FeaturedItem(id: "feat-pixelforge", bundleIdentifier: "org.unishelf.demo.pixelforge", eyebrow: "创意工坊 · DEMO", headline: "PixelForge 3", tagline: "矢量网格与像素精灵工坊，支持多分辨率图标快速导出。", gradientStartHex: "#5B21B6", gradientEndHex: "#DB2777", artworkURL: nil),
            ],
            categories: defaultCategories(),
            apps: apps
        )
    }
}
