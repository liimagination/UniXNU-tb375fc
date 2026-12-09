#!/usr/bin/env python3
"""UniShelf IPA Ingestion CLI.

Inspects a local `.ipa` file (un-zips `Payload/*.app/Info.plist`), extracts bundle
metadata, computes SHA-256 and byte size, copies the `.ipa` into `packages/`, and
updates `data/catalog.json` while preserving multi-version history.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import sys
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import quote
import zipfile

MAX_INFO_PLIST_BYTES = 4 * 1024 * 1024
MAX_ICON_BYTES = 16 * 1024 * 1024
INFO_PLIST_RE = re.compile(r"^Payload/[^/]+\.app/Info\.plist$")
SANITIZE_RE = re.compile(r"[^A-Za-z0-9._-]+")


def sanitize_token(value: str) -> str:
    cleaned = SANITIZE_RE.sub("_", value.strip())
    return cleaned.strip("._") or "app"


def compute_sha256_and_size(path: Path) -> Tuple[str, int]:
    digest = hashlib.sha256()
    total = 0
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
            total += len(chunk)
    return digest.hexdigest(), total


def parse_version_key(version_str: str, build_str: str = "") -> Tuple[Tuple[int, str], ...]:
    """Produce a comparable tuple for semantic/dotted version strings."""
    tokens = re.split(r"[._+-]+", f"{version_str}.{build_str}" if build_str else version_str)
    result: List[Tuple[int, str]] = []
    for tok in tokens:
        if not tok:
            continue
        if tok.isdigit():
            result.append((1, f"{int(tok):012d}"))
        else:
            result.append((0, tok.lower()))
    return tuple(result)


def inspect_ipa(ipa_path: Path) -> Dict[str, Any]:
    """Read Payload/*.app/Info.plist from an .ipa archive safely in memory."""
    if not ipa_path.is_file():
        raise FileNotFoundError(f"IPA file not found: {ipa_path}")

    with zipfile.ZipFile(ipa_path, "r") as zf:
        candidates = [
            info
            for info in zf.infolist()
            if INFO_PLIST_RE.match(info.filename) and not info.is_dir()
        ]
        if not candidates:
            raise ValueError(f"No Payload/*.app/Info.plist found inside {ipa_path.name}")
        # Prefer the shortest path (top-level .app bundle).
        plist_info = sorted(candidates, key=lambda i: (len(i.filename), i.filename))[0]
        if plist_info.file_size > MAX_INFO_PLIST_BYTES:
            raise ValueError(f"Info.plist exceeds maximum safe size ({plist_info.file_size} bytes)")
        plist_bytes = zf.read(plist_info.filename)

    plist = plistlib.loads(plist_bytes)
    if not isinstance(plist, dict):
        raise ValueError("Info.plist root must be a dictionary")

    bundle_id = str(plist.get("CFBundleIdentifier") or "").strip()
    if not bundle_id:
        raise ValueError("Info.plist is missing CFBundleIdentifier")

    display_name = str(
        plist.get("CFBundleDisplayName")
        or plist.get("CFBundleName")
        or plist.get("CFBundleExecutable")
        or bundle_id
    ).strip()
    short_version = str(
        plist.get("CFBundleShortVersionString")
        or plist.get("CFBundleVersion")
        or "1.0.0"
    ).strip()
    build_version = str(plist.get("CFBundleVersion") or short_version).strip()
    min_os = str(plist.get("MinimumOSVersion") or "16.0").strip()

    sha256, size_bytes = compute_sha256_and_size(ipa_path)
    app_folder = plist_info.filename.rsplit("/", 1)[0]

    return {
        "bundleIdentifier": bundle_id,
        "name": display_name,
        "version": short_version,
        "build": build_version,
        "minOSVersion": min_os,
        "sha256": sha256,
        "sizeBytes": size_bytes,
        "appFolder": app_folder,
    }


def try_extract_icon(ipa_path: Path, app_folder: str, dest_path: Path) -> bool:
    """Extract the largest standard PNG app icon from Payload/*.app if un-optimized."""
    prefix = f"{app_folder}/"
    with zipfile.ZipFile(ipa_path, "r") as zf:
        icon_candidates = [
            info
            for info in zf.infolist()
            if info.filename.startswith(prefix)
            and "/" not in info.filename[len(prefix):]
            and info.filename.lower().endswith(".png")
            and "icon" in info.filename[len(prefix):].lower()
            and 0 < info.file_size <= MAX_ICON_BYTES
        ]
        if not icon_candidates:
            return False
        best = max(icon_candidates, key=lambda i: i.file_size)
        data = zf.read(best.filename)
        # Skip Apple CgBI proprietary pre-multiplied PNGs unless valid standard PNG.
        if not data.startswith(b"\x89PNG\r\n\x1a\n") or b"CgBI" in data[:32]:
            return False
        dest_path.parent.mkdir(parents=True, exist_ok=True)
        dest_path.write_bytes(data)
        return True


def default_catalog() -> Dict[str, Any]:
    return {
        "schemaVersion": 1,
        "sourceName": "UniShelf",
        "sourceSubtitle": "Self-Hosted IPA Hub",
        "sourceDescription": "Local/LAN self-hosted catalog for open-source, in-house, and self-signed iPadOS apps.",
        "identifier": "dev.unishelf.local",
        "iconURL": "/assets/icons/unishelf.png",
        "tintColor": "#4F46E5",
        "featured": [],
        "categories": [
            {"id": "productivity", "name": "效率工具", "englishName": "Productivity", "symbol": "doc.text.fill", "colorHex": "#4F46E5"},
            {"id": "developer", "name": "开发工具", "englishName": "Developer", "symbol": "terminal.fill", "colorHex": "#0D9488"},
            {"id": "graphics", "name": "图形设计", "englishName": "Graphics & Design", "symbol": "paintbrush.pointed.fill", "colorHex": "#7C3AED"},
            {"id": "utilities", "name": "实用工具", "englishName": "Utilities", "symbol": "wrench.and.screwdriver.fill", "colorHex": "#0284C7"},
        ],
        "apps": [],
    }


def ingest_ipa(
    ipa_path: Path,
    catalog_path: Path,
    packages_dir: Path,
    assets_dir: Optional[Path] = None,
    *,
    category: Optional[str] = None,
    developer: Optional[str] = None,
    subtitle: Optional[str] = None,
    description: Optional[str] = None,
    release_notes: Optional[str] = None,
    license_name: Optional[str] = None,
    homepage_url: Optional[str] = None,
    banner_color: Optional[str] = None,
    banner_accent: Optional[str] = None,
    icon_url: Optional[str] = None,
    featured: bool = False,
    extract_icon: bool = False,
    release_date: Optional[str] = None,
    filename_override: Optional[str] = None,
    is_demo: bool = False,
    dry_run: bool = False,
) -> Dict[str, Any]:
    """Ingest *ipa_path* into *packages_dir* and update *catalog_path*."""
    meta = inspect_ipa(ipa_path)
    bundle_id = meta["bundleIdentifier"]
    version = meta["version"]
    build = meta["build"]
    now_iso = release_date or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    if filename_override:
        target_name = sanitize_token(Path(filename_override).stem) + ".ipa"
    else:
        target_name = f"{sanitize_token(bundle_id)}-{sanitize_token(version)}.ipa"

    dest_ipa = packages_dir / target_name
    download_rel = f"/packages/{quote(target_name, safe='')}"
    manifest_rel = f"/manifest/{quote(bundle_id, safe='')}/{quote(version, safe='')}.plist"

    extracted_icon_rel: Optional[str] = None
    if extract_icon and assets_dir is not None and not dry_run:
        icon_file = assets_dir / "icons" / f"{sanitize_token(bundle_id)}.png"
        if try_extract_icon(ipa_path, meta["appFolder"], icon_file):
            extracted_icon_rel = f"/assets/icons/{quote(icon_file.name, safe='')}"

    if catalog_path.is_file():
        with catalog_path.open("r", encoding="utf-8") as fh:
            catalog = json.load(fh)
    else:
        catalog = default_catalog()

    apps: List[Dict[str, Any]] = catalog.setdefault("apps", [])
    existing = next((a for a in apps if a.get("bundleIdentifier") == bundle_id), None)

    version_record: Dict[str, Any] = {
        "version": version,
        "build": build,
        "date": now_iso,
        "localizedDescription": release_notes or f"Version {version} (build {build}).",
        "sizeBytes": meta["sizeBytes"],
        "sha256": meta["sha256"],
        "minOSVersion": meta["minOSVersion"],
        "downloadURL": download_rel,
        "installManifestURL": manifest_rel,
    }

    if existing is None:
        app_entry: Dict[str, Any] = {
            "bundleIdentifier": bundle_id,
            "name": meta["name"],
            "subtitle": subtitle or "Self-hosted iPadOS application",
            "developerName": developer or "Independent Developer",
            "category": (category or "utilities").lower(),
            "version": version,
            "build": build,
            "releaseDate": now_iso,
            "sizeBytes": meta["sizeBytes"],
            "sha256": meta["sha256"],
            "minOSVersion": meta["minOSVersion"],
            "iconURL": icon_url or extracted_icon_rel or "/assets/icons/unishelf.png",
            "bannerColorHex": banner_color or "#4F46E5",
            "bannerAccentHex": banner_accent or "#0D9488",
            "screenshots": [],
            "localizedDescription": description or f"{meta['name']} packaged for local UniShelf distribution.",
            "versions": [version_record],
            "downloadURL": download_rel,
            "installManifestURL": manifest_rel,
            "license": license_name or "Custom / Self-Hosted",
            "homepageURL": homepage_url or "",
            "isDemo": is_demo,
        }
        apps.append(app_entry)
    else:
        app_entry = existing
        app_entry["name"] = meta["name"]
        if subtitle is not None:
            app_entry["subtitle"] = subtitle
        if developer is not None:
            app_entry["developerName"] = developer
        if category is not None:
            app_entry["category"] = category.lower()
        if description is not None:
            app_entry["localizedDescription"] = description
        if license_name is not None:
            app_entry["license"] = license_name
        if homepage_url is not None:
            app_entry["homepageURL"] = homepage_url
        if banner_color is not None:
            app_entry["bannerColorHex"] = banner_color
        if banner_accent is not None:
            app_entry["bannerAccentHex"] = banner_accent
        if icon_url is not None:
            app_entry["iconURL"] = icon_url
        elif extracted_icon_rel is not None:
            app_entry["iconURL"] = extracted_icon_rel

        versions: List[Dict[str, Any]] = list(app_entry.get("versions") or [])
        replaced = False
        for idx, existing_ver in enumerate(versions):
            if str(existing_ver.get("version")) == version:
                versions[idx] = version_record
                replaced = True
                break
        if not replaced:
            versions.append(version_record)

        versions.sort(
            key=lambda v: (
                parse_version_key(str(v.get("version", "0")), str(v.get("build", "0"))),
                str(v.get("date", "")),
            ),
            reverse=True,
        )
        app_entry["versions"] = versions
        latest = versions[0]
        app_entry["version"] = latest["version"]
        app_entry["build"] = latest["build"]
        app_entry["releaseDate"] = latest["date"]
        app_entry["sizeBytes"] = latest["sizeBytes"]
        app_entry["sha256"] = latest["sha256"]
        app_entry["minOSVersion"] = latest["minOSVersion"]
        app_entry["downloadURL"] = latest["downloadURL"]
        app_entry["installManifestURL"] = latest["installManifestURL"]

    if featured:
        featured_list: List[Dict[str, Any]] = catalog.setdefault("featured", [])
        if not any(f.get("bundleIdentifier") == bundle_id for f in featured_list):
            featured_list.insert(
                0,
                {
                    "id": f"feat-{sanitize_token(bundle_id)}",
                    "bundleIdentifier": bundle_id,
                    "eyebrow": "精选推荐 · FEATURED",
                    "headline": app_entry["name"],
                    "tagline": app_entry["subtitle"],
                    "gradientStartHex": app_entry.get("bannerColorHex", "#4F46E5"),
                    "gradientEndHex": app_entry.get("bannerAccentHex", "#0D9488"),
                },
            )

    if not dry_run:
        packages_dir.mkdir(parents=True, exist_ok=True)
        if ipa_path.resolve() != dest_ipa.resolve():
            shutil.copy2(ipa_path, dest_ipa)
        catalog_path.parent.mkdir(parents=True, exist_ok=True)
        tmp_path = catalog_path.with_suffix(".json.tmp")
        tmp_path.write_text(
            json.dumps(catalog, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
        tmp_path.replace(catalog_path)

    return {
        "bundleIdentifier": bundle_id,
        "name": app_entry["name"],
        "version": version,
        "build": build,
        "minOSVersion": meta["minOSVersion"],
        "sizeBytes": meta["sizeBytes"],
        "sha256": meta["sha256"],
        "packagePath": str(dest_ipa),
        "totalVersions": len(app_entry["versions"]),
        "latestVersion": app_entry["version"],
        "dryRun": dry_run,
    }


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(
        description="Inspect a local .ipa file and ingest it into UniShelf's catalog.json",
    )
    parser.add_argument("ipa", type=Path, help="Path to local .ipa file")
    parser.add_argument(
        "--catalog",
        type=Path,
        default=here / "data" / "catalog.json",
        help="Path to catalog.json",
    )
    parser.add_argument(
        "--packages-dir",
        type=Path,
        default=here / "packages",
        help="Destination directory for .ipa packages",
    )
    parser.add_argument(
        "--assets-dir",
        type=Path,
        default=here / "assets",
        help="Assets directory (used with --extract-icon)",
    )
    parser.add_argument("--category", default=None, help="Category ID (e.g. productivity, developer, graphics, utilities)")
    parser.add_argument("--developer", default=None, help="Developer or organization name")
    parser.add_argument("--subtitle", default=None, help="Short one-line subtitle")
    parser.add_argument("--description", default=None, help="Full localized description")
    parser.add_argument("--release-notes", default=None, help="Release notes for this version")
    parser.add_argument("--license", dest="license_name", default=None, help="License identifier (e.g. MIT, Apache-2.0)")
    parser.add_argument("--homepage", default=None, help="Project homepage URL")
    parser.add_argument("--banner-color", default=None, help="Primary card hex color (e.g. #4F46E5)")
    parser.add_argument("--banner-accent", default=None, help="Secondary card hex color (e.g. #0D9488)")
    parser.add_argument("--icon-url", default=None, help="Relative or absolute icon URL")
    parser.add_argument("--featured", action="store_true", help="Add app to featured hero carousel")
    parser.add_argument("--extract-icon", action="store_true", help="Extract standard PNG icon from .ipa if present")
    parser.add_argument("--release-date", default=None, help="Override ISO-8601 release date")
    parser.add_argument("--filename", default=None, help="Override destination .ipa filename")
    parser.add_argument("--demo", action="store_true", help="Mark entry as demo package")
    parser.add_argument("--dry-run", action="store_true", help="Inspect only without writing files")
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    summary = ingest_ipa(
        args.ipa,
        args.catalog,
        args.packages_dir,
        assets_dir=args.assets_dir,
        category=args.category,
        developer=args.developer,
        subtitle=args.subtitle,
        description=args.description,
        release_notes=args.release_notes,
        license_name=args.license_name,
        homepage_url=args.homepage,
        banner_color=args.banner_color,
        banner_accent=args.banner_accent,
        icon_url=args.icon_url,
        featured=args.featured,
        extract_icon=args.extract_icon,
        release_date=args.release_date,
        filename_override=args.filename,
        is_demo=args.demo,
        dry_run=args.dry_run,
    )
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
