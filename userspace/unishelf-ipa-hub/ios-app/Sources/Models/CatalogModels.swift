import Foundation

// MARK: - Canonical UniShelf Models

struct CatalogResponse: Codable, Sendable {
    var schemaVersion: Int?
    var sourceName: String
    var sourceSubtitle: String?
    var sourceDescription: String?
    var identifier: String?
    var sourceURL: String?
    var iconURL: String?
    var tintColor: String?
    var featured: [FeaturedItem]?
    var categories: [CatalogCategory]?
    var apps: [CatalogApp]
}

struct FeaturedItem: Codable, Identifiable, Hashable, Sendable {
    var id: String
    var bundleIdentifier: String
    var eyebrow: String
    var headline: String
    var tagline: String
    var gradientStartHex: String?
    var gradientEndHex: String?
    var artworkURL: String?
}

struct CatalogCategory: Codable, Identifiable, Hashable, Sendable {
    var id: String
    var name: String
    var englishName: String?
    var symbol: String?
    var colorHex: String?

    func displayTitle(for language: AppLanguage) -> String {
        switch language {
        case .zhHans: return name
        case .english: return englishName ?? name.capitalized
        }
    }

    var sfSymbol: String {
        symbol ?? Self.defaultSymbol(for: id)
    }

    var hexColor: String {
        colorHex ?? Self.defaultColor(for: id)
    }

    static func defaultSymbol(for id: String) -> String {
        switch id.lowercased() {
        case "productivity": return "doc.text.fill"
        case "developer": return "terminal.fill"
        case "graphics": return "paintbrush.pointed.fill"
        case "utilities": return "wrench.and.screwdriver.fill"
        case "games": return "gamecontroller.fill"
        case "media", "entertainment": return "play.rectangle.fill"
        case "social": return "bubble.left.and.bubble.right.fill"
        case "education": return "book.fill"
        default: return "shippingbox.fill"
        }
    }

    static func defaultColor(for id: String) -> String {
        switch id.lowercased() {
        case "productivity": return "#4F46E5"
        case "developer": return "#0D9488"
        case "graphics": return "#7C3AED"
        case "utilities": return "#0284C7"
        case "games": return "#EA580C"
        case "media", "entertainment": return "#DB2777"
        default: return "#475569"
        }
    }
}

struct AppVersionItem: Codable, Identifiable, Hashable, Sendable {
    var version: String
    var build: String?
    var date: String?
    var localizedDescription: String?
    var sizeBytes: Int64?
    var sha256: String?
    var minOSVersion: String?
    var downloadURL: String
    var installManifestURL: String?

    var id: String { "\(version)-\(build ?? "0")" }
}

struct CatalogApp: Codable, Identifiable, Hashable, Sendable {
    var bundleIdentifier: String
    var name: String
    var subtitle: String
    var developerName: String
    var category: String
    var version: String
    var build: String
    var releaseDate: String
    var sizeBytes: Int64
    var sha256: String
    var minOSVersion: String
    var iconURL: String
    var bannerColorHex: String
    var bannerAccentHex: String?
    var screenshots: [String]
    var localizedDescription: String
    var versions: [AppVersionItem]
    var downloadURL: String
    var installManifestURL: String
    var license: String
    var homepageURL: String
    var isDemo: Bool?
    var sourceName: String?
    var sourceURL: String?

    var id: String { bundleIdentifier }

    var resolvedVersions: [AppVersionItem] {
        if !versions.isEmpty { return versions }
        return [
            AppVersionItem(
                version: version,
                build: build,
                date: releaseDate,
                localizedDescription: localizedDescription,
                sizeBytes: sizeBytes,
                sha256: sha256,
                minOSVersion: minOSVersion,
                downloadURL: downloadURL,
                installManifestURL: installManifestURL
            )
        ]
    }

    var latestReleaseNotes: String {
        resolvedVersions.first?.localizedDescription ?? localizedDescription
    }

    var primaryHex: String {
        bannerColorHex.isEmpty ? "#4F46E5" : bannerColorHex
    }

    var accentHex: String {
        if let a = bannerAccentHex, !a.isEmpty { return a }
        return "#0D9488"
    }

    var demoFlag: Bool { isDemo ?? false }
}

// MARK: - AltStore source.json Compatibility Models

struct AltStoreSourcePayload: Codable, Sendable {
    var name: String
    var subtitle: String?
    var description: String?
    var identifier: String?
    var sourceURL: String?
    var iconURL: String?
    var tintColor: String?
    var featuredApps: [String]?
    var apps: [AltStoreAppItem]
}

struct AltStoreAppItem: Codable, Sendable {
    var name: String
    var bundleIdentifier: String
    var developerName: String?
    var subtitle: String?
    var localizedDescription: String?
    var iconURL: String?
    var tintColor: String?
    var category: String?
    var screenshots: [AltStoreScreenshot]?
    var version: String?
    var versionDate: String?
    var versionDescription: String?
    var downloadURL: String?
    var size: Int64?
    var minOSVersion: String?
    var versions: [AltStoreVersionItem]?
}

struct AltStoreVersionItem: Codable, Sendable {
    var version: String
    var buildVersion: String?
    var date: String?
    var localizedDescription: String?
    var downloadURL: String
    var size: Int64?
    var minOSVersion: String?
    var sha256: String?
}

