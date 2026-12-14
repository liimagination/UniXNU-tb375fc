#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Prepare & 4K ad-hoc sign all downloaded decrypted .ipa files for TB375FC iPadOS 27.0.1 (24A446).

For each .ipa in ~/Downloads:
  1. Unpack Payload/<App>.app to an isolated temp workspace (originals in ~/Downloads are NEVER modified).
  2. Strip iTunesMetadata.plist, SC_Info/, and unused Watch/ companion bundles (iPad has no WatchKit host).
  3. Re-sign EVERY Mach-O binary inside-out (nested .dylib -> .framework -> .appex -> main .app) using:
       codesign --force --sign - --pagesize 4096 [--entitlements <orig.plist>] <target>
     preserving each binary's exact original App Store entitlements (or clean bundle identifier).
  4. Verify `codesign --verify --strict` & `Page size=4096` and record every 20-byte SHA-256 CDHash.
  5. Re-pack into m2d-root/ipas-prepared/<bundle_id>.ipa (ZIP_STORED for fast zero-CPU unpack on tablet)
     and write m2d-root/ipas-prepared/manifest.json + cdhashes.json for kernel.macho.trustcache!
"""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import tempfile
import time
import zipfile

HERE = Path(__file__).resolve().parent
OUT_DIR = HERE / "ipas-prepared"
DOWNLOADS = Path.home() / "Downloads"
MACHO_MAGICS = {0xFEEDFACF, 0xCFFAEDFE, 0xCAFEBABE, 0xBEBAFECA}


def is_macho(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    try:
        with path.open("rb") as f:
            hdr = f.read(4)
        return len(hdr) == 4 and struct.unpack("<I", hdr)[0] in MACHO_MAGICS
    except OSError:
        return False


def extract_entitlements(bin_path: Path) -> bytes | None:
    """Extract embedded XML entitlements from LC_CODE_SIGNATURE (0xfade7171), if present."""
    data = bin_path.read_bytes()
    if len(data) < 32:
        return None
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic in (0xCAFEBABE, 0xBEBAFECA):
        nfat = struct.unpack_from(">I", data, 4)[0]
        for i in range(min(nfat, 16)):
            cputype, _, foff, fsz, _ = struct.unpack_from(">IIIII", data, 8 + i * 20)
            if cputype == 0x0100000C:
                data = data[foff : foff + fsz]
                break
        magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        return None
    ncmds = struct.unpack_from("<I", data, 16)[0]
    pos = 32
    cs_off = cs_sz = 0
    for _ in range(ncmds):
        if pos + 8 > len(data):
            break
        cmd, csz = struct.unpack_from("<II", data, pos)
        if cmd == 0x1D:
            cs_off, cs_sz = struct.unpack_from("<II", data, pos + 8)
            break
        pos += csz
    if not cs_off or not cs_sz or cs_off + cs_sz > len(data):
        return None
    blob = data[cs_off : cs_off + cs_sz]
    if len(blob) < 12 or struct.unpack_from(">I", blob, 0)[0] != 0xFADE0CC0:
        return None
    cnt = struct.unpack_from(">I", blob, 8)[0]
    for i in range(cnt):
        _, soff = struct.unpack_from(">II", blob, 12 + i * 8)
        smagic, slen = struct.unpack_from(">II", blob, soff)
        if smagic == 0xFADE7171 and slen > 8:
            return blob[soff + 8 : soff + slen]
    return None


def sign_target(target: Path, ent_xml: bytes | None, tmpdir: Path, ident: str | None = None) -> str:
    cmd = ["codesign", "--force", "--sign", "-", "--pagesize", "4096"]
    if ident:
        cmd.extend(["--identifier", ident])
    ent_file = None
    if ent_xml:
        ent_file = tmpdir / f"ent_{abs(hash(str(target)))}.plist"
        ent_file.write_bytes(ent_xml)
        cmd.extend(["--entitlements", str(ent_file)])
    cmd.append(str(target))
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"codesign failed for {target}:\n{res.stdout}\n{res.stderr}")
    if ent_file:
        ent_file.unlink(missing_ok=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(target)],
        capture_output=True, text=True, check=True,
    ).stderr
    m = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
    if not m:
        raise RuntimeError(f"No CDHash found for {target}:\n{detail}")
    if not re.search(r"^Page size=4096$", detail, re.M):
        raise RuntimeError(f"Page size != 4096 for {target}:\n{detail}")
    return m.group(1)


def sha256_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def prepare_one(ipa: Path) -> dict:
    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="prep_ipa_", dir=str(OUT_DIR)) as td:
        work = Path(td)
        with zipfile.ZipFile(ipa) as zf:
            # Extract only Payload/*
            for zi in zf.infolist():
                if not zi.filename.startswith("Payload/"):
                    continue
                zf.extract(zi, work)
        app_dirs = list((work / "Payload").glob("*.app"))
        assert len(app_dirs) == 1, f"Expected 1 .app in {ipa.name}, got {app_dirs}"
        app = app_dirs[0]

        info = plistlib.loads((app / "Info.plist").read_bytes())
        bid = info["CFBundleIdentifier"]
        ver = info.get("CFBundleShortVersionString", "1.0")
        name = info.get("CFBundleDisplayName") or info.get("CFBundleName") or app.stem

        # Remove unused SC_Info FairPlay DRM metadata and Watch companion app (not used on iPad)
        for sc in list(app.rglob("SC_Info")):
            if sc.is_dir():
                shutil.rmtree(sc)
        watch_dir = app / "Watch"
        if watch_dir.is_dir():
            shutil.rmtree(watch_dir)
        # Remove embedded.mobileprovision if any
        for mp in list(app.rglob("embedded.mobileprovision")):
            mp.unlink(missing_ok=True)

        cdhashes = []
        signed_paths = set()

        # 1. Sign all standalone .dylib files (deepest first)
        dylibs = sorted(
            [p for p in app.rglob("*.dylib") if is_macho(p)],
            key=lambda p: len(p.parts),
            reverse=True,
        )
        for dl in dylibs:
            ent = extract_entitlements(dl)
            cdh = sign_target(dl, ent, work)
            cdhashes.append(cdh)
            signed_paths.add(dl.resolve())

        # 2. Sign all nested .framework bundles (deepest first)
        fws = sorted(
            [p for p in app.rglob("*.framework") if p.is_dir()],
            key=lambda p: len(p.parts),
            reverse=True,
        )
        for fw in fws:
            # Determine main binary of framework
            fw_info_p = fw / "Info.plist"
            fw_exe = None
            fw_bid = None
            if fw_info_p.is_file():
                fwi = plistlib.loads(fw_info_p.read_bytes())
                fw_bid = fwi.get("CFBundleIdentifier")
                ex = fwi.get("CFBundleExecutable")
                if ex and (fw / ex).is_file():
                    fw_exe = fw / ex
            if fw_exe is None and (fw / fw.stem).is_file():
                fw_exe = fw / fw.stem
            if fw_exe is None or not is_macho(fw_exe):
                continue
            ent = extract_entitlements(fw_exe)
            cdh = sign_target(fw, ent, work, ident=fw_bid)
            cdhashes.append(cdh)
            signed_paths.add(fw_exe.resolve())

        # 3. Sign all nested .appex plugins (deepest first)
        appexes = sorted(
            [p for p in app.rglob("*.appex") if p.is_dir()],
            key=lambda p: len(p.parts),
            reverse=True,
        )
        for ax in appexes:
            axi_p = ax / "Info.plist"
            if not axi_p.is_file():
                continue
            axi = plistlib.loads(axi_p.read_bytes())
            ax_bid = axi.get("CFBundleIdentifier")
            ax_exe = ax / axi["CFBundleExecutable"]
            if not is_macho(ax_exe):
                continue
            ent = extract_entitlements(ax_exe)
            cdh = sign_target(ax, ent, work, ident=ax_bid)
            cdhashes.append(cdh)
            signed_paths.add(ax_exe.resolve())

        # 4. Sign any remaining standalone Mach-O helper binaries inside the bundle (except main exe)
        main_exe = (app / info["CFBundleExecutable"]).resolve()
        for p in sorted(app.rglob("*"), key=lambda x: len(x.parts), reverse=True):
            if p.resolve() == main_exe or p.resolve() in signed_paths:
                continue
            if is_macho(p):
                ent = extract_entitlements(p)
                cdh = sign_target(p, ent, work)
                cdhashes.append(cdh)
                signed_paths.add(p.resolve())

        # 5. Sign the main .app bundle itself (preserving exact original entitlements!)
        main_ent = extract_entitlements(main_exe)
        main_cdh = sign_target(app, main_ent, work, ident=bid)
        cdhashes.append(main_cdh)
        signed_paths.add(main_exe)

        # Verify strict signature on the whole .app!
        subprocess.run(["codesign", "--verify", "--deep", "--strict", str(app)], check=True, capture_output=True)

        # Pack into ZIP_STORED .ipa (zero CPU overhead on tablet during installd unzip!)
        out_ipa = OUT_DIR / f"{bid}.ipa"
        tmp_ipa = OUT_DIR / f".{bid}.ipa.tmp"
        with zipfile.ZipFile(tmp_ipa, "w", compression=zipfile.ZIP_STORED) as zout:
            for root, dirs, files in os.walk(work / "Payload"):
                rp = Path(root)
                rel_dir = rp.relative_to(work).as_posix() + "/"
                zout.writestr(rel_dir, b"")
                for fn in sorted(files):
                    fp = rp / fn
                    rel = fp.relative_to(work).as_posix()
                    if fp.is_symlink():
                        zi = zipfile.ZipInfo(rel)
                        zi.create_system = 3
                        zi.external_attr = (0o120777 << 16)
                        zout.writestr(zi, os.readlink(fp))
                    else:
                        zout.write(fp, rel)
        tmp_ipa.replace(out_ipa)
        out_sha = sha256_file(out_ipa)
        dt = time.monotonic() - t0
        rec = {
            "bundle_id": bid,
            "name": name,
            "version": ver,
            "app_dir": app.name,
            "source_ipa": ipa.name,
            "ipa_file": out_ipa.name,
            "ipa_bytes": out_ipa.stat().st_size,
            "ipa_sha256": out_sha,
            "main_cdhash": main_cdh,
            "cdhashes": sorted(set(cdhashes)),
            "signed_machos": len(signed_paths),
        }
        print(
            f"  [PASS] {name:16s} ({bid}) v{ver} | machos={len(signed_paths):2d} "
            f"cdhashes={len(rec['cdhashes']):2d} | {rec['ipa_bytes']/1048576:7.1f} MiB | {dt:.1f}s",
            flush=True,
        )
        return rec


def main():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    ipas = sorted(DOWNLOADS.glob("*.ipa"), key=lambda p: p.stat().st_size)
    assert ipas, f"No .ipa files in {DOWNLOADS}"
    print(f"Preparing & 4K ad-hoc signing {len(ipas)} IPAs -> {OUT_DIR} ...", flush=True)
    apps = []
    all_cdhashes = set()
    for ipa in ipas:
        rec = prepare_one(ipa)
        apps.append(rec)
        all_cdhashes.update(rec["cdhashes"])

    manifest = {
        "count": len(apps),
        "total_bytes": sum(a["ipa_bytes"] for a in apps),
        "total_cdhashes": len(all_cdhashes),
        "apps": apps,
    }
    (OUT_DIR / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n")
    (OUT_DIR / "cdhashes.json").write_text(json.dumps(sorted(all_cdhashes), indent=2) + "\n")
    print(
        f"ALL {len(apps)} IPAs SIGNED & VERIFIED (deep strict, 4K pages)! "
        f"Total={manifest['total_bytes']/1073741824:.2f} GiB, unique CDHashes={len(all_cdhashes)}",
        flush=True,
    )


if __name__ == "__main__":
    main()
