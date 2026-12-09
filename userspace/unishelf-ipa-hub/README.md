# UniShelf — Self-Hosted IPA Hub

**UniShelf** is a 100% original, standalone iPadOS SwiftUI **local/LAN self-hosted IPA catalog & installer** paired with a zero-dependency Python 3 backend. It is designed strictly for distributing and managing **your own open-source, in-house, enterprise, and self-signed `.ipa` packages**.

- Distinct indigo/teal brand identity (`dev.unishelf.hub`) with geometric shelf-and-cubes emblem.
- Zero Apple ID login screens, zero external accounts, zero proprietary assets, zero third-party Python dependencies.
- Bilingual **Simplified Chinese (default)** and **English** interface with in-app switching.
- Native iPadOS `sidebarAdaptable` `TabView` (floating pill tab bar + collapsible sidebar), editorial gradient hero cards, horizontal shelves, category browser, live search, updates tracker, resumable downloads with `CryptoKit` SHA-256 verification, local `.ipa` vault, on-device `Network.framework` (`NWListener`) loopback OTA server, and dual-schema custom sources (**UniShelf v1** + **AltStore `source.json`**).

---

## Directory Layout

```text
unishelf-ipa-hub/
├── README.md
├── backend/
│   ├── server.py                # Self-hosted HTTP/HTTPS server (Python stdlib only)
│   ├── ingest_ipa.py            # CLI tool to inspect & ingest local .ipa files
│   ├── generate_demo_assets.py  # Pure-stdlib PNG/SVG icon, screenshot & demo .ipa generator
│   ├── data/catalog.json        # Sample catalog (4 clearly labeled demo entries)
│   ├── packages/                # .ipa files served at /packages/<file>.ipa
│   ├── assets/                  # Icons and screenshots served at /assets/<path>
│   └── tests/test_backend.py    # Automated unit & integration tests
└── ios-app/
    ├── project.yml              # XcodeGen spec (optional)
    ├── build_ipa.py             # Direct xcrun swiftc + 4K ad-hoc codesign + .ipa packager
    ├── Info.plist
    ├── Entitlements.plist
    ├── Resources/Assets.xcassets/
    └── Sources/                 # Modular MVVM SwiftUI app sources
```

---

## 1. Run the Self-Hosted Backend

Requires **Python 3.9+** (zero external packages).

```bash
cd /Users/imagination/Documents/Unixnu/unishelf-ipa-hub

# Optional: regenerate demo PNG/SVG icons, screenshots, and placeholder demo .ipa files
python3 backend/generate_demo_assets.py

# Start HTTP server on port 8765 (LAN-accessible)
python3 backend/server.py --host 0.0.0.0 --port 8765 --cors
```

### Optional HTTPS (TLS) for OTA `itms-services://`

Standard iPadOS OTA installation expects an HTTPS endpoint with a certificate trusted by the device:

```bash
python3 backend/server.py \
  --host 0.0.0.0 \
  --port 8765 \
  --base-url https://192.168.1.10:8765 \
  --tls-cert /path/to/server.crt \
  --tls-key /path/to/server.key
```

### Backend Endpoints

| Endpoint | Description |
| --- | --- |
| `GET /health` | JSON health check (`status`, `version`, `packageCount`, `appCount`, `uptimeSeconds`, `tlsEnabled`) |
| `GET /api/v1/catalog.json` | Canonical UniShelf v1 catalog JSON (auto-expands relative URLs from `--base-url` or `Host`) |
| `GET /source.json` | AltStore-compatible source JSON view of the same catalog |
| `GET /packages/<filename>.ipa` | Streaming `.ipa` download with `HEAD`, `ETag`/`304`, and HTTP `Range` (`206`/`416`) |
| `GET /manifest/<bundleId>/<version>.plist` | Dynamically generated Apple OTA `manifest.plist` XML |
| `GET /assets/<path>` | App icons & screenshots with caching headers and strict traversal protection |

---

## 2. Ingest Your Own `.ipa` Packages

`ingest_ipa.py` safely reads `Payload/*.app/Info.plist` in memory, extracts bundle metadata, computes SHA-256 and file size, copies the `.ipa` into `backend/packages/`, and updates `backend/data/catalog.json` while keeping full **multi-version history** sorted newest-first:

```bash
python3 backend/ingest_ipa.py /path/to/MyOpenApp.ipa \
  --category utilities \
  --developer "Your Name" \
  --subtitle "Fast offline LAN utility" \
  --description "Long description shown on the UniShelf app detail page." \
  --release-notes "Initial self-hosted release." \
  --license "MIT" \
  --homepage "https://example.org/myopenapp" \
  --banner-color "#4F46E5" \
  --banner-accent "#0D9488" \
  --extract-icon \
  --featured
```

Use `--dry-run` to inspect an `.ipa` without modifying `catalog.json` or copying files. `server.py` hot-reloads `catalog.json` on every request.

---

## 3. Run Backend Tests

```bash
python3 backend/tests/test_backend.py
```

