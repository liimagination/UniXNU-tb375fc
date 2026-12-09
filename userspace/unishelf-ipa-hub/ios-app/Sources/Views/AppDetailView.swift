import SwiftUI
import UIKit

/// Rich iPadOS app detail view with metadata strip, screenshot carousel, expandable
/// release notes, multi-version picker, install option menu, and SHA-256 verification sheet.
struct AppDetailView: View {
    let app: CatalogApp

    @State private var selectedVersion: AppVersionItem
    @State private var showFullNotes = false
    @State private var showFullDescription = false
    @State private var showVersionHistory = false
    @State private var showHashSheet = false
    @State private var copiedField: String?

    @EnvironmentObject private var appSettings: AppSettingsStore
    @EnvironmentObject private var downloadManager: DownloadManager
    @EnvironmentObject private var installCoordinator: InstallCoordinator
    @EnvironmentObject private var localOTAServer: LocalOTAServer
    @EnvironmentObject private var repository: SourceRepository

    init(app: CatalogApp) {
        self.app = app
        let initial = app.resolvedVersions.first ?? AppVersionItem(
            version: app.version,
            build: app.build,
            date: app.releaseDate,
            localizedDescription: app.localizedDescription,
            sizeBytes: app.sizeBytes,
            sha256: app.sha256,
            minOSVersion: app.minOSVersion,
            downloadURL: app.downloadURL,
            installManifestURL: app.installManifestURL
        )
        _selectedVersion = State(initialValue: initial)
    }

    private var l10n: L10n { appSettings.l10n }

    private var localRecord: LocalPackageRecord? {
        downloadManager.localPackage(for: app.bundleIdentifier, version: selectedVersion.version)
    }

    private var activeDownload: ActiveDownload? {
        downloadManager.activeDownload(for: app.bundleIdentifier, version: selectedVersion.version)
    }

    private var displaySize: Int64 {
        localRecord?.sizeBytes ?? selectedVersion.sizeBytes ?? app.sizeBytes
    }

    private var displayMinOS: String {
        selectedVersion.minOSVersion ?? app.minOSVersion
    }

    private var displayDate: String {
        selectedVersion.date ?? app.releaseDate
    }

