import SwiftUI

enum UniShelfTab: Hashable {
    case discover
    case categories
    case search
    case updates
    case downloads
    case sources
    case settings
}

/// Native iPadOS floating tab bar & sidebar-adaptable root container for UniShelf.
struct MainSplitView: View {
    @State private var selectedTab: UniShelfTab = .discover

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var localOTAServer: LocalOTAServer
    @EnvironmentObject private var installCoordinator: InstallCoordinator

    private var l10n: L10n { appSettings.l10n }

    private var availableUpdatesCount: Int {
        repository.apps.filter { app in
            if let inst = installCoordinator.installedRecord(for: app.bundleIdentifier),
               VersionComparator.isNewer(app.version, than: inst.version) {
                return true
            }
            if let local = downloadManager.localPackage(for: app.bundleIdentifier),
               VersionComparator.isNewer(app.version, than: local.version) {
                return true
            }
            return false
        }.count
    }

    var body: some View {
        TabView(selection: $selectedTab) {
            Tab(l10n.tabDiscover, systemImage: "sparkles.rectangle.stack.fill", value: .discover) {
                NavigationStack {
                    DiscoverView(selectedTab: $selectedTab)
                        .navigationDestination(for: CatalogApp.self) { app in
                            AppDetailView(app: app)
                        }
                }
            }

            Tab(l10n.tabCategories, systemImage: "square.grid.2x2.fill", value: .categories) {
                NavigationStack {
                    CategoriesView()
                        .navigationDestination(for: CatalogApp.self) { app in
                            AppDetailView(app: app)
                        }
                }
            }

            Tab(l10n.tabUpdates, systemImage: "arrow.triangle.2.circlepath.circle.fill", value: .updates) {
                NavigationStack {
                    UpdatesView()
                        .navigationDestination(for: CatalogApp.self) { app in
                            AppDetailView(app: app)
                        }
                }
            }
            .badge(availableUpdatesCount)

            Tab(l10n.tabDownloads, systemImage: "arrow.down.circle.fill", value: .downloads) {
                NavigationStack {
                    DownloadsView()
                        .navigationDestination(for: CatalogApp.self) { app in
                            AppDetailView(app: app)
                        }
                }
            }
            .badge(downloadManager.activeDownloads.count)

            Tab(l10n.tabSources, systemImage: "server.rack", value: .sources) {
                NavigationStack {
                    SourcesView()
                }
            }

            Tab(l10n.tabSettings, systemImage: "gearshape.fill", value: .settings) {
                NavigationStack {
                    SettingsView()
                }
            }

            Tab(l10n.tabSearch, systemImage: "magnifyingglass", value: .search, role: .search) {
                NavigationStack {
                    SearchView()
                        .navigationDestination(for: CatalogApp.self) { app in
                            AppDetailView(app: app)
                        }
                }
            }
        }
        .tabViewStyle(.sidebarAdaptable)
        .onChange(of: installCoordinator.shouldNavigateToDownloads) { _, shouldGo in
            if shouldGo {
                selectedTab = .downloads
                installCoordinator.shouldNavigateToDownloads = false
            }
        }
        .alert(
            l10n.downloadsImportPromptTitle,
            isPresented: Binding(
                get: { installCoordinator.pendingImportedRecord != nil },
                set: { if !$0 { installCoordinator.pendingImportedRecord = nil } }
            ),
            presenting: installCoordinator.pendingImportedRecord
        ) { rec in
            Button(l10n.downloadsInstallNow) {
                installCoordinator.pendingImportedRecord = nil
                Task {
                    await installCoordinator.installLocalRecord(
                        rec,
                        repository: repository,
                        downloadManager: downloadManager,
                        localOTAServer: localOTAServer
                    )
                }
            }
            Button(l10n.downloadsLater, role: .cancel) {
                installCoordinator.pendingImportedRecord = nil
            }
        } message: { rec in
            Text("\(rec.appName) v\(rec.version) (Build \(rec.build))\n\(rec.bundleIdentifier) • \(ByteFormatting.string(from: rec.sizeBytes))\nSHA-256: \(String(rec.computedSHA256.prefix(16)))…")
        }
        .alert(
            installCoordinator.alertTitle ?? "UniShelf",
            isPresented: Binding(
                get: { installCoordinator.alertMessage != nil },
                set: { if !$0 { installCoordinator.alertMessage = nil } }
            )
        ) {
            Button(l10n.actionDone, role: .cancel) {
                installCoordinator.alertMessage = nil
            }
        } message: {
            Text(installCoordinator.alertMessage ?? "")
        }
        .sheet(
            isPresented: Binding(
                get: { installCoordinator.pendingExportURL != nil },
                set: { if !$0 { installCoordinator.pendingExportURL = nil } }
            )
        ) {
            if let url = installCoordinator.pendingExportURL {
                ShareSheetView(items: [url])
            }
        }
        .overlay(alignment: .bottom) {
            if let toast = downloadManager.lastBannerMessage {
                HStack(spacing: 10) {
                    Image(systemName: toast.contains("⚠️") ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                        .foregroundStyle(toast.contains("⚠️") ? UniShelfTheme.warning : UniShelfTheme.mint)
                    Text(toast.replacingOccurrences(of: "⚠️ ", with: "").replacingOccurrences(of: "✓ ", with: ""))
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(.white)
                    Button {
                        downloadManager.lastBannerMessage = nil
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 11, weight: .bold))
                            .foregroundStyle(.white.opacity(0.75))
                    }
                    .buttonStyle(.plain)
                }
                .padding(.horizontal, 16)
                .padding(.vertical, 10)
                .background(
                    Capsule()
                        .fill(Color(hex: "#1E1B4B").opacity(0.92))
                        .shadow(color: .black.opacity(0.22), radius: 12, y: 6)
                )
                .padding(.bottom, 22)
                .transition(.move(edge: .bottom).combined(with: .opacity))
                .task(id: toast) {
                    try? await Task.sleep(nanoseconds: 3_500_000_000)
                    if downloadManager.lastBannerMessage == toast {
                        withAnimation { downloadManager.lastBannerMessage = nil }
                    }
                }
            }
        }
        .animation(.spring(response: 0.32, dampingFraction: 0.88), value: downloadManager.lastBannerMessage)
    }
}
