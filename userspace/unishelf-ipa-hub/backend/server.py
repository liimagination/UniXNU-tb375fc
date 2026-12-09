#!/usr/bin/env python3
"""UniShelf — Lightweight Self-Hosted IPA Catalog & OTA Distribution Server.

Zero mandatory external dependencies (Python 3.9+ stdlib only).
Serves:
  - GET /api/v1/catalog.json               (UniShelf v1 catalog schema)
  - GET /source.json                       (AltStore-compatible source schema)
  - GET /packages/<filename>.ipa           (Streaming .ipa with HTTP Range & ETag)
  - GET /manifest/<bundleId>/<version>.plist (Apple OTA manifest.plist)
  - GET /assets/<path>                     (App icons & screenshots)
  - GET /health                            (Server status, package count, uptime)
"""
from __future__ import annotations

import argparse
import hashlib
import http
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import mimetypes
import os
from pathlib import Path
import plistlib
import re
import ssl
import sys
import time
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import quote, unquote, urlparse

SERVER_VERSION = "1.0.0"
CHUNK_SIZE = 64 * 1024
SAFE_BUNDLE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,199}$")
SAFE_VERSION_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$")

mimetypes.add_type("application/octet-stream", ".ipa")
mimetypes.add_type("image/svg+xml", ".svg")
mimetypes.add_type("image/webp", ".webp")
mimetypes.add_type("image/png", ".png")
mimetypes.add_type("application/x-plist", ".plist")


class ServerConfig:
    """Immutable runtime configuration for UniShelfServer."""

    def __init__(
        self,
        catalog_path: Path,
        packages_dir: Path,
        assets_dir: Path,
        base_url: Optional[str] = None,
        tls_enabled: bool = False,
        cors_enabled: bool = False,
        cors_origin: str = "*",
        quiet: bool = False,
    ) -> None:
        self.catalog_path = catalog_path.resolve()
        self.packages_dir = packages_dir.resolve()
        self.assets_dir = assets_dir.resolve()
        self.base_url = base_url.rstrip("/") if base_url else None
        self.tls_enabled = tls_enabled
        self.cors_enabled = cors_enabled
        self.cors_origin = cors_origin
        self.quiet = quiet
        self.started_at = time.monotonic()


def safe_resolve_under(root: Path, rel_path: str) -> Optional[Path]:
    """Resolve *rel_path* strictly inside *root*, blocking traversal & null bytes."""
    if "\x00" in rel_path or "\\" in rel_path:
        return None
    cleaned = rel_path.lstrip("/")
    if not cleaned:
        return None
    parts = cleaned.split("/")
    if any(part in ("", ".", "..") for part in parts):
        return None

    root_resolved = root.resolve()
    candidate = root_resolved.joinpath(*parts)
    try:
        resolved = candidate.resolve()
        resolved.relative_to(root_resolved)
    except (OSError, ValueError):
        return None
    return resolved


def parse_range_header(header_value: str, file_size: int) -> Tuple[Optional[Tuple[int, int]], bool]:
    """Parse a single HTTP byte Range header.

    Returns ((start, end), is_valid) where end is inclusive.
    If no Range header is present, callers should not call this function.
    """
    value = header_value.strip()
    if not value.startswith("bytes="):
        return None, False
    spec = value[len("bytes="):].strip()
    if "," in spec or "-" not in spec:
        # Multi-range not needed for .ipa resume; reject cleanly.
        return None, False
    if file_size <= 0:
        return None, False

    start_s, end_s = spec.split("-", 1)
    start_s = start_s.strip()
    end_s = end_s.strip()

    try:
        if start_s == "":
            # Suffix range: bytes=-N
            suffix_len = int(end_s)
            if suffix_len <= 0:
                return None, False
            if suffix_len >= file_size:
                return (0, file_size - 1), True
            return (file_size - suffix_len, file_size - 1), True

        start = int(start_s)
        if start < 0 or start >= file_size:
            return None, False

        if end_s == "":
            return (start, file_size - 1), True

        end = int(end_s)
        if end < start:
            return None, False
        if end >= file_size:
            end = file_size - 1
        return (start, end), True
    except ValueError:
        return None, False


def file_etag(path: Path, stat_result: os.stat_result) -> str:
    """Compute a fast weak-free strong ETag from path, size, and mtime_ns."""
    raw = f"{path.name}:{stat_result.st_size}:{stat_result.st_mtime_ns}".encode("utf-8")
    digest = hashlib.sha256(raw).hexdigest()[:24]
    return f'"{digest}"'