    private var expectedHash: String {
        (selectedVersion.sha256 ?? app.sha256).trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 26) {
                headerHeroSection
                    .padding(.horizontal, 28)
                    .padding(.top, 12)

                if let dl = activeDownload {
                    activeProgressBanner(dl)
                        .padding(.horizontal, 28)
                }

                if app.demoFlag {
                    demoNoticeBanner
                        .padding(.horizontal, 28)
                }

                Divider().padding(.horizontal, 28)

                metadataStrip
                    .padding(.horizontal, 28)

                Divider().padding(.horizontal, 28)

                releaseNotesSection
                    .padding(.horizontal, 28)

                screenshotsSection

                descriptionSection
                    .padding(.horizontal, 28)

                Divider().padding(.horizontal, 28)

                packageInfoSection
                    .padding(.horizontal, 28)
                    .padding(.bottom, 40)
            }
        }
        .background(UniShelfTheme.pageBackground)
        .navigationTitle(app.name)
        .navigationBarTitleDisplayMode(.inline)
        .sheet(isPresented: $showHashSheet) {
            sha256InspectorSheet
        }
        .sheet(isPresented: $showVersionHistory) {
            versionHistorySheet
        }
    }

    // MARK: - Header

    private var headerHeroSection: some View {
        HStack(alignment: .top, spacing: 22) {
            AppIconView(
                iconURL: app.iconURL,
                primaryHex: app.primaryHex,
                accentHex: app.accentHex,
                category: app.category,
                size: 112,
                showDemoBadge: app.demoFlag
            )

            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 8) {
                    Text(app.name)
                        .font(.system(size: 30, weight: .bold, design: .rounded))
                    if selectedVersion.version != app.version {
                        Text("v\(selectedVersion.version)")
                            .font(.system(size: 12, weight: .bold, design: .monospaced))
                            .foregroundStyle(UniShelfTheme.indigo)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(Capsule().fill(UniShelfTheme.indigo.opacity(0.14)))
                    }
                }

                Text(app.subtitle)
                    .font(.system(size: 16))
                    .foregroundStyle(.secondary)

                Text(app.developerName)
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(UniShelfTheme.teal)

                Spacer(minLength: 6)

                HStack(spacing: 12) {
                    ActionPillButton(app: app, versionItem: selectedVersion, prominent: true)

                    Menu {
                        ForEach(AppInstallMethod.allCases) { method in
                            Button {
                                Task {
                                    await installCoordinator.install(
                                        app: app,
                                        versionItem: selectedVersion,
                                        localRecord: localRecord,
                                        downloadManager: downloadManager,
                                        localOTAServer: localOTAServer,
                                        method: method
                                    )
                                }
                            } label: {
                                Label(method.title(l10n: l10n), systemImage: method.symbol)
                            }
                        }
                        Divider()
                        Button {
                            installCoordinator.markInstalled(
                                bundleID: app.bundleIdentifier,
                                appName: app.name,
                                version: selectedVersion.version
                            )
                        } label: {
                            Label(l10n.detailMarkInstalled, systemImage: "checkmark.circle")
                        }
                        Button {
                            showHashSheet = true
                        } label: {
                            Label(l10n.detailSHA256Title, systemImage: "lock.shield")
                        }
                    } label: {
                        HStack(spacing: 5) {
                            Image(systemName: "ellipsis.circle.fill")
                            Text(l10n.detailInstallMethods)
                        }
                        .font(.system(size: 13, weight: .semibold, design: .rounded))
                        .foregroundStyle(UniShelfTheme.indigo)
                        .padding(.horizontal, 14)
                        .frame(height: 32)
                        .background(Capsule().fill(UniShelfTheme.indigo.opacity(0.11)))
                    }

                    if app.resolvedVersions.count > 1 {
                        Button {
                            showVersionHistory = true
                        } label: {
                            HStack(spacing: 4) {
                                Image(systemName: "clock.arrow.circlepath")
                                Text("\(app.resolvedVersions.count)")
                            }
                            .font(.system(size: 13, weight: .semibold, design: .rounded))
                            .foregroundStyle(.secondary)
                            .padding(.horizontal, 12)
                            .frame(height: 32)
                            .background(Capsule().fill(UniShelfTheme.tertiaryFill))
                        }
                        .buttonStyle(.plain)
                    }
                }
            }
            Spacer(minLength: 0)
        }
    }

    private func activeProgressBanner(_ dl: ActiveDownload) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text(dl.isVerifying ? l10n.actionVerifying : (dl.isPaused ? l10n.actionPause : "\(Int(dl.fractionCompleted * 100))%"))
                    .font(.system(size: 13, weight: .bold, design: .monospaced))
                    .foregroundStyle(UniShelfTheme.indigo)
                Spacer()
                if let err = dl.errorMessage {
                    Text(err)
                        .font(.caption)
                        .foregroundStyle(UniShelfTheme.danger)
                        .lineLimit(1)
                } else {
                    Text("\(ByteFormatting.string(from: dl.bytesWritten)) / \(ByteFormatting.string(from: max(dl.totalBytes, dl.expectedSizeBytes))) • \(ByteFormatting.speedString(bytesPerSecond: dl.bytesPerSecond))")
                        .font(.system(size: 12, design: .monospaced))
                        .foregroundStyle(.secondary)
                }
                Button(l10n.actionCancel, role: .destructive) {
                    downloadManager.cancelDownload(key: dl.id)
                }
                .font(.caption.weight(.semibold))
            }
            ProgressView(value: dl.fractionCompleted)
                .tint(UniShelfTheme.indigo)
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 14, style: .continuous)
                .fill(UniShelfTheme.cardBackground)
        )
    }

    private var demoNoticeBanner: some View {
        HStack(spacing: 10) {
            Image(systemName: "cube.transparent.fill")
                .foregroundStyle(UniShelfTheme.indigo)
            Text(l10n.detailDemoNotice)
                .font(.footnote)
                .foregroundStyle(.secondary)
            Spacer()
        }
        .padding(12)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(UniShelfTheme.indigo.opacity(0.08))
                .overlay(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(UniShelfTheme.indigo.opacity(0.20), lineWidth: 1)
                )
        )
    }

    // MARK: - Metadata Strip

    private var metadataStrip: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 0) {
                metaCell(
                    label: l10n.detailVersion,
                    value: selectedVersion.version,
                    footnote: "Build \(selectedVersion.build ?? app.build)"
                )
                metaDivider
                metaCell(
                    label: l10n.detailSize,
                    value: ByteFormatting.string(from: displaySize),
                    footnote: ".ipa"
                )
                metaDivider
                metaCell(
                    label: l10n.detailMinOS,
                    value: "iPadOS \(displayMinOS)+",
                    footnote: "arm64 / arm64e"
                )
                metaDivider
                metaCell(
                    label: l10n.detailLicense,
                    value: app.license.isEmpty ? "—" : app.license,
                    footnote: repository.categoryName(for: app.category, language: appSettings.language)
                )
                metaDivider
                Button {
                    showHashSheet = true
                } label: {
                    VStack(spacing: 5) {
                        Text(l10n.detailIntegrity)
                            .font(.system(size: 10, weight: .bold))
                            .foregroundStyle(.secondary)
                        HStack(spacing: 4) {
                            Image(systemName: hashSymbolName)
                                .font(.system(size: 16, weight: .bold))
                                .foregroundStyle(hashTintColor)
                            Text(hashShortLabel)
                                .font(.system(size: 16, weight: .bold, design: .rounded))
                                .foregroundStyle(hashTintColor)
                        }
                        Text(expectedHash.isEmpty ? "CryptoKit" : String(expectedHash.prefix(10)) + "…")
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundStyle(.secondary)
                    }
                    .frame(minWidth: 132)
                    .padding(.horizontal, 12)
                }
                .buttonStyle(.plain)
            }
        }
    }

    private func metaCell(label: String, value: String, footnote: String) -> some View {
        VStack(spacing: 5) {
            Text(label)
                .font(.system(size: 10, weight: .bold))
                .foregroundStyle(.secondary)
            Text(value)
                .font(.system(size: 17, weight: .bold, design: .rounded))
                .foregroundStyle(.primary)
                .lineLimit(1)
            Text(footnote)
                .font(.system(size: 11))
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
        .frame(minWidth: 120)
        .padding(.horizontal, 12)
    }

    private var metaDivider: some View {
        Rectangle()
            .fill(Color.primary.opacity(0.10))
            .frame(width: 1, height: 40)
    }

    private var hashSymbolName: String {
        switch localRecord?.verificationState {
        case .matched: return "checkmark.shield.fill"
        case .mismatch: return "exclamationmark.shield.fill"
        case .unavailable, .none: return "lock.shield"
        }
    }

    private var hashTintColor: Color {
        switch localRecord?.verificationState {
        case .matched: return UniShelfTheme.success
        case .mismatch: return UniShelfTheme.danger
        case .unavailable, .none: return UniShelfTheme.indigo
        }
    }

    private var hashShortLabel: String {
        switch localRecord?.verificationState {
        case .matched: return l10n.detailVerified
        case .mismatch: return "!"
        case .unavailable, .none: return l10n.detailUnchecked
        }
    }

    // MARK: - Release Notes

    private var releaseNotesSection: some View {
        let notes = (selectedVersion.localizedDescription ?? app.latestReleaseNotes).trimmingCharacters(in: .whitespacesAndNewlines)
        return VStack(alignment: .leading, spacing: 10) {
            HStack(alignment: .firstTextBaseline) {
                Text(l10n.detailWhatsNew)
                    .font(.system(size: 21, weight: .bold, design: .rounded))
                Spacer()
                Button(l10n.detailVersionHistory) {
                    showVersionHistory = true
                }
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(UniShelfTheme.indigo)
            }

            HStack {
                Text("v\(selectedVersion.version) (Build \(selectedVersion.build ?? app.build))")
                    .font(.system(size: 13, weight: .semibold, design: .monospaced))
                    .foregroundStyle(.secondary)
                Spacer()
                Text(ByteFormatting.shortDate(from: displayDate))
                    .font(.system(size: 13))
                    .foregroundStyle(.secondary)
            }

            Text(notes.isEmpty ? "—" : notes)
                .font(.system(size: 15))
                .lineLimit(showFullNotes ? nil : 3)
                .foregroundStyle(.primary)

            if notes.count > 90 {
                Button(showFullNotes ? l10n.detailLess : l10n.detailMore) {
                    withAnimation { showFullNotes.toggle() }
                }
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(UniShelfTheme.indigo)
            }
        }
    }

    // MARK: - Screenshots Carousel

    private var screenshotsSection: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(l10n.detailPreview)
                .font(.system(size: 21, weight: .bold, design: .rounded))
                .padding(.horizontal, 28)

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 16) {
                    if app.screenshots.isEmpty {
                        ForEach(0..<2, id: \.self) { idx in
                            syntheticPreviewCard(index: idx)
                        }
                    } else {
                        ForEach(Array(app.screenshots.enumerated()), id: \.offset) { idx, urlString in
                            if let url = URL(string: urlString) {
                                AsyncImage(url: url) { phase in
                                    switch phase {
                                    case .success(let image):
                                        image
                                            .resizable()
                                            .aspectRatio(contentMode: .fill)
                                            .frame(width: 460, height: 288)
                                            .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
                                            .overlay(
                                                RoundedRectangle(cornerRadius: 18, style: .continuous)
                                                    .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
                                            )
                                    case .failure, .empty:
                                        syntheticPreviewCard(index: idx)
                                    @unknown default:
                                        syntheticPreviewCard(index: idx)
                                    }
                                }
                            } else {
                                syntheticPreviewCard(index: idx)
                            }
                        }
                    }
                }
                .padding(.horizontal, 28)
            }
        }
    }

    private func syntheticPreviewCard(index: Int) -> some View {
        let c1 = Color(hex: app.primaryHex)
        let c2 = Color(hex: app.accentHex)
        return ZStack {
            LinearGradient(colors: [c1, c2], startPoint: .topLeading, endPoint: .bottomTrailing)
            HStack(spacing: 12) {
                // Mock sidebar
                VStack(spacing: 10) {
                    ForEach(0..<4, id: \.self) { row in
                        RoundedRectangle(cornerRadius: 6, style: .continuous)
                            .fill(row == index ? c1.opacity(0.32) : Color.secondary.opacity(0.16))
                            .frame(height: 22)
                    }
                    Spacer()
                }
                .padding(12)
                .frame(width: 96)
                .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(Color(uiColor: .secondarySystemBackground)))

                // Mock main canvas
                VStack(alignment: .leading, spacing: 12) {
                    HStack {
                        Image(systemName: CatalogCategory.defaultSymbol(for: app.category))
                            .font(.system(size: 18, weight: .bold))
                            .foregroundStyle(.white)
                        Text("\(app.name) · Preview \(index + 1)")
                            .font(.system(size: 14, weight: .bold, design: .rounded))
                            .foregroundStyle(.white)
                        Spacer()
                    }
                    .padding(14)
                    .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(c1.opacity(0.88)))

                    if index == 0 {
                        HStack(spacing: 10) {
                            ForEach(0..<2, id: \.self) { _ in
                                RoundedRectangle(cornerRadius: 10, style: .continuous)
                                    .fill(Color(uiColor: .systemBackground))
                                    .frame(maxHeight: .infinity)
                            }
                        }
                    } else {
                        HStack(alignment: .bottom, spacing: 8) {
                            ForEach(0..<9, id: \.self) { bar in
                                RoundedRectangle(cornerRadius: 4, style: .continuous)
                                    .fill(c1.opacity(0.35 + Double(bar % 3) * 0.22))
                                    .frame(height: CGFloat(28 + ((bar * 23) % 72)))
                            }
                        }
                        .padding(14)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
                        .background(RoundedRectangle(cornerRadius: 10, style: .continuous).fill(Color(uiColor: .systemBackground)))
                    }
                }
            }
            .padding(18)
            .background(
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                    .fill(Color(uiColor: .systemGroupedBackground).opacity(0.95))
                    .padding(16)
            )
        }
        .frame(width: 440, height: 275)
        .clipShape(RoundedRectangle(cornerRadius: 18, style: .continuous))
        .shadow(color: c1.opacity(0.18), radius: 10, y: 5)
    }

    // MARK: - Description & Info

    private var descriptionSection: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text(l10n.detailDescription)
                .font(.system(size: 21, weight: .bold, design: .rounded))
            Text(app.localizedDescription)
                .font(.system(size: 15))
                .lineSpacing(4)
                .lineLimit(showFullDescription ? nil : 5)
            if app.localizedDescription.count > 160 {
                Button(showFullDescription ? l10n.detailLess : l10n.detailMore) {
                    withAnimation { showFullDescription.toggle() }
                }
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(UniShelfTheme.indigo)
            }
        }
    }

    private var packageInfoSection: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(l10n.detailInfo)
                .font(.system(size: 21, weight: .bold, design: .rounded))

            VStack(spacing: 0) {
                infoRow(title: l10n.detailBundleID, value: app.bundleIdentifier, mono: true)
                Divider()
                infoRow(title: l10n.detailDeveloper, value: app.developerName)
                Divider()
                infoRow(title: l10n.detailLicense, value: app.license)
                Divider()
                infoRow(title: l10n.detailReleaseDate, value: ByteFormatting.shortDate(from: displayDate))
                Divider()
                infoRow(title: l10n.detailSource, value: app.sourceName ?? "UniShelf")
                if !app.homepageURL.isEmpty, let url = URL(string: app.homepageURL) {
                    Divider()
                    HStack {
                        Text(l10n.detailHomepage)
                            .foregroundStyle(.secondary)
                        Spacer()
                        Link(app.homepageURL, destination: url)
                            .font(.system(size: 13))
                            .lineLimit(1)
                    }
                    .padding(.vertical, 12)
                    .padding(.horizontal, 16)
                }
            }
            .background(
                RoundedRectangle(cornerRadius: 16, style: .continuous)
                    .fill(UniShelfTheme.cardBackground)
            )
        }
    }

    private func infoRow(title: String, value: String, mono: Bool = false) -> some View {
        HStack {
            Text(title)
                .font(.system(size: 14))
                .foregroundStyle(.secondary)
            Spacer(minLength: 16)
            Text(value)
                .font(mono ? .system(size: 13, design: .monospaced) : .system(size: 14, weight: .medium))
                .foregroundStyle(.primary)
                .textSelection(.enabled)
        }
        .padding(.vertical, 12)
        .padding(.horizontal, 16)
    }

    // MARK: - Sheets

    private var sha256InspectorSheet: some View {
        NavigationStack {
            List {
                Section {
                    HStack(spacing: 14) {
                        Image(systemName: hashSymbolName)
                            .font(.system(size: 36))
                            .foregroundStyle(hashTintColor)
                        VStack(alignment: .leading, spacing: 4) {
                            Text("\(app.name) v\(selectedVersion.version)")
                                .font(.headline)
                            Text(verificationStatusText)
                                .font(.subheadline)
                                .foregroundStyle(.secondary)
                        }
                    }
                    .padding(.vertical, 6)
                }

                Section(l10n.detailExpectedHash) {
                    hashCopyRow(id: "expected", value: expectedHash.isEmpty ? "—" : expectedHash)
                }

                Section(l10n.detailActualHash) {
                    hashCopyRow(id: "actual", value: localRecord?.computedSHA256 ?? "—")
                }
            }
            .navigationTitle(l10n.detailSHA256Title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button(l10n.actionDone) { showHashSheet = false }
                }
            }
        }
    }

    private var verificationStatusText: String {
        switch localRecord?.verificationState {
        case .matched: return l10n.detailHashMatched
        case .mismatch: return l10n.detailHashMismatch
        case .unavailable, .none: return l10n.detailHashPending
        }
    }

    private func hashCopyRow(id: String, value: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(value)
                .font(.system(size: 12, design: .monospaced))
                .textSelection(.enabled)
            if value != "—" {
                Button {
                    UIPasteboard.general.string = value
                    copiedField = id
                } label: {
                    Label(copiedField == id ? l10n.actionCopied : l10n.actionCopy,
                          systemImage: copiedField == id ? "checkmark" : "doc.on.doc")
                        .font(.caption.weight(.semibold))
                }
            }
        }
        .padding(.vertical, 4)
    }

    private var versionHistorySheet: some View {
        NavigationStack {
            List(app.resolvedVersions) { ver in
                HStack(alignment: .top, spacing: 14) {
                    VStack(alignment: .leading, spacing: 4) {
                        HStack(spacing: 8) {
                            Text("v\(ver.version)")
                                .font(.system(size: 16, weight: .bold, design: .monospaced))
                            if ver.version == app.version {
                                Text("LATEST")
                                    .font(.system(size: 9, weight: .heavy, design: .rounded))
                                    .foregroundStyle(.white)
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2)
                                    .background(Capsule().fill(UniShelfTheme.teal))
                            }
                            if ver.version == selectedVersion.version {
                                Image(systemName: "checkmark.circle.fill")
                                    .foregroundStyle(UniShelfTheme.indigo)
                            }
                        }
                        Text("\(ByteFormatting.shortDate(from: ver.date ?? "")) • \(ByteFormatting.string(from: ver.sizeBytes ?? 0)) • iPadOS \(ver.minOSVersion ?? app.minOSVersion)+")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        if let desc = ver.localizedDescription, !desc.isEmpty {
                            Text(desc)
                                .font(.subheadline)
                                .foregroundStyle(.primary)
                                .padding(.top, 2)
                        }
                    }
                    Spacer()
                    ActionPillButton(app: app, versionItem: ver)
                }
                .padding(.vertical, 6)
                .contentShape(Rectangle())
                .onTapGesture {
                    selectedVersion = ver
                    showVersionHistory = false
                }
            }
            .navigationTitle(l10n.detailVersionHistory)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button(l10n.actionDone) { showVersionHistory = false }
                }
            }
        }
    }
}