/// AltStore allows screenshots as either URL strings or `{ "imageURL": "..." }` objects.
enum AltStoreScreenshot: Codable, Sendable {
    case string(String)
    case object(String)

    var urlString: String {
        switch self {
        case .string(let s): return s
        case .object(let s): return s
        }
    }

    private enum CodingKeys: String, CodingKey {
        case imageURL
    }

    init(from decoder: Decoder) throws {
        if let single = try? decoder.singleValueContainer(),
           let str = try? single.decode(String.self) {
            self = .string(str)
            return
        }
        let container = try decoder.container(keyedBy: CodingKeys.self)
        self = .object(try container.decode(String.self, forKey: .imageURL))
    }

    func encode(to encoder: Encoder) throws {
        var single = encoder.singleValueContainer()
        try single.encode(urlString)
    }
}

// MARK: - Source Feed Configuration

enum SourceSchemaKind: String, Codable, Sendable {
    case unishelfV1 = "UniShelf v1"
    case altStore = "AltStore JSON"
    case bundledDemo = "Offline Demo"
    case unknown = "Custom JSON"
}

struct SourceRecord: Codable, Identifiable, Hashable, Sendable {
    var id: UUID
    var urlString: String
    var displayName: String
    var subtitle: String
    var isEnabled: Bool
    var isBundledDemo: Bool
    var schemaKind: SourceSchemaKind
    var appCount: Int
    var lastSynced: Date?
    var lastError: String?
}

// MARK: - Local Vault & Download Models

enum HashVerificationState: String, Codable, Sendable {
    case matched
    case mismatch
    case unavailable
}

struct LocalPackageRecord: Codable, Identifiable, Hashable, Sendable {
    var id: String { "\(bundleIdentifier)@\(version)" }
    var bundleIdentifier: String
    var appName: String
    var version: String
    var build: String
    var fileName: String
    var sizeBytes: Int64
    var expectedSHA256: String
    var computedSHA256: String
    var verificationState: HashVerificationState
    var downloadedAt: Date
    var iconURL: String
    var remoteManifestURL: String
    var isDemo: Bool
    var sourceLabel: String? = nil
    var minOSVersion: String? = nil
}

struct ActiveDownload: Identifiable, Sendable {
    var id: String { "\(bundleIdentifier)@\(version)" }
    var bundleIdentifier: String
    var appName: String
    var version: String
    var build: String
    var iconURL: String
    var downloadURL: URL
    var remoteManifestURL: String
    var expectedSHA256: String
    var expectedSizeBytes: Int64
    var bytesWritten: Int64
    var totalBytes: Int64
    var bytesPerSecond: Double
    var isPaused: Bool
    var isVerifying: Bool
    var errorMessage: String?
    var isDemo: Bool

    var fractionCompleted: Double {
        let denom = totalBytes > 0 ? totalBytes : expectedSizeBytes
        guard denom > 0 else { return 0 }
        return min(1.0, max(0.0, Double(bytesWritten) / Double(denom)))
    }
}

enum AppInstallMethod: String, CaseIterable, Identifiable, Codable {
    case remoteOTA = "remote_ota"
    case localLoopbackOTA = "local_ota"
    case localDaemonEndpoint = "local_endpoint"
    case shareExport = "share_export"

    var id: String { rawValue }

    func title(l10n: L10n) -> String {
        switch self {
        case .remoteOTA: return l10n.detailInstallOTA
        case .localLoopbackOTA: return l10n.detailInstallLocalServer
        case .localDaemonEndpoint: return l10n.detailInstallEndpoint
        case .shareExport: return l10n.detailExportIPA
        }
    }

    var symbol: String {
        switch self {
        case .remoteOTA: return "icloud.and.arrow.down"
        case .localLoopbackOTA: return "network"
        case .localDaemonEndpoint: return "terminal"
        case .shareExport: return "square.and.arrow.up"
        }
    }
}

struct InstalledAppRecord: Codable, Identifiable, Hashable, Sendable {
    var id: String { bundleIdentifier }
    var bundleIdentifier: String
    var appName: String
    var version: String
    var urlScheme: String?
    var recordedAt: Date
}

enum VersionComparator {
    /// Returns true if `candidate` is strictly newer than `current`.
    static func isNewer(_ candidate: String, than current: String) -> Bool {
        let a = tokenize(candidate)
        let b = tokenize(current)
        let maxCount = max(a.count, b.count)
        for i in 0..<maxCount {
            let lhs = i < a.count ? a[i] : .number(0)
            let rhs = i < b.count ? b[i] : .number(0)
            if lhs != rhs {
                return lhs > rhs
            }
        }
        return false
    }

    private enum Token: Comparable {
        case text(String)
        case number(Int)

        static func < (lhs: Token, rhs: Token) -> Bool {
            switch (lhs, rhs) {
            case (.number(let l), .number(let r)): return l < r
            case (.text(let l), .text(let r)): return l < r
            case (.text, .number): return true
            case (.number, .text): return false
            }
        }
    }

    private static func tokenize(_ raw: String) -> [Token] {
        raw.split(whereSeparator: { $0 == "." || $0 == "-" || $0 == "_" || $0 == "+" })
            .map { part in
                let s = String(part)
                if let n = Int(s) { return .number(n) }
                return .text(s.lowercased())
            }
    }
}