def resolve_url(raw_url: Optional[str], base_url: str) -> str:
    """Turn relative catalog paths into absolute URLs using *base_url*."""
    if not raw_url:
        return ""
    if raw_url.startswith(("http://", "https://", "itms-services://")):
        return raw_url
    if raw_url.startswith("/"):
        return f"{base_url}{raw_url}"
    return f"{base_url}/{raw_url}"


def load_catalog_raw(catalog_path: Path) -> Dict[str, Any]:
    """Read catalog JSON from disk (hot-reloaded on each request)."""
    if not catalog_path.is_file():
        return {
            "schemaVersion": 1,
            "sourceName": "UniShelf",
            "sourceSubtitle": "Self-Hosted IPA Hub",
            "identifier": "dev.unishelf.local",
            "featured": [],
            "categories": [],
            "apps": [],
        }
    with catalog_path.open("r", encoding="utf-8") as fh:
        data = json.load(fh)
    if not isinstance(data, dict):
        raise ValueError("catalog.json root must be a JSON object")
    return data


def hydrate_catalog(raw: Dict[str, Any], base_url: str) -> Dict[str, Any]:
    """Return a copy of the catalog with all relative URLs expanded."""
    catalog: Dict[str, Any] = {
        "schemaVersion": raw.get("schemaVersion", 1),
        "sourceName": raw.get("sourceName", "UniShelf"),
        "sourceSubtitle": raw.get("sourceSubtitle", "Self-Hosted IPA Hub"),
        "sourceDescription": raw.get(
            "sourceDescription",
            "Local/LAN self-hosted catalog for open-source, in-house, and self-signed iPadOS apps.",
        ),
        "identifier": raw.get("identifier", "dev.unishelf.local"),
        "sourceURL": f"{base_url}/api/v1/catalog.json",
        "altStoreSourceURL": f"{base_url}/source.json",
        "iconURL": resolve_url(raw.get("iconURL", "/assets/icons/unishelf.png"), base_url),
        "tintColor": raw.get("tintColor", "#4F46E5"),
        "featured": [],
        "categories": raw.get("categories", []),
        "apps": [],
    }

    for item in raw.get("featured", []):
        feat = dict(item)
        if "artworkURL" in feat:
            feat["artworkURL"] = resolve_url(feat.get("artworkURL"), base_url)
        catalog["featured"].append(feat)

    for app in raw.get("apps", []):
        entry = dict(app)
        bundle_id = str(entry.get("bundleIdentifier", ""))
        version = str(entry.get("version", "1.0.0"))
        entry["iconURL"] = resolve_url(entry.get("iconURL"), base_url)
        entry["screenshots"] = [
            resolve_url(s, base_url) for s in entry.get("screenshots", []) if s
        ]
        entry["downloadURL"] = resolve_url(entry.get("downloadURL"), base_url)
        manifest_path = entry.get("installManifestURL") or (
            f"/manifest/{quote(bundle_id, safe='')}/{quote(version, safe='')}.plist"
        )
        entry["installManifestURL"] = resolve_url(manifest_path, base_url)

        hydrated_versions: List[Dict[str, Any]] = []
        raw_versions = entry.get("versions") or []
        if not raw_versions:
            raw_versions = [
                {
                    "version": version,
                    "build": entry.get("build", "1"),
                    "date": entry.get("releaseDate", ""),
                    "localizedDescription": entry.get("releaseNotes", entry.get("localizedDescription", "")),
                    "sizeBytes": entry.get("sizeBytes", 0),
                    "sha256": entry.get("sha256", ""),
                    "minOSVersion": entry.get("minOSVersion", "16.0"),
                    "downloadURL": entry.get("downloadURL", ""),
                    "installManifestURL": manifest_path,
                }
            ]
        for ver in raw_versions:
            v_copy = dict(ver)
            v_str = str(v_copy.get("version", version))
            v_copy["downloadURL"] = resolve_url(v_copy.get("downloadURL"), base_url)
            v_manifest = v_copy.get("installManifestURL") or (
                f"/manifest/{quote(bundle_id, safe='')}/{quote(v_str, safe='')}.plist"
            )
            v_copy["installManifestURL"] = resolve_url(v_manifest, base_url)
            hydrated_versions.append(v_copy)
        entry["versions"] = hydrated_versions
        catalog["apps"].append(entry)

    return catalog


