import Foundation
import SwiftUI

enum AppLanguage: String, CaseIterable, Identifiable, Codable {
    case zhHans = "zh-Hans"
    case english = "en"

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .zhHans: return "简体中文"
        case .english: return "English"
        }
    }
}

/// Lightweight bilingual string resolver (defaults to Simplified Chinese for iPadOS locale).
struct L10n {
    let language: AppLanguage

    private func t(_ zh: String, _ en: String) -> String {
        language == .zhHans ? zh : en
    }

    // MARK: - Brand
    var brandName: String { "UniShelf" }
    var brandTagline: String { t("本地自托管 IPA 应用库", "Self-Hosted IPA Hub") }
    var brandBannerTitle: String { "UniShelf — Self-Hosted IPA Hub" }
    var brandDisclaimer: String {
        t(
            "独立自托管目录工具，仅用于分发您自己的开源、企业内测与自签名 .ipa 软件包。",
            "Independent self-hosted catalog for your own open-source, in-house, and self-signed .ipa packages."
        )
    }

    // MARK: - Navigation Tabs
    var tabDiscover: String { t("探索", "Discover") }
    var tabCategories: String { t("分类", "Categories") }
    var tabSearch: String { t("搜索", "Search") }
    var tabUpdates: String { t("更新", "Updates") }
    var tabDownloads: String { t("下载库", "Downloads") }
    var tabSources: String { t("软件源", "Sources") }
    var tabSettings: String { t("设置", "Settings") }

    // MARK: - Action Pills
    var actionGet: String { t("获取", "GET") }
    var actionResume: String { t("继续", "RESUME") }
    var actionInstall: String { t("安装", "INSTALL") }
    var actionReinstall: String { t("重装", "REINSTALL") }
    var actionUpdate: String { t("更新", "UPDATE") }
    var actionOpen: String { t("打开", "OPEN") }
    var actionVerifying: String { t("校验中", "VERIFY") }
    var actionInstalling: String { t("安装中", "INSTALLING") }
    var actionCancel: String { t("取消", "Cancel") }
    var actionPause: String { t("暂停", "Pause") }
    var actionDelete: String { t("删除", "Delete") }
    var actionShare: String { t("导出 / 共享", "Export / Share") }
    var actionCopy: String { t("复制", "Copy") }
    var actionCopied: String { t("已复制", "Copied") }
    var actionDone: String { t("完成", "Done") }
    var actionRefresh: String { t("刷新", "Refresh") }
    var actionAdd: String { t("添加", "Add") }
    var actionSeeAll: String { t("查看全部", "See All") }

    // MARK: - Discover
    var discoverTodaySubtitle: String { t("自托管精选 · 局域网直连", "Curated LAN Picks") }
    var discoverFeatured: String { t("编辑精选", "Featured") }
    var discoverRecentlyUpdated: String { t("最近更新", "Recently Updated") }
    var discoverEssentialShelf: String { t("开源示例架", "Open-Source & Demo Shelf") }
    var discoverDeveloperTools: String { t("效率与开发", "Productivity & Dev") }
    var discoverOfflineBanner: String {
        t(
            "当前展示内置离线示例目录。前往「软件源」连接您的局域网 UniShelf 服务器或 AltStore JSON 源。",
            "Showing bundled offline demo catalog. Open Sources to connect your LAN UniShelf server or AltStore JSON feed."
        )
    }
    var demoBadge: String { t("示例", "DEMO") }
    var appsCountSuffix: String { t("款应用", "apps") }
    var sourcesConnectedLabel: String { t("已启用源", "Active Sources") }
    var vaultPackagesLabel: String { t("本地安装包", "Local IPAs") }

    // MARK: - Categories
    var categoriesTitle: String { t("分类书架", "Categories") }
    var categoriesAll: String { t("全部应用", "All Apps") }
    var categoriesEmpty: String { t("该分类下暂无软件包", "No packages in this category") }

