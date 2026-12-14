import SwiftUI
import UIKit

/// Clean squircle app icon with remote `AsyncImage` loading and crisp indigo/teal SF Symbol fallback.
struct AppIconView: View {
    let iconURL: String
    let primaryHex: String
    let accentHex: String
    let category: String
    var size: CGFloat = 60
    var showDemoBadge: Bool = false

    var body: some View {
        let radius = size * UniShelfTheme.iconCornerRatio
        ZStack(alignment: .bottomTrailing) {
            Group {
                if let url = URL(string: iconURL), !iconURL.isEmpty, url.isFileURL,
                   let uiImage = UIImage(contentsOfFile: url.path) {
                    Image(uiImage: uiImage)
                        .resizable()
                        .aspectRatio(contentMode: .fill)
                } else if let url = URL(string: iconURL), !iconURL.isEmpty,
                          let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" {
                    AsyncImage(url: url, transaction: Transaction(animation: .easeInOut(duration: 0.2))) { phase in
                        switch phase {
                        case .success(let image):
                            image
                                .resizable()
                                .aspectRatio(contentMode: .fill)
                        case .failure, .empty:
                            fallbackArtwork
                        @unknown default:
                            fallbackArtwork
                        }
                    }
                } else {
                    fallbackArtwork
                }
            }
            .frame(width: size, height: size)
            .clipShape(RoundedRectangle(cornerRadius: radius, style: .continuous))
            .overlay(
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .strokeBorder(Color.primary.opacity(0.10), lineWidth: 0.75)
            )
            .shadow(color: Color(hex: primaryHex).opacity(0.18), radius: size * 0.10, y: size * 0.04)

            if showDemoBadge && size >= 52 {
                Text("DEMO")
                    .font(.system(size: max(8, size * 0.13), weight: .heavy, design: .rounded))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 4)
                    .padding(.vertical, 1.5)
                    .background(Capsule().fill(Color.black.opacity(0.68)))
                    .offset(x: 3, y: 3)
            }
        }
    }

    private var fallbackArtwork: some View {
        ZStack {
            LinearGradient(
                colors: [Color(hex: primaryHex), Color(hex: accentHex)],
                startPoint: .topLeading,
                endPoint: .bottomTrailing
            )
            Circle()
                .fill(Color.white.opacity(0.16))
                .frame(width: size * 0.85, height: size * 0.85)
                .offset(x: -size * 0.25, y: -size * 0.28)
            Image(systemName: CatalogCategory.defaultSymbol(for: category))
                .font(.system(size: size * 0.40, weight: .semibold))
                .foregroundStyle(.white)
        }
    }
}
