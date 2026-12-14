import SwiftUI

/// Lightweight persistent UI settings store (language preference, recent searches).
@MainActor
final class AppSettingsStore: ObservableObject {
    @Published var language: AppLanguage {
        didSet { UserDefaults.standard.set(language.rawValue, forKey: "unishelf.language") }
    }
    @Published var recentSearches: [String] {
        didSet { UserDefaults.standard.set(recentSearches, forKey: "unishelf.recentSearches") }
    }

    var l10n: L10n { L10n(language: language) }

    init() {
        if let saved = UserDefaults.standard.string(forKey: "unishelf.language"),
           let lang = AppLanguage(rawValue: saved) {
            self.language = lang
        } else {
            // Default cleanly to Simplified Chinese matching the primary iPadOS locale.
            self.language = .zhHans
        }
        self.recentSearches = UserDefaults.standard.stringArray(forKey: "unishelf.recentSearches") ?? []
    }

    func recordSearch(_ query: String) {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return }
        recentSearches.removeAll { $0.caseInsensitiveCompare(trimmed) == .orderedSame }
        recentSearches.insert(trimmed, at: 0)
        if recentSearches.count > 8 {
            recentSearches = Array(recentSearches.prefix(8))
        }
    }

    func clearRecentSearches() {
        recentSearches.removeAll()
    }
}

@main
struct UniShelfApp: App {
    @StateObject private var appSettings = AppSettingsStore()
    @StateObject private var repository = SourceRepository()
    @StateObject private var downloadManager = DownloadManager()
    @StateObject private var localOTAServer = LocalOTAServer()
    @StateObject private var installCoordinator = InstallCoordinator()

    var body: some Scene {
        WindowGroup {
            MainSplitView()
                .environmentObject(appSettings)
                .environmentObject(repository)
                .environmentObject(downloadManager)
                .environmentObject(localOTAServer)
                .environmentObject(installCoordinator)
                .tint(UniShelfTheme.indigo)
                .task {
                    async let refresh: Void = repository.refreshAll()
                    async let health: Void = installCoordinator.checkLocalDaemonHealth()
                    _ = await (refresh, health)
                }
                .onOpenURL { url in
                    guard url.isFileURL else { return }
                    installCoordinator.shouldNavigateToDownloads = true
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
                }
        }
    }
}