    // MARK: - Search
    var searchPrompt: String { t("搜索应用名称、Bundle ID、开发者或许可证…", "Search name, Bundle ID, developer, license…") }
    var searchRecent: String { t("最近搜索", "Recent Searches") }
    var searchClear: String { t("清除", "Clear") }
    var searchSuggestions: String { t("按分类浏览", "Browse by Category") }
    var searchNoResults: String { t("未找到匹配应用", "No Matching Apps") }
    var searchNoResultsHint: String {
        t("请尝试其他关键词，或在「软件源」中刷新目录。", "Try another keyword or refresh your sources.")
    }

    // MARK: - Detail
    var detailVersion: String { t("版本", "VERSION") }
    var detailSize: String { t("大小", "SIZE") }
    var detailMinOS: String { t("最低系统", "MIN OS") }
    var detailLicense: String { t("许可证", "LICENSE") }
    var detailIntegrity: String { t("校验", "CHECKSUM") }
    var detailVerified: String { t("已验证", "Verified") }
    var detailUnchecked: String { t("SHA-256", "SHA-256") }
    var detailWhatsNew: String { t("新功能与更新日志", "What's New") }
    var detailVersionHistory: String { t("版本历史", "Version History") }
    var detailPreview: String { t("预览截图", "Preview") }
    var detailDescription: String { t("应用简介", "About") }
    var detailInfo: String { t("软件包信息", "Package Information") }
    var detailBundleID: String { "Bundle ID" }
    var detailDeveloper: String { t("开发者", "Developer") }
    var detailSource: String { t("来源仓库", "Source") }
    var detailReleaseDate: String { t("发布日期", "Release Date") }
    var detailHomepage: String { t("项目主页", "Homepage") }
    var detailMore: String { t("展开", "More") }
    var detailLess: String { t("收起", "Less") }
    var detailSelectVersion: String { t("选择版本", "Select Version") }
    var detailSHA256Title: String { t("SHA-256 完整性校验", "SHA-256 Integrity Check") }
    var detailExpectedHash: String { t("目录声明摘要 (Expected)", "Catalog Digest (Expected)") }
    var detailActualHash: String { t("本地实测摘要 (Computed)", "Local File Digest (Computed)") }
    var detailHashMatched: String { t("摘要完全一致，软件包未被篡改。", "Digests match. Package integrity verified.") }
    var detailHashMismatch: String { t("警告：本地文件摘要与目录不一致！", "Warning: Local digest does not match catalog!") }
    var detailHashPending: String { t("下载 .ipa 后将自动使用 CryptoKit 计算 SHA-256。", "SHA-256 is computed automatically via CryptoKit after download.") }
    var detailInstallMethods: String { t("安装方式", "Install Options") }
    var detailInstallOTA: String { t("OTA 清单安装 (itms-services)", "OTA Manifest Install (itms-services)") }
    var detailInstallLocalServer: String { t("本机 loopback OTA 安装", "On-Device Loopback OTA Install") }
    var detailInstallEndpoint: String { t("推送至本地安装器服务", "Send to Local Installer Endpoint") }
    var detailExportIPA: String { t("通过「文件」导出 .ipa", "Export .ipa via Share Sheet") }
    var detailMarkInstalled: String { t("标记为已安装", "Mark as Installed") }
    var detailDemoNotice: String {
        t(
            "这是一个轻量示例占位包，用于测试 UniShelf 目录、Range 断点续传与 SHA-256 校验流程。",
            "This is a lightweight demo placeholder package for testing UniShelf catalog, Range resume, and SHA-256 verification."
        )
    }

    // MARK: - Updates
    var updatesTitle: String { t("可用更新", "Updates") }
    var updatesAllCurrent: String { t("所有已记录应用均为最新版本", "Everything is Up to Date") }
    var updatesAllCurrentHint: String {
        t(
            "已下载到本地包库或标记为已安装的应用若有新版本，会自动显示在此处。",
            "Apps saved in your local vault or marked installed will appear here when a newer version is published."
        )
    }
    var updatesTrackedSection: String { t("本地已记录版本", "Tracked Local Versions") }

