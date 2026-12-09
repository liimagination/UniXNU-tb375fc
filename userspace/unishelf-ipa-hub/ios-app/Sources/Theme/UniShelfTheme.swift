import SwiftUI

/// Distinct UniShelf indigo/teal visual identity and HIG-aligned surface tokens.
enum UniShelfTheme {
    static let indigo = Color(hex: "#4F46E5")
    static let deepIndigo = Color(hex: "#312E81")
    static let teal = Color(hex: "#0D9488")
    static let mint = Color(hex: "#5EEAD4")
    static let sky = Color(hex: "#0284C7")
    static let warning = Color(hex: "#D97706")
    static let danger = Color(hex: "#DC2626")
    static let success = Color(hex: "#059669")

    static var brandGradient: LinearGradient {
        LinearGradient(
            colors: [indigo, teal],
            startPoint: .topLeading,
            endPoint: .bottomTrailing
        )
    }

    static var heroDefaultGradient: LinearGradient {
        LinearGradient(
            colors: [deepIndigo, indigo, teal],
            startPoint: .topLeading,
            endPoint: .bottomTrailing
        )
    }

    static let cardCornerRadius: CGFloat = 22
    static let iconCornerRatio: CGFloat = 0.225
    static let compactCardRadius: CGFloat = 16

    static let cardBackground = Color(uiColor: .secondarySystemGroupedBackground)
    static let pageBackground = Color(uiColor: .systemGroupedBackground)
    static let tertiaryFill = Color(uiColor: .tertiarySystemFill)
}

/// Custom geometric shelf-and-cubes brand emblem for UniShelf (100% original).
struct UniShelfMark: View {
    var size: CGFloat = 34

    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: size * 0.24, style: .continuous)
                .fill(UniShelfTheme.brandGradient)
            VStack(spacing: size * 0.065) {
                HStack(spacing: size * 0.065) {
                    RoundedRectangle(cornerRadius: size * 0.06, style: .continuous)
                        .fill(Color.white.opacity(0.96))
                        .frame(width: size * 0.23, height: size * 0.23)
                    RoundedRectangle(cornerRadius: size * 0.06, style: .continuous)
                        .fill(UniShelfTheme.mint.opacity(0.95))
                        .frame(width: size * 0.23, height: size * 0.23)
                }
                Capsule()
                    .fill(Color.white)
                    .frame(width: size * 0.60, height: size * 0.075)
                HStack(spacing: size * 0.06) {
                    RoundedRectangle(cornerRadius: size * 0.045, style: .continuous)
                        .fill(Color.white.opacity(0.86))
                        .frame(width: size * 0.34, height: size * 0.115)
                    RoundedRectangle(cornerRadius: size * 0.045, style: .continuous)
                        .fill(UniShelfTheme.mint.opacity(0.90))
                        .frame(width: size * 0.13, height: size * 0.115)
                }
            }
        }
        .frame(width: size, height: size)
        .shadow(color: UniShelfTheme.indigo.opacity(0.28), radius: size * 0.16, y: size * 0.06)
        .accessibilityLabel("UniShelf")
    }
}

extension Color {
    init(hex: String) {
        let cleaned = hex.trimmingCharacters(in: CharacterSet.alphanumerics.inverted)
        var value: UInt64 = 0
        Scanner(string: cleaned).scanHexInt64(&value)
        let r, g, b: Double
        switch cleaned.count {
        case 6:
            r = Double((value >> 16) & 0xFF) / 255.0
            g = Double((value >> 8) & 0xFF) / 255.0
            b = Double(value & 0xFF) / 255.0
        case 8:
            r = Double((value >> 16) & 0xFF) / 255.0
            g = Double((value >> 8) & 0xFF) / 255.0
            b = Double(value & 0xFF) / 255.0
        default:
            r = 0.31; g = 0.27; b = 0.90
        }
        self.init(red: r, green: g, blue: b)
    }
}

enum ByteFormatting {
    static func string(from bytes: Int64) -> String {
        if bytes <= 0 { return "—" }
        let formatter = ByteCountFormatter()
        formatter.allowedUnits = [.useKB, .useMB, .useGB]
        formatter.countStyle = .file
        formatter.includesUnit = true
        formatter.isAdaptive = true
        return formatter.string(fromByteCount: bytes)
    }

    static func speedString(bytesPerSecond: Double) -> String {
        if bytesPerSecond < 1024 { return "\(Int(max(0, bytesPerSecond))) B/s" }
        let formatter = ByteCountFormatter()
        formatter.allowedUnits = [.useKB, .useMB, .useGB]
        formatter.countStyle = .file
        return "\(formatter.string(fromByteCount: Int64(bytesPerSecond)))/s"
    }

    static func shortDate(from iso: String) -> String {
        guard !iso.isEmpty else { return "—" }
        let parser = ISO8601DateFormatter()
        parser.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        let date = parser.date(from: iso) ?? ISO8601DateFormatter().date(from: iso)
        guard let resolved = date else {
            return String(iso.prefix(10))
        }
        let out = DateFormatter()
        out.dateStyle = .medium
        out.timeStyle = .none
        return out.string(from: resolved)
    }
}
