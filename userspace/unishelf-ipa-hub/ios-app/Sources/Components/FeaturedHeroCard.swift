import SwiftUI

/// Large editorial gradient hero card for the Discover showcase carousel.
struct FeaturedHeroCard: View {
    let item: FeaturedItem
    let app: CatalogApp

    var body: some View {
        let startColor = Color(hex: item.gradientStartHex ?? app.primaryHex)
        let endColor = Color(hex: item.gradientEndHex ?? app.accentHex)

        ZStack(alignment: .bottom) {
            // Smooth multi-stop gradient with subtle geometric shelf backdrop
            LinearGradient(
                colors: [startColor, startColor.opacity(0.86), endColor],
                startPoint: .topLeading,
                endPoint: .bottomTrailing
            )
            .overlay(alignment: .topTrailing) {
                ZStack {
                    Circle()
                        .fill(Color.white.opacity(0.11))
                        .frame(width: 220, height: 220)
                        .offset(x: 60, y: -55)
                    RoundedRectangle(cornerRadius: 28, style: .continuous)
                        .fill(Color.white.opacity(0.08))
                        .frame(width: 145, height: 145)
                        .rotationEffect(.degrees(14))
                        .offset(x: -18, y: 18)
                    Image(systemName: CatalogCategory.defaultSymbol(for: app.category))
                        .font(.system(size: 64, weight: .semibold))
                        .foregroundStyle(Color.white.opacity(0.22))
                        .rotationEffect(.degrees(-8))
                        .offset(x: -22, y: 20)
                }
                .allowsHitTesting(false)
            }

            VStack(alignment: .leading, spacing: 12) {
                // Editorial header
                VStack(alignment: .leading, spacing: 6) {
                    Text(item.eyebrow.uppercased())
                        .font(.system(size: 11, weight: .heavy, design: .rounded))
                        .tracking(1.1)
                        .foregroundStyle(Color.white.opacity(0.82))
                        .padding(.horizontal, 9)
                        .padding(.vertical, 3.5)
                        .background(Capsule().fill(Color.white.opacity(0.16)))

                    Text(item.headline)
                        .font(.system(size: 30, weight: .bold, design: .rounded))
                        .foregroundStyle(.white)
                        .lineLimit(1)

                    Text(item.tagline)
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(Color.white.opacity(0.88))
                        .lineLimit(2)
                        .frame(maxWidth: 340, alignment: .leading)
                }
                .padding(.horizontal, 22)
                .padding(.top, 22)

                Spacer(minLength: 10)

                // Frosted bottom app bar
                HStack(spacing: 12) {
                    AppIconView(
                        iconURL: app.iconURL,
                        primaryHex: app.primaryHex,
                        accentHex: app.accentHex,
                        category: app.category,
                        size: 46
                    )

                    VStack(alignment: .leading, spacing: 2) {
                        Text(app.name)
                            .font(.system(size: 15, weight: .semibold))
                            .foregroundStyle(.white)
                            .lineLimit(1)
                        Text("v\(app.version) • \(app.license)")
                            .font(.system(size: 12))
                            .foregroundStyle(Color.white.opacity(0.78))
                            .lineLimit(1)
                    }

                    Spacer(minLength: 6)

                    ActionPillButton(app: app, onDarkSurface: true)
                }
                .padding(.horizontal, 18)
                .padding(.vertical, 12)
                .background(Color.black.opacity(0.22))
            }
        }
        .frame(height: 256)
        .clipShape(RoundedRectangle(cornerRadius: UniShelfTheme.cardCornerRadius, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: UniShelfTheme.cardCornerRadius, style: .continuous)
                .strokeBorder(Color.white.opacity(0.18), lineWidth: 1)
        )
        .shadow(color: startColor.opacity(0.28), radius: 16, y: 8)
    }
}