def build_altstore_source(catalog: Dict[str, Any], base_url: str) -> Dict[str, Any]:
    """Convert a hydrated UniShelf v1 catalog into AltStore-compatible source.json."""
    featured_ids = [
        item["bundleIdentifier"]
        for item in catalog.get("featured", [])
        if isinstance(item, dict) and item.get("bundleIdentifier")
    ]
    alt_apps: List[Dict[str, Any]] = []
    for app in catalog.get("apps", []):
        alt_versions = []
        for ver in app.get("versions", []):
            alt_versions.append(
                {
                    "version": ver.get("version", app.get("version", "1.0.0")),
                    "buildVersion": str(ver.get("build", app.get("build", "1"))),
                    "date": ver.get("date", app.get("releaseDate", "")),
                    "localizedDescription": ver.get("localizedDescription", ""),
                    "downloadURL": ver.get("downloadURL", app.get("downloadURL", "")),
                    "size": int(ver.get("sizeBytes", app.get("sizeBytes", 0))),
                    "minOSVersion": ver.get("minOSVersion", app.get("minOSVersion", "16.0")),
                    "sha256": ver.get("sha256", app.get("sha256", "")),
                }
            )
        alt_apps.append(
            {
                "name": app.get("name", ""),
                "bundleIdentifier": app.get("bundleIdentifier", ""),
                "developerName": app.get("developerName", ""),
                "subtitle": app.get("subtitle", ""),
                "localizedDescription": app.get("localizedDescription", ""),
                "iconURL": app.get("iconURL", ""),
                "tintColor": app.get("bannerColorHex", "#4F46E5"),
                "category": str(app.get("category", "other")).lower(),
                "screenshots": app.get("screenshots", []),
                "version": app.get("version", "1.0.0"),
                "versionDate": app.get("releaseDate", ""),
                "versionDescription": (
                    alt_versions[0]["localizedDescription"] if alt_versions else ""
                ),
                "downloadURL": app.get("downloadURL", ""),
                "size": int(app.get("sizeBytes", 0)),
                "versions": alt_versions,
                "appPermissions": {"entitlements": [], "privacy": {}},
            }
        )

    return {
        "name": catalog.get("sourceName", "UniShelf"),
        "subtitle": catalog.get("sourceSubtitle", "Self-Hosted IPA Hub"),
        "description": catalog.get("sourceDescription", ""),
        "identifier": catalog.get("identifier", "dev.unishelf.local"),
        "sourceURL": f"{base_url}/source.json",
        "iconURL": catalog.get("iconURL", ""),
        "tintColor": catalog.get("tintColor", "#4F46E5"),
        "featuredApps": featured_ids,
        "apps": alt_apps,
        "news": [],
    }


def build_ota_manifest(
    app: Dict[str, Any],
    version_entry: Dict[str, Any],
) -> bytes:
    """Build standard Apple OTA installation manifest.plist XML bytes."""
    assets: List[Dict[str, Any]] = [
        {
            "kind": "software-package",
            "url": version_entry.get("downloadURL") or app.get("downloadURL", ""),
        }
    ]
    icon_url = app.get("iconURL", "")
    if icon_url:
        assets.append(
            {
                "kind": "display-image",
                "needs-shine": False,
                "url": icon_url,
            }
        )
        assets.append(
            {
                "kind": "full-size-image",
                "needs-shine": False,
                "url": icon_url,
            }
        )

    metadata: Dict[str, Any] = {
        "bundle-identifier": app.get("bundleIdentifier", ""),
        "bundle-version": str(version_entry.get("version", app.get("version", "1.0.0"))),
        "kind": "software",
        "platform-identifier": "com.apple.platform.iphoneos",
        "title": app.get("name", app.get("bundleIdentifier", "App")),
    }
    subtitle = app.get("subtitle")
    if subtitle:
        metadata["subtitle"] = subtitle

    payload = {"items": [{"assets": assets, "metadata": metadata}]}
    return plistlib.dumps(payload, fmt=plistlib.FMT_XML, sort_keys=True)