    // MARK: - Downloads
    var downloadsTitle: String { t("下载与本地包库", "Downloads & Vault") }
    var downloadsActive: String { t("正在下载", "Active Downloads") }
    var downloadsVault: String { t("已下载 .ipa 包库", "Downloaded .ipa Vault") }
    var downloadsEmpty: String { t("暂无下载任务或本地安装包", "No Downloads or Local IPAs") }
    var downloadsEmptyHint: String {
        t(
            "在「探索」或「搜索」中点击任意应用的「获取」即可断点续传下载并自动校验 SHA-256。",
            "Tap GET on any app in Discover or Search to download with resume support and automatic SHA-256 verification."
        )
    }
    var downloadsStorageUsed: String { t("已占用本地空间", "Local Vault Storage") }
    var downloadsClearAll: String { t("清空包库", "Clear Vault") }
    var downloadsImportIPA: String { t("导入 .ipa", "Import .ipa") }
    var downloadsImportingIPA: String { t("正在导入并解析 .ipa…", "Importing & Parsing .ipa…") }
    var downloadsImportPromptTitle: String { t("已导入 .ipa 安装包", "IPA Package Imported") }
    var downloadsInstallNow: String { t("立即安装", "Install Now") }
    var downloadsLater: String { t("稍后", "Later") }
    var downloadsLocalImportBadge: String { t("本地导入", "Local Import") }
    var daemonSectionTitle: String { t("本地安装守护进程", "Local Installer Daemon") }
    var daemonOnline: String { t("在线", "Online") }
    var daemonOffline: String { t("未连接", "Offline") }
    var daemonBusy: String { t("忙碌", "Busy") }
    var daemonChecking: String { t("检测中…", "Checking…") }

    // MARK: - Sources
    var sourcesTitle: String { t("软件源管理", "Sources") }
    var sourcesAddTitle: String { t("添加自定义软件源", "Add Custom Source") }
    var sourcesURLPlaceholder: String { "http://192.168.1.10:8765/api/v1/catalog.json" }
    var sourcesQuickLAN: String { t("快速填入局域网 UniShelf 地址", "Quick LAN UniShelf Host") }
    var sourcesSupportsHint: String {
        t(
            "同时兼容 UniShelf v1 (/api/v1/catalog.json) 与标准 AltStore (/source.json) 格式。",
            "Supports both UniShelf v1 (/api/v1/catalog.json) and standard AltStore (/source.json) schemas."
        )
    }
    var sourcesRefreshAll: String { t("全部刷新", "Refresh All") }
    var sourcesBundledLabel: String { t("内置离线示例", "Bundled Offline Demo") }

    // MARK: - Settings
    var settingsTitle: String { t("设置", "Settings") }
    var settingsAppearance: String { t("语言与界面", "Language & Interface") }
    var settingsLanguage: String { t("界面语言", "Display Language") }
    var settingsInstaller: String { t("安装协调器", "Install Coordinator") }
    var settingsDefaultMethod: String { t("默认安装方式", "Default Install Method") }
    var settingsLocalEndpoint: String { t("本地安装器 Endpoint", "Local Installer Endpoint") }
    var settingsLocalOTAServer: String { t("本机 loopback OTA 服务", "On-Device OTA Server") }
    var settingsServerRunning: String { t("运行中", "Running") }
    var settingsServerStopped: String { t("未启动", "Stopped") }
    var settingsStorage: String { t("存储与缓存", "Storage & Cache") }
    var settingsAbout: String { t("关于 UniShelf", "About UniShelf") }
    var settingsVerifyHash: String { t("强制校验 SHA-256", "Enforce SHA-256 Check") }
    var settingsVerifyHashDesc: String {
        t(
            "下载完成后对比目录声明的 SHA-256，不匹配时阻止自动触发安装。",
            "Compare downloaded file digest against catalog SHA-256 and block automatic install on mismatch."
        )
    }
}
