import SwiftUI

/// Visual category shelf browser with adaptive iPad grid and filtered app listing.
struct CategoriesView: View {
    @State private var selectedCategoryID: String = "all"

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository

    private var l10n: L10n { appSettings.l10n }

    private var displayedApps: [CatalogApp] {
        repository.apps(in: selectedCategoryID)
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                // Category tile grid
                LazyVGrid(
                    columns: [GridItem(.adaptive(minimum: 190, maximum: 260), spacing: 14)],
                    spacing: 14
                ) {
                    categoryTile(
                        id: "all",
                        title: l10n.categoriesAll,
                        symbol: "square.stack.3d.up.fill",
                        hex: "#4F46E5",
                        count: repository.apps.count
                    )
                    ForEach(repository.categories) { cat in
                        categoryTile(
                            id: cat.id,
                            title: cat.displayTitle(for: appSettings.language),
                            symbol: cat.sfSymbol,
                            hex: cat.hexColor,
                            count: repository.apps(in: cat.id).count
                        )
                    }
                }
                .padding(.horizontal, 24)
                .padding(.top, 12)

                // Filtered shelf
                VStack(alignment: .leading, spacing: 14) {
                    HStack {
                        Text(selectedCategoryID == "all"
                             ? l10n.categoriesAll
                             : repository.categoryName(for: selectedCategoryID, language: appSettings.language))
                            .font(.system(size: 21, weight: .bold, design: .rounded))
                        Text("(\(displayedApps.count))")
                            .font(.system(size: 16, weight: .semibold, design: .rounded))
                            .foregroundStyle(.secondary)
                        Spacer()
                    }
                    .padding(.horizontal, 24)

                    if displayedApps.isEmpty {
                        ContentUnavailableView(
                            l10n.categoriesEmpty,
                            systemImage: "shippingbox",
                            description: Text(l10n.searchNoResultsHint)
                        )
                        .padding(.top, 36)
                    } else {
                        LazyVGrid(
                            columns: [GridItem(.adaptive(minimum: 340, maximum: 520), spacing: 16)],
                            spacing: 14
                        ) {
                            ForEach(displayedApps) { app in
                                NavigationLink(value: app) {
                                    AppRowCard(app: app, showCategoryTag: selectedCategoryID == "all")
                                }
                                .buttonStyle(.plain)
                            }
                        }
                        .padding(.horizontal, 24)
                    }
                }
                .padding(.bottom, 32)
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(l10n.categoriesTitle)
        .refreshable {
            await repository.refreshAll()
        }
    }

    private func categoryTile(id: String, title: String, symbol: String, hex: String, count: Int) -> some View {
        let isSelected = selectedCategoryID.caseInsensitiveCompare(id) == .orderedSame
        let color = Color(hex: hex)

        return Button {
            withAnimation(.spring(response: 0.25, dampingFraction: 0.85)) {
                selectedCategoryID = id
            }
        } label: {
            HStack(spacing: 12) {
                ZStack {
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .fill(isSelected ? Color.white.opacity(0.22) : color.opacity(0.14))
                        .frame(width: 44, height: 44)
                    Image(systemName: symbol)
                        .font(.system(size: 19, weight: .semibold))
                        .foregroundStyle(isSelected ? .white : color)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(.system(size: 15, weight: .bold))
                        .foregroundStyle(isSelected ? .white : .primary)
                        .lineLimit(1)
                    Text("\(count) \(l10n.appsCountSuffix)")
                        .font(.system(size: 12))
                        .foregroundStyle(isSelected ? Color.white.opacity(0.82) : .secondary)
                }
                Spacer(minLength: 0)
            }
            .padding(12)
            .background(
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                    .fill(isSelected
                          ? AnyShapeStyle(LinearGradient(colors: [color, UniShelfTheme.teal], startPoint: .topLeading, endPoint: .bottomTrailing))
                          : AnyShapeStyle(UniShelfTheme.cardBackground))
                    .overlay(
                        RoundedRectangle(cornerRadius: 16, style: .continuous)
                            .strokeBorder(isSelected ? Color.white.opacity(0.24) : Color.primary.opacity(0.06), lineWidth: 1)
                    )
            )
            .shadow(color: isSelected ? color.opacity(0.25) : .clear, radius: 10, y: 4)
        }
        .buttonStyle(.plain)
    }
}