Covers `/health`, `/api/v1/catalog.json`, `/source.json`, `/manifest/<bundleId>/<version>.plist`, `HEAD` / `ETag` (`304`) / `Range` (`206` & `416`), path traversal & symlink escape rejection, non-`.ipa` rejection, multi-version `ingest_ipa.py` ingestion, and demo catalog SHA-256 integrity.

---

## 4. Build `UniShelf.ipa`

Build directly with Xcode's `iPhoneOS` SDK (`swiftc` + `actool` + ad-hoc **4K page-size** `codesign --pagesize 4096`):

```bash
python3 ios-app/build_ipa.py --arch arm64e --min-ios 18.0
```

Outputs:
- `ios-app/build/UniShelf.app`
- `ios-app/build/UniShelf.ipa`
- `ios-app/build/build.json` (Mach-O size, IPA size, SHA-256, `CDHash`, verified page size)

If you have `xcodegen` installed and prefer opening an Xcode project:

```bash
cd ios-app && xcodegen generate
```

---

## 5. Installation Options on iPadOS

Inside **UniShelf → Settings (设置)** or the **Install Options (安装方式)** menu on any app detail page, you can select:

1. **OTA Manifest Install (`itms-services://`)** — Opens `itms-services://?action=download-manifest&url=<manifest.plist>` pointing at your self-hosted UniShelf server.
2. **On-Device Loopback OTA (`LocalOTAServer`)** — Starts a `Network.framework` `NWListener` on `127.0.0.1` serving the locally downloaded & SHA-256-verified `.ipa` (with `Range` support) and its `manifest.plist`.
3. **Local Installer Endpoint (`POST JSON`)** — Sends a JSON webhook (`bundleIdentifier`, `name`, `version`, `downloadURL`, `localPath`, `sha256`, `loopbackPackageURL`, `loopbackManifestURL`) to a user-configured local HTTP endpoint (default `http://127.0.0.1:8766/install`) for devices running a companion on-device installer service such as a TB375FC local installer adapter.
4. **Export / Share `.ipa`** — Opens the standard iPadOS Share Sheet to save to **Files** or share with another signing/install tool.

> **TB375FC Note:** `build_ipa.py` signs `UniShelf.app` with `--pagesize 4096` matching the 4K-page convention documented for TB375FC brings-ups. `UniShelf.ipa` can be hosted directly via `backend/server.py` (port `8765`) or handed to your device's existing local package installer.

---

## 6. JSON Catalog Schema (`UniShelf v1`)

```json
{
  "schemaVersion": 1,
  "sourceName": "UniShelf",
  "sourceSubtitle": "Self-Hosted IPA Hub",
  "identifier": "dev.unishelf.local",
  "iconURL": "/assets/icons/unishelf.png",
  "tintColor": "#4F46E5",
  "featured": [
    {
      "id": "feat-notecraft",
      "bundleIdentifier": "org.unishelf.demo.notecraft",
      "eyebrow": "编辑精选 · DEMO",
      "headline": "NoteCraft 2.4",
      "tagline": "Short summary shown on hero card.",
      "gradientStartHex": "#312E81",
      "gradientEndHex": "#0D9488"
    }
  ],
  "categories": [
    {
      "id": "productivity",
      "name": "效率工具",
      "englishName": "Productivity",
      "symbol": "doc.text.fill",
      "colorHex": "#4F46E5"
    }
  ],
  "apps": [
    {
      "bundleIdentifier": "org.unishelf.demo.notecraft",
      "name": "NoteCraft",
      "subtitle": "One-line tagline",
      "developerName": "UniShelf Open Demo",
      "category": "productivity",
      "version": "2.4.1",
      "build": "241",
      "releaseDate": "2026-11-28T09:30:00Z",
      "sizeBytes": 1234,
      "sha256": "<64-char-hex>",
      "minOSVersion": "16.0",
      "iconURL": "/assets/icons/notecraft.png",
      "bannerColorHex": "#4F46E5",
      "bannerAccentHex": "#0D9488",
      "screenshots": ["/assets/screenshots/notecraft-1.png"],
      "localizedDescription": "Full description...",
      "versions": [
        {
          "version": "2.4.1",
          "build": "241",
          "date": "2026-11-28T09:30:00Z",
          "localizedDescription": "Changelog for 2.4.1",
          "sizeBytes": 1234,
          "sha256": "<64-char-hex>",
          "minOSVersion": "16.0",
          "downloadURL": "/packages/org.unishelf.demo.notecraft-2.4.1.ipa",
          "installManifestURL": "/manifest/org.unishelf.demo.notecraft/2.4.1.plist"
        }
      ],
      "downloadURL": "/packages/org.unishelf.demo.notecraft-2.4.1.ipa",
      "installManifestURL": "/manifest/org.unishelf.demo.notecraft/2.4.1.plist",
      "license": "MIT",
      "homepageURL": "https://example.org/unishelf-demos/notecraft",
      "isDemo": true
    }
  ]
}
```

The iOS client's **Sources (软件源)** screen also natively decodes standard AltStore `source.json` feeds (`name`, `apps[]`, `versions[]`, string or `{ "imageURL": "..." }` screenshots).