def make_handler(config: ServerConfig):
    """Create a request handler class bound to *config*."""

    class UniShelfHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = f"UniShelf/{SERVER_VERSION}"

        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            if not config.quiet:
                super().log_message(format, *args)

        def _base_url(self) -> str:
            if config.base_url:
                return config.base_url
            scheme = "https" if config.tls_enabled else "http"
            host = self.headers.get("Host")
            if host:
                return f"{scheme}://{host}"
            sock_host, sock_port = self.server.server_address[:2]
            return f"{scheme}://{sock_host}:{sock_port}"

        def _send_common_headers(self, extra: Optional[Dict[str, str]] = None) -> None:
            self.send_header("X-Content-Type-Options", "nosniff")
            if config.cors_enabled:
                self.send_header("Access-Control-Allow-Origin", config.cors_origin)
                self.send_header("Access-Control-Allow-Methods", "GET, HEAD, OPTIONS")
                self.send_header("Access-Control-Allow-Headers", "Range, If-None-Match")
                self.send_header(
                    "Access-Control-Expose-Headers",
                    "Content-Length, Content-Range, Accept-Ranges, ETag",
                )
            if extra:
                for key, value in extra.items():
                    self.send_header(key, value)

        def _send_bytes(
            self,
            status: int,
            body: bytes,
            content_type: str,
            head_only: bool = False,
            extra_headers: Optional[Dict[str, str]] = None,
        ) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self._send_common_headers(extra_headers)
            self.end_headers()
            if not head_only and body:
                self.wfile.write(body)

        def _send_json(
            self, status: int, payload: Any, head_only: bool = False
        ) -> None:
            raw = json.dumps(payload, ensure_ascii=False, indent=2).encode("utf-8")
            self._send_bytes(
                status,
                raw,
                "application/json; charset=utf-8",
                head_only=head_only,
                extra_headers={"Cache-Control": "no-cache"},
            )

        def _send_error_json(self, status: int, message: str, head_only: bool = False) -> None:
            self._send_json(status, {"error": message, "status": status}, head_only=head_only)

        def do_OPTIONS(self) -> None:  # noqa: N802
            if config.cors_enabled:
                self.send_response(http.HTTPStatus.NO_CONTENT)
                self.send_header("Content-Length", "0")
                self._send_common_headers()
                self.end_headers()
            else:
                self._send_error_json(405, "Method not allowed")

        def do_HEAD(self) -> None:  # noqa: N802
            self._route(head_only=True)

        def do_GET(self) -> None:  # noqa: N802
            self._route(head_only=False)

        def _route(self, head_only: bool) -> None:
            parsed = urlparse(self.path)
            raw_path = parsed.path

            # Reject encoded traversal segments before unquoting as well.
            if "%2e%2e" in raw_path.lower() or "%2f.." in raw_path.lower() or "..%2f" in raw_path.lower():
                self._send_error_json(403, "Forbidden path", head_only=head_only)
                return

            path = unquote(raw_path)

            if path == "/" or path == "":
                self._handle_index(head_only=head_only)
                return

            if path == "/health":
                self._handle_health(head_only=head_only)
                return

            if path == "/api/v1/catalog.json":
                self._handle_catalog(head_only=head_only)
                return

            if path == "/source.json":
                self._handle_altstore_source(head_only=head_only)
                return

            if path.startswith("/packages/"):
                rel = path[len("/packages/"):]
                self._handle_package(rel, head_only=head_only)
                return

            if path.startswith("/assets/"):
                rel = path[len("/assets/"):]
                self._handle_asset(rel, head_only=head_only)
                return

            if path.startswith("/manifest/"):
                rel = path[len("/manifest/"):]
                self._handle_manifest(rel, head_only=head_only)
                return

            self._send_error_json(404, "Endpoint not found", head_only=head_only)

        def _handle_index(self, head_only: bool) -> None:
            base = self._base_url()
            self._send_json(
                200,
                {
                    "service": "UniShelf — Self-Hosted IPA Hub",
                    "version": SERVER_VERSION,
                    "endpoints": {
                        "health": f"{base}/health",
                        "catalog": f"{base}/api/v1/catalog.json",
                        "altStoreSource": f"{base}/source.json",
                        "packages": f"{base}/packages/<filename>.ipa",
                        "manifest": f"{base}/manifest/<bundleId>/<version>.plist",
                        "assets": f"{base}/assets/<path>",
                    },
                },
                head_only=head_only,
            )

        def _handle_health(self, head_only: bool) -> None:
            ipa_count = 0
            if config.packages_dir.is_dir():
                ipa_count = sum(
                    1
                    for p in config.packages_dir.iterdir()
                    if p.is_file() and p.suffix.lower() == ".ipa"
                )
            try:
                raw_catalog = load_catalog_raw(config.catalog_path)
                app_count = len(raw_catalog.get("apps", []))
            except Exception:
                app_count = 0

            self._send_json(
                200,
                {
                    "status": "ok",
                    "service": "UniShelf",
                    "version": SERVER_VERSION,
                    "packageCount": ipa_count,
                    "appCount": app_count,
                    "uptimeSeconds": round(time.monotonic() - config.started_at, 3),
                    "tlsEnabled": config.tls_enabled,
                    "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                },
                head_only=head_only,
            )

        def _handle_catalog(self, head_only: bool) -> None:
            try:
                raw = load_catalog_raw(config.catalog_path)
            except Exception as exc:
                self._send_error_json(500, f"Invalid catalog: {exc}", head_only=head_only)
                return
            hydrated = hydrate_catalog(raw, self._base_url())
            self._send_json(200, hydrated, head_only=head_only)

        def _handle_altstore_source(self, head_only: bool) -> None:
            try:
                raw = load_catalog_raw(config.catalog_path)
            except Exception as exc:
                self._send_error_json(500, f"Invalid catalog: {exc}", head_only=head_only)
                return
            base = self._base_url()
            hydrated = hydrate_catalog(raw, base)
            alt = build_altstore_source(hydrated, base)
            self._send_json(200, alt, head_only=head_only)

        def _handle_manifest(self, rel: str, head_only: bool) -> None:
            if not rel.endswith(".plist"):
                self._send_error_json(404, "Manifest must end with .plist", head_only=head_only)
                return
            trimmed = rel[:-len(".plist")]
            parts = trimmed.split("/")
            if len(parts) != 2:
                self._send_error_json(400, "Expected /manifest/<bundleId>/<version>.plist", head_only=head_only)
                return
            bundle_id, version = parts
            if not SAFE_BUNDLE_RE.match(bundle_id) or not SAFE_VERSION_RE.match(version):
                self._send_error_json(400, "Invalid bundleId or version format", head_only=head_only)
                return

            try:
                raw = load_catalog_raw(config.catalog_path)
            except Exception as exc:
                self._send_error_json(500, f"Invalid catalog: {exc}", head_only=head_only)
                return

            catalog = hydrate_catalog(raw, self._base_url())
            matched_app = next(
                (a for a in catalog.get("apps", []) if a.get("bundleIdentifier") == bundle_id),
                None,
            )
            if not matched_app:
                self._send_error_json(404, f"App not found: {bundle_id}", head_only=head_only)
                return

            matched_ver = next(
                (v for v in matched_app.get("versions", []) if str(v.get("version")) == version),
                None,
            )
            if not matched_ver and str(matched_app.get("version")) == version:
                matched_ver = matched_app
            if not matched_ver:
                self._send_error_json(
                    404,
                    f"Version {version} not found for {bundle_id}",
                    head_only=head_only,
                )
                return

            plist_bytes = build_ota_manifest(matched_app, matched_ver)
            self._send_bytes(
                200,
                plist_bytes,
                "application/xml; charset=utf-8",
                head_only=head_only,
                extra_headers={"Cache-Control": "no-cache"},
            )

        def _handle_package(self, rel: str, head_only: bool) -> None:
            target = safe_resolve_under(config.packages_dir, rel)
            if target is None:
                self._send_error_json(403, "Forbidden path", head_only=head_only)
                return
            if target.suffix.lower() != ".ipa":
                self._send_error_json(403, "Only .ipa files are served from /packages", head_only=head_only)
                return
            if not target.is_file():
                self._send_error_json(404, "Package not found", head_only=head_only)
                return
            self._stream_file(
                target,
                content_type="application/octet-stream",
                head_only=head_only,
                extra_headers={
                    "Content-Disposition": f'attachment; filename="{target.name}"',
                    "Cache-Control": "public, max-age=300",
                },
            )

        def _handle_asset(self, rel: str, head_only: bool) -> None:
            target = safe_resolve_under(config.assets_dir, rel)
            if target is None:
                self._send_error_json(403, "Forbidden path", head_only=head_only)
                return
            if not target.is_file():
                self._send_error_json(404, "Asset not found", head_only=head_only)
                return
            ctype, _ = mimetypes.guess_type(str(target))
            self._stream_file(
                target,
                content_type=ctype or "application/octet-stream",
                head_only=head_only,
                extra_headers={"Cache-Control": "public, max-age=3600"},
            )

        def _stream_file(
            self,
            target: Path,
            content_type: str,
            head_only: bool,
            extra_headers: Optional[Dict[str, str]] = None,
        ) -> None:
            st = target.stat()
            file_size = st.st_size
            etag = file_etag(target, st)

            if_none_match = self.headers.get("If-None-Match")
            if if_none_match and if_none_match.strip() == etag:
                self.send_response(304)
                self.send_header("ETag", etag)
                self.send_header("Content-Length", "0")
                self._send_common_headers(extra_headers)
                self.end_headers()
                return

            range_header = self.headers.get("Range")
            start = 0
            end = file_size - 1
            status = 200
            headers = dict(extra_headers or {})
            headers["Accept-Ranges"] = "bytes"
            headers["ETag"] = etag

            if range_header is not None:
                parsed_range, is_valid = parse_range_header(range_header, file_size)
                if not is_valid or parsed_range is None:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{file_size}")
                    self.send_header("Content-Length", "0")
                    self._send_common_headers({"Accept-Ranges": "bytes", "ETag": etag})
                    self.end_headers()
                    return
                start, end = parsed_range
                status = 206
                headers["Content-Range"] = f"bytes {start}-{end}/{file_size}"

            length = 0 if file_size == 0 else (end - start + 1)
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(length))
            self._send_common_headers(headers)
            self.end_headers()

            if head_only or length == 0:
                return

            with target.open("rb") as fh:
                fh.seek(start)
                remaining = length
                while remaining > 0:
                    chunk = fh.read(min(CHUNK_SIZE, remaining))
                    if not chunk:
                        break
                    try:
                        self.wfile.write(chunk)
                    except (BrokenPipeError, ConnectionResetError):
                        break
                    remaining -= len(chunk)

    return UniShelfHandler


