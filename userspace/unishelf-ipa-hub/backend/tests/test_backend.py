#!/usr/bin/env python3
"""Automated unit & integration tests for UniShelf backend and ingest_ipa CLI."""
from __future__ import annotations

import hashlib
import http.client
import json
from pathlib import Path
import plistlib
import shutil
import sys
import tempfile
import threading
import unittest
import zipfile

BACKEND_DIR = Path(__file__).resolve().parent.parent
if str(BACKEND_DIR) not in sys.path:
    sys.path.insert(0, str(BACKEND_DIR))

import ingest_ipa  # noqa: E402
import server  # noqa: E402


def make_synthetic_ipa(
    dest: Path,
    bundle_id: str,
    name: str,
    version: str,
    build: str,
    min_os: str = "17.0",
    payload_bytes: bytes = b"UNISHELF_PAYLOAD_DATA" * 64,
) -> Path:
    info = plistlib.dumps(
        {
            "CFBundleIdentifier": bundle_id,
            "CFBundleDisplayName": name,
            "CFBundleName": name,
            "CFBundleExecutable": "SampleBin",
            "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": version,
            "CFBundleVersion": build,
            "MinimumOSVersion": min_os,
        },
        fmt=plistlib.FMT_XML,
    )
    with zipfile.ZipFile(dest, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr("Payload/SampleApp.app/Info.plist", info)
        zf.writestr("Payload/SampleApp.app/data.bin", payload_bytes)
    return dest


class UniShelfBackendTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="unishelf_test_"))
        self.packages_dir = self.tmp / "packages"
        self.assets_dir = self.tmp / "assets"
        self.data_dir = self.tmp / "data"
        self.packages_dir.mkdir()
        (self.assets_dir / "icons").mkdir(parents=True)
        self.data_dir.mkdir()
        self.catalog_path = self.data_dir / "catalog.json"

        # Seed a secret file outside packages/assets to verify traversal blocking.
        self.secret_file = self.tmp / "secret.ipa"
        self.secret_file.write_bytes(b"TOP_SECRET_OUTSIDE_ROOT")

        # Seed a tiny icon asset.
        (self.assets_dir / "icons" / "test.png").write_bytes(b"\x89PNG\r\n\x1a\nFAKEPNG")

        # Ingest v1.0.0 of a synthetic app.
        self.ipa_v1 = make_synthetic_ipa(
            self.tmp / "src-v1.ipa",
            bundle_id="org.example.synth",
            name="SynthTool",
            version="1.0.0",
            build="100",
            min_os="16.0",
            payload_bytes=bytes(range(256)) * 8,
        )
        ingest_ipa.ingest_ipa(
            self.ipa_v1,
            self.catalog_path,
            self.packages_dir,
            category="developer",
            developer="Example Labs",
            subtitle="Synthetic CLI test app",
            description="Used to verify UniShelf backend endpoints.",
            release_notes="Initial v1.0.0 build.",
            license_name="MIT",
            homepage_url="https://example.org/synthtool",
            icon_url="/assets/icons/test.png",
            featured=True,
        )

        self.config = server.ServerConfig(
            catalog_path=self.catalog_path,
            packages_dir=self.packages_dir,
            assets_dir=self.assets_dir,
            cors_enabled=True,
            quiet=True,
        )
        self.httpd = server.create_server("127.0.0.1", 0, self.config)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=2)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def request(
        self, method: str, path: str, headers: dict | None = None
    ) -> tuple[int, dict[str, str], bytes]:
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        try:
            conn.request(method, path, headers=headers or {})
            resp = conn.getresponse()
            body = resp.read()
            resp_headers = {k.lower(): v for k, v in resp.getheaders()}
            return resp.status, resp_headers, body
        finally:
            conn.close()

    def test_health_endpoint(self) -> None:
        status, headers, body = self.request("GET", "/health")
        self.assertEqual(status, 200)
        self.assertIn("application/json", headers["content-type"])
        self.assertEqual(headers.get("access-control-allow-origin"), "*")
        data = json.loads(body.decode("utf-8"))
        self.assertEqual(data["status"], "ok")
        self.assertEqual(data["service"], "UniShelf")
        self.assertEqual(data["version"], server.SERVER_VERSION)
        self.assertEqual(data["packageCount"], 1)
        self.assertEqual(data["appCount"], 1)
        self.assertGreaterEqual(data["uptimeSeconds"], 0.0)

    def test_catalog_v1_schema_and_urls(self) -> None:
        status, _, body = self.request("GET", "/api/v1/catalog.json")
        self.assertEqual(status, 200)
        data = json.loads(body.decode("utf-8"))
        self.assertEqual(data["sourceName"], "UniShelf")
        self.assertEqual(len(data["featured"]), 1)
        self.assertEqual(len(data["apps"]), 1)
        app = data["apps"][0]
        self.assertEqual(app["bundleIdentifier"], "org.example.synth")
        self.assertEqual(app["name"], "SynthTool")
        self.assertEqual(app["version"], "1.0.0")
        self.assertEqual(app["build"], "100")
        self.assertEqual(app["license"], "MIT")
        expected_base = f"http://127.0.0.1:{self.port}"
        self.assertTrue(app["downloadURL"].startswith(f"{expected_base}/packages/"))
        self.assertEqual(
            app["installManifestURL"],
            f"{expected_base}/manifest/org.example.synth/1.0.0.plist",
        )
        self.assertEqual(
            app["sha256"],
            hashlib.sha256(self.ipa_v1.read_bytes()).hexdigest(),
        )
        self.assertEqual(app["sizeBytes"], self.ipa_v1.stat().st_size)

    def test_altstore_source_json(self) -> None:
        status, _, body = self.request("GET", "/source.json")
        self.assertEqual(status, 200)
        data = json.loads(body.decode("utf-8"))
        self.assertEqual(data["name"], "UniShelf")
        self.assertIn("org.example.synth", data["featuredApps"])
        self.assertEqual(len(data["apps"]), 1)
        alt_app = data["apps"][0]
        self.assertEqual(alt_app["bundleIdentifier"], "org.example.synth")
        self.assertEqual(alt_app["size"], self.ipa_v1.stat().st_size)
        self.assertEqual(len(alt_app["versions"]), 1)
        self.assertEqual(alt_app["versions"][0]["version"], "1.0.0")

    def test_ota_manifest_plist(self) -> None:
        status, headers, body = self.request(
            "GET", "/manifest/org.example.synth/1.0.0.plist"
        )
        self.assertEqual(status, 200)
        self.assertIn("xml", headers["content-type"])
        parsed = plistlib.loads(body)
        items = parsed["items"]
        self.assertEqual(len(items), 1)
        assets = {a["kind"]: a for a in items[0]["assets"]}
        self.assertIn("software-package", assets)
        self.assertIn("display-image", assets)
        self.assertTrue(
            assets["software-package"]["url"].endswith("/packages/org.example.synth-1.0.0.ipa")
        )
        meta = items[0]["metadata"]
        self.assertEqual(meta["bundle-identifier"], "org.example.synth")
        self.assertEqual(meta["bundle-version"], "1.0.0")
        self.assertEqual(meta["kind"], "software")
        self.assertEqual(meta["title"], "SynthTool")

        # Unknown version returns 404.
        status404, _, _ = self.request("GET", "/manifest/org.example.synth/9.9.9.plist")
        self.assertEqual(status404, 404)

    def test_package_streaming_range_and_etag(self) -> None:
        raw_expected = self.ipa_v1.read_bytes()
        total = len(raw_expected)
        pkg_path = "/packages/org.example.synth-1.0.0.ipa"

        # HEAD request
        status, headers, body = self.request("HEAD", pkg_path)
        self.assertEqual(status, 200)
        self.assertEqual(body, b"")
        self.assertEqual(headers["accept-ranges"], "bytes")
        self.assertEqual(int(headers["content-length"]), total)
        etag = headers["etag"]
        self.assertTrue(etag.startswith('"') and etag.endswith('"'))

        # If-None-Match -> 304
        status304, _, body304 = self.request("GET", pkg_path, {"If-None-Match": etag})
        self.assertEqual(status304, 304)
        self.assertEqual(body304, b"")

        # Full GET
        status, _, full_body = self.request("GET", pkg_path)
        self.assertEqual(status, 200)
        self.assertEqual(full_body, raw_expected)

        # Partial Range: bytes=0-127
        status, r_headers, part1 = self.request("GET", pkg_path, {"Range": "bytes=0-127"})
        self.assertEqual(status, 206)
        self.assertEqual(r_headers["content-range"], f"bytes 0-127/{total}")
        self.assertEqual(int(r_headers["content-length"]), 128)
        self.assertEqual(part1, raw_expected[:128])

        # Open-ended resume Range: bytes=128-
        status, r_headers, part2 = self.request("GET", pkg_path, {"Range": "bytes=128-"})
        self.assertEqual(status, 206)
        self.assertEqual(r_headers["content-range"], f"bytes 128-{total - 1}/{total}")
        self.assertEqual(part1 + part2, raw_expected)

        # Suffix Range: bytes=-64
        status, r_headers, tail = self.request("GET", pkg_path, {"Range": "bytes=-64"})
        self.assertEqual(status, 206)
        self.assertEqual(r_headers["content-range"], f"bytes {total - 64}-{total - 1}/{total}")
        self.assertEqual(tail, raw_expected[-64:])

        # Out-of-bounds Range -> 416
        status416, err_headers, _ = self.request(
            "GET", pkg_path, {"Range": f"bytes={total + 10}-"}
        )
        self.assertEqual(status416, 416)
        self.assertEqual(err_headers["content-range"], f"bytes */{total}")

    def test_path_traversal_and_non_ipa_rejection(self) -> None:
        bad_paths = [
            "/packages/../secret.ipa",
            "/packages/%2e%2e/secret.ipa",
            "/packages/..%2fsecret.ipa",
            "/packages/sub/../../secret.ipa",
            "/assets/../secret.ipa",
            "/assets/%2e%2e/data/catalog.json",
            "/manifest/../etc/passwd.plist",
        ]
        for bad in bad_paths:
            status, _, body = self.request("GET", bad)
            self.assertIn(status, (400, 403, 404), f"Expected rejection for {bad}, got {status}")
            self.assertNotIn(b"TOP_SECRET_OUTSIDE_ROOT", body)

        # Symlink escaping root must be blocked.
        escape_link = self.packages_dir / "escape.ipa"
        escape_link.symlink_to(self.secret_file)
        status, _, body = self.request("GET", "/packages/escape.ipa")
        self.assertEqual(status, 403)
        self.assertNotIn(b"TOP_SECRET_OUTSIDE_ROOT", body)

        # Non-.ipa file inside packages/ must be refused.
        (self.packages_dir / "notes.txt").write_text("not an ipa", encoding="utf-8")
        status, _, _ = self.request("GET", "/packages/notes.txt")
        self.assertEqual(status, 403)

    def test_ingest_multi_version_history_and_hot_reload(self) -> None:
        # Ingest newer version 1.2.0 and an older version 0.9.0; 1.2.0 should remain latest.
        ipa_v2 = make_synthetic_ipa(
            self.tmp / "src-v2.ipa",
            bundle_id="org.example.synth",
            name="SynthTool",
            version="1.2.0",
            build="120",
            min_os="17.0",
            payload_bytes=b"V2" * 512,
        )
        ipa_v0 = make_synthetic_ipa(
            self.tmp / "src-v0.ipa",
            bundle_id="org.example.synth",
            name="SynthTool",
            version="0.9.0",
            build="90",
            min_os="15.0",
            payload_bytes=b"V0" * 256,
        )
        res2 = ingest_ipa.ingest_ipa(
            ipa_v2, self.catalog_path, self.packages_dir, release_notes="Added v1.2 features."
        )
        self.assertEqual(res2["latestVersion"], "1.2.0")
        self.assertEqual(res2["totalVersions"], 2)

        res0 = ingest_ipa.ingest_ipa(
            ipa_v0, self.catalog_path, self.packages_dir, release_notes="Legacy beta."
        )
        self.assertEqual(res0["latestVersion"], "1.2.0")
        self.assertEqual(res0["totalVersions"], 3)

        # Verify live server hot-reloads catalog and serves manifests for all versions.
        status, _, body = self.request("GET", "/api/v1/catalog.json")
        self.assertEqual(status, 200)
        app = json.loads(body.decode("utf-8"))["apps"][0]
        self.assertEqual(app["version"], "1.2.0")
        self.assertEqual([v["version"] for v in app["versions"]], ["1.2.0", "1.0.0", "0.9.0"])

        for ver in ("1.2.0", "1.0.0", "0.9.0"):
            st, _, plist_body = self.request("GET", f"/manifest/org.example.synth/{ver}.plist")
            self.assertEqual(st, 200)
            pl = plistlib.loads(plist_body)
            self.assertEqual(pl["items"][0]["metadata"]["bundle-version"], ver)

    def test_shipped_demo_catalog_integrity(self) -> None:
        """Verify backend/data/catalog.json demo packages & checksums match disk."""
        demo_catalog = BACKEND_DIR / "data" / "catalog.json"
        if not demo_catalog.is_file():
            self.skipTest("Demo catalog not generated")
        data = json.loads(demo_catalog.read_text(encoding="utf-8"))
        self.assertGreaterEqual(len(data["apps"]), 4)
        for app in data["apps"]:
            self.assertTrue(app.get("isDemo"), f"{app['name']} should be flagged isDemo")
            icon_rel = app["iconURL"].lstrip("/")
            self.assertTrue((BACKEND_DIR / icon_rel).is_file(), f"Missing icon: {icon_rel}")
            for ver in app["versions"]:
                pkg_rel = ver["downloadURL"].lstrip("/")
                pkg_path = BACKEND_DIR / pkg_rel
                self.assertTrue(pkg_path.is_file(), f"Missing demo package: {pkg_rel}")
                raw = pkg_path.read_bytes()
                self.assertEqual(len(raw), ver["sizeBytes"])
                self.assertEqual(hashlib.sha256(raw).hexdigest(), ver["sha256"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
