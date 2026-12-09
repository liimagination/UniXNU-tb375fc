import SwiftUI

/// Editorial Today/Featured showcase with hero carousel and curated horizontal shelves.
struct DiscoverView: View {
    @Binding var selectedTab: UniShelfTab

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository
    @EnvironmentObject private var downloadManager: DownloadManager

    private var l10n: L10n { appSettings.l10n }

    private var recentlyUpdatedApps: [CatalogApp] {
        repository.apps.sorted { $0.releaseDate > $1.releaseDate }
    }

    private var productivityAndDevApps: [CatalogApp] {
        let filtered = repository.apps.filter {
            let c = $0.category.lowercased()
            return c == "productivity" || c == "developer"
        }
        return filtered.isEmpty ? repository.apps : filtered
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 28) {
                brandHeaderBar
                    .padding(.horizontal, 24)
                    .padding(.top, 8)

                if repository.isUsingOfflineFallback {
                    offlineNoticeBanner
                        .padding(.horizontal, 24)
                }

                // Editorial Featured Carousel
                if !featuredPairs.isEmpty {
                    VStack(alignment: .leading, spacing: 14) {
                        sectionHeader(title: l10n.discoverFeatured, subtitle: l10n.discoverTodaySubtitle)
                            .padding(.horizontal, 24)

                        ScrollView(.horizontal, showsIndicators: false) {
                            LazyHStack(spacing: 18) {
                                ForEach(featuredPairs, id: \.0.id) { item, app in
                                    NavigationLink(value: app) {
                                        FeaturedHeroCard(item: item, app: app)
                                            .frame(width: 410)
                                    }
                                    .buttonStyle(.plain)
                                }
                            }
                            .padding(.horizontal, 24)
                            .padding(.vertical, 4)
                        }
                    }
                }

                // Quick Category Strip
                if !repository.categories.isEmpty {
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 12) {
                            ForEach(repository.categories) { cat in
                                Button {
                                    selectedTab = .categories
                                } label: {
                                    HStack(spacing: 8) {
                                        Image(systemName: cat.sfSymbol)
                                            .font(.system(size: 13, weight: .semibold))
                                            .foregroundStyle(Color(hex: cat.hexColor))
                                        Text(cat.displayTitle(for: appSettings.language))
                                            .font(.system(size: 14, weight: .semibold))
                                            .foregroundStyle(.primary)
                                        Text("\(repository.apps(in: cat.id).count)")
                                            .font(.system(size: 12, weight: .bold, design: .rounded))
                                            .foregroundStyle(.secondary)
                                    }
                                    .padding(.horizontal, 14)
                                    .padding(.vertical, 9)
                                    .background(
                                        Capsule()
                                            .fill(UniShelfTheme.cardBackground)
                                            .overlay(Capsule().strokeBorder(Color.primary.opacity(0.07), lineWidth: 0.75))
                                    )
                                }
                                .buttonStyle(.plain)
                            }
                        }
                        .padding(.horizontal, 24)
                    }
                }

                // Recently Updated Two-Column iPad Shelf
                VStack(alignment: .leading, spacing: 14) {
                    sectionHeader(
                        title: l10n.discoverRecentlyUpdated,
                        actionTitle: l10n.actionSeeAll
                    ) {
                        selectedTab = .categories
                    }
                    .padding(.horizontal, 24)

                    LazyVGrid(
                        columns: [GridItem(.adaptive(minimum: 340, maximum: 520), spacing: 16)],
                        spacing: 14
                    ) {
                        ForEach(recentlyUpdatedApps) { app in
                            NavigationLink(value: app) {
                                AppRowCard(app: app, showCategoryTag: true)
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .padding(.horizontal, 24)
                }

                // Horizontal Curated Shelf
                if !productivityAndDevApps.isEmpty {
                    VStack(alignment: .leading, spacing: 14) {
                        sectionHeader(title: l10n.discoverDeveloperTools)
                            .padding(.horizontal, 24)

                        ScrollView(.horizontal, showsIndicators: false) {
                            LazyHStack(spacing: 16) {
                                ForEach(productivityAndDevApps) { app in
                                    NavigationLink(value: app) {
                                        compactShowcaseTile(app: app)
                                    }
                                    .buttonStyle(.plain)
                                }
                            }
                            .padding(.horizontal, 24)
                            .padding(.vertical, 4)
                        }
                    }
                }

                // Footer attribution ensuring unmistakable UniShelf identity
                HStack(spacing: 10) {
                    UniShelfMark(size: 22)
                    Text("\(l10n.brandBannerTitle) — \(l10n.brandDisclaimer)")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                .padding(.horizontal, 24)
                .padding(.top, 8)
                .padding(.bottom, 32)
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(l10n.tabDiscover)
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItem(placement: .topBarTrailing) {
                Button {
                    Task { await repository.refreshAll() }
                } label: {
                    if repository.isRefreshing {
                        ProgressView()
                    } else {
                        Label(l10n.actionRefresh, systemImage: "arrow.clockwise")
                    }
                }
            }
        }
        .refreshable {
            await repository.refreshAll()
        }
    }

    private var featuredPairs: [(FeaturedItem, CatalogApp)] {
        repository.featured.compactMap { feat in
            guard let app = repository.app(for: feat.bundleIdentifier) else { return nil }
            return (feat, app)
        }
    }

    private var brandHeaderBar: some View {
        HStack(spacing: 16) {
            UniShelfMark(size: 46)
            VStack(alignment: .leading, spacing: 2) {
                Text(l10n.brandBannerTitle)
                    .font(.system(size: 24, weight: .bold, design: .rounded))
                    .foregroundStyle(.primary)
                Text(l10n.brandTagline)
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
            }
            Spacer()
            HStack(spacing: 12) {
                statChip(
                    value: "\(repository.sources.filter(\.isEnabled).count)",
                    label: l10n.sourcesConnectedLabel,
                    icon: "server.rack",
                    color: UniShelfTheme.indigo
                )
                statChip(
                    value: "\(downloadManager.vaultPackages.count)",
                    label: l10n.vaultPackagesLabel,
                    icon: "internaldrive.fill",
                    color: UniShelfTheme.teal
                )
            }
        }
    }

    private func statChip(value: String, label: String, icon: String, color: Color) -> some View {
        HStack(spacing: 8) {
            Image(systemName: icon)
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(color)
            VStack(alignment: .leading, spacing: 0) {
                Text(value)
                    .font(.system(size: 14, weight: .bold, design: .rounded))
                Text(label)
                    .font(.system(size: 10))
                    .foregroundStyle(.secondary)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(UniShelfTheme.cardBackground)
                .overlay(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(color.opacity(0.20), lineWidth: 1)
                )
        )
    }

    private var offlineNoticeBanner: some View {
        HStack(spacing: 12) {
            Image(systemName: "antenna.radiowaves.left.and.right")
                .font(.system(size: 18, weight: .semibold))
                .foregroundStyle(UniShelfTheme.teal)
            Text(l10n.discoverOfflineBanner)
                .font(.system(size: 13))
                .foregroundStyle(.secondary)
            Spacer()
            Button {
                selectedTab = .sources
            } label: {
                Text(l10n.tabSources)
                    .font(.system(size: 12, weight: .bold, design: .rounded))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 6)
                    .background(Capsule().fill(UniShelfTheme.brandGradient))
            }
            .buttonStyle(.plain)
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 16, style: .continuous)
                .fill(UniShelfTheme.teal.opacity(0.09))
                .overlay(
                    RoundedRectangle(cornerRadius: 16, style: .continuous)
                        .strokeBorder(UniShelfTheme.teal.opacity(0.24), lineWidth: 1)
                )
        )
    }

    private func sectionHeader(
        title: String,
        subtitle: String? = nil,
        actionTitle: String? = nil,
        action: (() -> Void)? = nil
    ) -> some View {
        HStack(alignment: .firstTextBaseline) {
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(.system(size: 22, weight: .bold, design: .rounded))
                if let subtitle {
                    Text(subtitle)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }
            Spacer()
            if let actionTitle, let action {
                Button(actionTitle, action: action)
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(UniShelfTheme.indigo)
            }
        }
    }

    private func compactShowcaseTile(app: CatalogApp) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(spacing: 12) {
                AppIconView(
                    iconURL: app.iconURL,
                    primaryHex: app.primaryHex,
                    accentHex: app.accentHex,
                    category: app.category,
                    size: 54,
                    showDemoBadge: app.demoFlag
                )
                Spacer()
                ActionPillButton(app: app)
            }
            VStack(alignment: .leading, spacing: 4) {
                Text(app.name)
                    .font(.system(size: 16, weight: .bold))
                    .foregroundStyle(.primary)
                    .lineLimit(1)
                Text(app.subtitle)
                    .font(.system(size: 13))
                    .foregroundStyle(.secondary)
                    .lineLimit(2)
            }
            Spacer(minLength: 0)
            HStack {
                Text(app.license)
                    .font(.system(size: 11, weight: .semibold, design: .monospaced))
                    .foregroundStyle(UniShelfTheme.teal)
                Spacer()
                Text("v\(app.version) • \(ByteFormatting.string(from: app.sizeBytes))")
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.tertiary)
            }
        }
        .padding(16)
        .frame(width: 268, height: 168)
        .background(
            RoundedRectangle(cornerRadius: 18, style: .continuous)
                .fill(UniShelfTheme.cardBackground)
                .overlay(
                    RoundedRectangle(cornerRadius: 18, style: .continuous)
                        .strokeBorder(Color(hex: app.primaryHex).opacity(0.18), lineWidth: 1)
                )
        )
    }
}