def create_server(
    host: str,
    port: int,
    config: ServerConfig,
    tls_cert: Optional[Path] = None,
    tls_key: Optional[Path] = None,
) -> ThreadingHTTPServer:
    """Instantiate a configured ThreadingHTTPServer (with optional TLS)."""
    handler_cls = make_handler(config)
    httpd = ThreadingHTTPServer((host, port), handler_cls)
    httpd.daemon_threads = True

    if tls_cert or tls_key:
        if not (tls_cert and tls_key):
            httpd.server_close()
            raise ValueError("Both --tls-cert and --tls-key are required for HTTPS.")
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(certfile=str(tls_cert), keyfile=str(tls_key))
        httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
        config.tls_enabled = True

    return httpd


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(
        description="UniShelf — Self-Hosted IPA Catalog & OTA Server",
    )
    parser.add_argument("--host", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8765, help="Bind port (default: 8765)")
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
        help="Directory holding .ipa packages",
    )
    parser.add_argument(
        "--assets-dir",
        type=Path,
        default=here / "assets",
        help="Directory holding icon and screenshot assets",
    )
    parser.add_argument(
        "--base-url",
        default=None,
        help="Explicit public base URL (e.g. https://192.168.1.10:8765)",
    )
    parser.add_argument("--tls-cert", type=Path, default=None, help="PEM TLS certificate file")
    parser.add_argument("--tls-key", type=Path, default=None, help="PEM TLS private key file")
    parser.add_argument("--cors", action="store_true", help="Enable CORS response headers")
    parser.add_argument("--cors-origin", default="*", help="CORS Allow-Origin value (default: *)")
    parser.add_argument("--quiet", action="store_true", help="Suppress per-request access logs")
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    args.packages_dir.mkdir(parents=True, exist_ok=True)
    args.assets_dir.mkdir(parents=True, exist_ok=True)

    config = ServerConfig(
        catalog_path=args.catalog,
        packages_dir=args.packages_dir,
        assets_dir=args.assets_dir,
        base_url=args.base_url,
        tls_enabled=bool(args.tls_cert and args.tls_key),
        cors_enabled=args.cors,
        cors_origin=args.cors_origin,
        quiet=args.quiet,
    )
    httpd = create_server(
        args.host,
        args.port,
        config,
        tls_cert=args.tls_cert,
        tls_key=args.tls_key,
    )
    scheme = "https" if config.tls_enabled else "http"
    print(f"UniShelf Server v{SERVER_VERSION} listening on {scheme}://{args.host}:{args.port}")
    print(f"  Catalog : {config.catalog_path}")
    print(f"  Packages: {config.packages_dir}")
    print(f"  Assets  : {config.assets_dir}")
    if config.base_url:
        print(f"  Base URL: {config.base_url}")
    print(f"  Endpoints: /health  /api/v1/catalog.json  /source.json  /packages/  /manifest/  /assets/")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down UniShelf Server...")
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
