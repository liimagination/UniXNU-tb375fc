import SwiftUI

/// Crisp, compact app row card used inside horizontal shelves, lists, and search results.
struct AppRowCard: View {
    let app: CatalogApp
    var showSurfaceBackground: Bool = true
    var showCategoryTag: Bool = false

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var repository: SourceRepository

    var body: some View {
        HStack(spacing: 14) {
            AppIconView(
                iconURL: app.iconURL,
                primaryHex: app.primaryHex,
                accentHex: app.accentHex,
                category: app.category,
                size: 58,
                showDemoBadge: app.demoFlag
            )

            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 6) {
                    Text(app.name)
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundStyle(.primary)
                        .lineLimit(1)
                    if !app.license.isEmpty && app.license != "External Source" {
                        Text(app.license)
                            .font(.system(size: 10, weight: .semibold, design: .monospaced))
                            .foregroundStyle(UniShelfTheme.teal)
                            .padding(.horizontal, 5)
                            .padding(.vertical, 1.5)
                            .background(Capsule().fill(UniShelfTheme.teal.opacity(0.12)))
                    }
                }

                Text(app.subtitle)
                    .font(.system(size: 13))
                    .foregroundStyle(.secondary)
                    .lineLimit(2)

                HStack(spacing: 8) {
                    Text("v\(app.version)")
                        .font(.system(size: 11, weight: .medium, design: .monospaced))
                        .foregroundStyle(.tertiary)
                    if app.sizeBytes > 0 {
                        Text("• \(ByteFormatting.string(from: app.sizeBytes))")
                            .font(.system(size: 11))
                            .foregroundStyle(.tertiary)
                    }
                    if showCategoryTag {
                        Text("• \(repository.categoryName(for: app.category, language: appSettings.language))")
                            .font(.system(size: 11))
                            .foregroundStyle(.tertiary)
                    }
                }
            }

            Spacer(minLength: 8)

            ActionPillButton(app: app)
        }
        .padding(showSurfaceBackground ? 14 : 6)
        .background(
            Group {
                if showSurfaceBackground {
                    RoundedRectangle(cornerRadius: UniShelfTheme.compactCardRadius, style: .continuous)
                        .fill(UniShelfTheme.cardBackground)
                        .overlay(
                            RoundedRectangle(cornerRadius: UniShelfTheme.compactCardRadius, style: .continuous)
                                .strokeBorder(Color.primary.opacity(0.06), lineWidth: 0.75)
                        )
                }
            }
        )
        .contentShape(Rectangle())
    }
}
