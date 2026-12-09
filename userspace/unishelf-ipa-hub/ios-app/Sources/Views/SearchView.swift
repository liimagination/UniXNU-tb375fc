import SwiftUI

/// Live catalog search by name, Bundle ID, developer, license, or category with recent query history.
struct SearchView: View {
    @State private var query = ""
    @State private var selectedLicense: String = "ALL"

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository

    private var l10n: L10n { appSettings.l10n }

    private var availableLicenses: [String] {
        let set = Set(repository.apps.map(\.license).filter { !$0.isEmpty })
        return ["ALL"] + set.sorted()
    }

    private var filteredApps: [CatalogApp] {
        let q = query.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return repository.apps.filter { app in
            if selectedLicense != "ALL" && app.license != selectedLicense {
                return false
            }
            if q.isEmpty { return true }
            return app.name.lowercased().contains(q)
                || app.subtitle.lowercased().contains(q)
                || app.bundleIdentifier.lowercased().contains(q)
                || app.developerName.lowercased().contains(q)
                || app.category.lowercased().contains(q)
                || app.license.lowercased().contains(q)
        }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                // License filter chips
                if availableLicenses.count > 2 {
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 8) {
                            ForEach(availableLicenses, id: \.self) { lic in
                                let active = selectedLicense == lic
                                Button {
                                    selectedLicense = lic
                                } label: {
                                    Text(lic == "ALL" ? l10n.categoriesAll : lic)
                                        .font(.system(size: 12, weight: .semibold, design: .rounded))
                                        .foregroundStyle(active ? .white : .primary)
                                        .padding(.horizontal, 12)
                                        .padding(.vertical, 6)
                                        .background(
                                            Capsule()
                                                .fill(active ? AnyShapeStyle(UniShelfTheme.brandGradient) : AnyShapeStyle(UniShelfTheme.cardBackground))
                                        )
                                }
                                .buttonStyle(.plain)
                            }
                        }
                        .padding(.horizontal, 24)
                    }
                    .padding(.top, 8)
                }

                if query.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && !appSettings.recentSearches.isEmpty {
                    VStack(alignment: .leading, spacing: 10) {
                        HStack {
                            Text(l10n.searchRecent)
                                .font(.headline)
                            Spacer()
                            Button(l10n.searchClear) {
                                appSettings.clearRecentSearches()
                            }
                            .font(.subheadline)
                            .foregroundStyle(UniShelfTheme.indigo)
                        }
                        ScrollView(.horizontal, showsIndicators: false) {
                            HStack(spacing: 8) {
                                ForEach(appSettings.recentSearches, id: \.self) { recent in
                                    Button {
                                        query = recent
                                    } label: {
                                        Label(recent, systemImage: "clock.arrow.circlepath")
                                            .font(.system(size: 13))
                                            .padding(.horizontal, 12)
                                            .padding(.vertical, 7)
                                            .background(Capsule().fill(UniShelfTheme.cardBackground))
                                    }
                                    .buttonStyle(.plain)
                                }
                            }
                        }
                    }
                    .padding(.horizontal, 24)
                }

                if filteredApps.isEmpty {
                    ContentUnavailableView(
                        l10n.searchNoResults,
                        systemImage: "magnifyingglass",
                        description: Text(l10n.searchNoResultsHint)
                    )
                    .padding(.top, 60)
                } else {
                    LazyVGrid(
                        columns: [GridItem(.adaptive(minimum: 340, maximum: 520), spacing: 16)],
                        spacing: 14
                    ) {
                        ForEach(filteredApps) { app in
                            NavigationLink(value: app) {
                                AppRowCard(app: app, showCategoryTag: true)
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .padding(.horizontal, 24)
                    .padding(.bottom, 32)
                }
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(l10n.tabSearch)
        .searchable(text: $query, placement: .navigationBarDrawer(displayMode: .always), prompt: l10n.searchPrompt)
        .onSubmit(of: .search) {
            appSettings.recordSearch(query)
        }
    }
}
