#!/usr/bin/env python3
"""Generate crisp, original PNG & SVG demo icons, screenshots, and demo .ipa stubs.

Pure Python stdlib (zlib + struct + zipfile + plistlib) — zero external dependencies.
Also seeds `backend/data/catalog.json` with 4 clearly labeled open-source/demo entries
and generates the UniShelf AppIcon PNGs for `ios-app/Resources/Assets.xcassets/`.
"""
from __future__ import annotations

import hashlib
import json
import math
from pathlib import Path
import plistlib
import struct
from typing import Callable, Dict, List, Tuple
import zipfile
import zlib


def hex_to_rgb(hex_str: str) -> Tuple[int, int, int]:
    h = hex_str.lstrip("#")
    return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16))


def clamp_byte(v: float) -> int:
    if v <= 0:
        return 0
    if v >= 255:
        return 255
    return int(v + 0.5)


def write_png_rgba(path: Path, width: int, height: int, pixels: bytearray) -> None:
    """Encode an RGBA bytearray into a valid, compact PNG file."""
    stride = width * 4
    raw = bytearray((stride + 1) * height)
    for y in range(height):
        dst = y * (stride + 1)
        src = y * stride
        raw[dst] = 0  # Filter type: None
        raw[dst + 1 : dst + 1 + stride] = pixels[src : src + stride]

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    compressed = zlib.compress(bytes(raw), level=6)
    png_bytes = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", compressed)
        + chunk(b"IEND", b"")
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png_bytes)


def blend_pixel(
    buf: bytearray, width: int, height: int, x: int, y: int, r: int, g: int, b: int, alpha: float
) -> None:
    if x < 0 or y < 0 or x >= width or y >= height or alpha <= 0.0:
        return
    idx = (y * width + x) * 4
    if alpha >= 0.999:
        buf[idx] = r
        buf[idx + 1] = g
        buf[idx + 2] = b
        buf[idx + 3] = 255
        return
    inv = 1.0 - alpha
    buf[idx] = clamp_byte(buf[idx] * inv + r * alpha)
    buf[idx + 1] = clamp_byte(buf[idx + 1] * inv + g * alpha)
    buf[idx + 2] = clamp_byte(buf[idx + 2] * inv + b * alpha)
    buf[idx + 3] = 255


def sdf_rounded_box(px: float, py: float, cx: float, cy: float, hw: float, hh: float, r: float) -> float:
    qx = abs(px - cx) - (hw - r)
    qy = abs(py - cy) - (hh - r)
    out = math.hypot(max(qx, 0.0), max(qy, 0.0))
    inside = min(max(qx, qy), 0.0)
    return out + inside - r


def fill_rounded_rect(
    buf: bytearray,
    width: int,
    height: int,
    x0: float,
    y0: float,
    x1: float,
    y1: float,
    radius: float,
    color: Tuple[int, int, int],
    opacity: float = 1.0,
) -> None:
    cx = (x0 + x1) * 0.5
    cy = (y0 + y1) * 0.5
    hw = (x1 - x0) * 0.5
    hh = (y1 - y0) * 0.5
    ix0 = max(0, int(math.floor(x0 - 2)))
    iy0 = max(0, int(math.floor(y0 - 2)))
    ix1 = min(width, int(math.ceil(x1 + 2)))
    iy1 = min(height, int(math.ceil(y1 + 2)))
    r, g, b = color
    for y in range(iy0, iy1):
        py = y + 0.5
        for x in range(ix0, ix1):
            d = sdf_rounded_box(x + 0.5, py, cx, cy, hw, hh, radius)
            if d < 1.0:
                cov = max(0.0, min(1.0, 0.5 - d))
                blend_pixel(buf, width, height, x, y, r, g, b, cov * opacity)


def fill_circle(
    buf: bytearray,
    width: int,
    height: int,
    cx: float,
    cy: float,
    radius: float,
    color: Tuple[int, int, int],
    opacity: float = 1.0,
) -> None:
    ix0 = max(0, int(math.floor(cx - radius - 2)))
    iy0 = max(0, int(math.floor(cy - radius - 2)))
    ix1 = min(width, int(math.ceil(cx + radius + 2)))
    iy1 = min(height, int(math.ceil(cy + radius + 2)))
    r, g, b = color
    for y in range(iy0, iy1):
        dy = (y + 0.5) - cy
        for x in range(ix0, ix1):
            d = math.hypot((x + 0.5) - cx, dy) - radius
            if d < 1.0:
                cov = max(0.0, min(1.0, 0.5 - d))
                blend_pixel(buf, width, height, x, y, r, g, b, cov * opacity)


def fill_gradient_bg(
    width: int,
    height: int,
    c1: Tuple[int, int, int],
    c2: Tuple[int, int, int],
    glow: Tuple[int, int, int],
) -> bytearray:
    buf = bytearray(width * height * 4)
    inv_w = 1.0 / max(width - 1, 1)
    inv_h = 1.0 / max(height - 1, 1)
    for y in range(height):
        ny = y * inv_h
        for x in range(width):
            nx = x * inv_w
            t = max(0.0, min(1.0, nx * 0.45 + ny * 0.65))
            r = c1[0] + (c2[0] - c1[0]) * t
            g = c1[1] + (c2[1] - c1[1]) * t
            b = c1[2] + (c2[2] - c1[2]) * t
            # Soft radial specular glow near top-left
            dist = math.hypot(nx - 0.25, ny - 0.18)
            gl = max(0.0, 1.0 - dist * 1.45) ** 2 * 0.28
            idx = (y * width + x) * 4
            buf[idx] = clamp_byte(r * (1.0 - gl) + glow[0] * gl)
            buf[idx + 1] = clamp_byte(g * (1.0 - gl) + glow[1] * gl)
            buf[idx + 2] = clamp_byte(b * (1.0 - gl) + glow[2] * gl)
            buf[idx + 3] = 255
    return buf


def draw_unishelf_glyph(buf: bytearray, s: int) -> None:
    # Layered geometric shelf + floating cubes (original UniShelf brand mark)
    white = (255, 255, 255)
    mint = (153, 246, 228)
    # Soft outer glass plate
    fill_rounded_rect(buf, s, s, s * 0.15, s * 0.15, s * 0.85, s * 0.85, s * 0.16, white, 0.12)
    # Top row: two crisp package cubes
    fill_rounded_rect(buf, s, s, s * 0.23, s * 0.25, s * 0.47, s * 0.49, s * 0.06, white, 0.96)
    fill_rounded_rect(buf, s, s, s * 0.53, s * 0.25, s * 0.77, s * 0.49, s * 0.06, mint, 0.94)
    # Middle shelf bar
    fill_rounded_rect(buf, s, s, s * 0.20, s * 0.54, s * 0.80, s * 0.61, s * 0.035, white, 0.98)
    # Bottom row: wide package + compact cube
    fill_rounded_rect(buf, s, s, s * 0.23, s * 0.66, s * 0.58, s * 0.77, s * 0.045, white, 0.88)
    fill_rounded_rect(buf, s, s, s * 0.63, s * 0.66, s * 0.77, s * 0.77, s * 0.045, mint, 0.92)


def draw_notecraft_glyph(buf: bytearray, s: int) -> None:
    white = (255, 255, 255)
    soft = (224, 231, 255)
    accent = (79, 70, 229)
    # Stacked sheet behind
    fill_rounded_rect(buf, s, s, s * 0.29, s * 0.18, s * 0.79, s * 0.77, s * 0.08, soft, 0.40)
    # Main notebook page
    fill_rounded_rect(buf, s, s, s * 0.21, s * 0.23, s * 0.72, s * 0.82, s * 0.08, white, 0.96)
    # Text lines
    fill_rounded_rect(buf, s, s, s * 0.30, s * 0.36, s * 0.54, s * 0.41, s * 0.025, accent, 0.85)
    fill_rounded_rect(buf, s, s, s * 0.30, s * 0.47, s * 0.63, s * 0.51, s * 0.02, accent, 0.42)
    fill_rounded_rect(buf, s, s, s * 0.30, s * 0.56, s * 0.59, s * 0.60, s * 0.02, accent, 0.42)
    fill_rounded_rect(buf, s, s, s * 0.30, s * 0.65, s * 0.49, s * 0.69, s * 0.02, accent, 0.42)
    # Accent checkmark badge
    fill_circle(buf, s, s, s * 0.69, s * 0.72, s * 0.12, (20, 184, 166), 1.0)
    fill_circle(buf, s, s, s * 0.69, s * 0.72, s * 0.055, white, 0.95)


def draw_packetlens_glyph(buf: bytearray, s: int) -> None:
    white = (255, 255, 255)
    cyan = (165, 243, 252)
    # Terminal frame
    fill_rounded_rect(buf, s, s, s * 0.17, s * 0.22, s * 0.83, s * 0.78, s * 0.10, white, 0.18)
    # Signal rings
    fill_circle(buf, s, s, s * 0.45, s * 0.48, s * 0.22, white, 0.94)
    fill_circle(buf, s, s, s * 0.45, s * 0.48, s * 0.145, (13, 148, 136), 1.0)
    fill_circle(buf, s, s, s * 0.45, s * 0.48, s * 0.075, cyan, 0.95)
    # Diagonal handle bar approximated with circles
    for step in range(18):
        t = step / 17.0
        fill_circle(
            buf, s, s,
            s * (0.60 + t * 0.17),
            s * (0.63 + t * 0.15),
            s * 0.048,
            white,
            0.96,
        )
    # Live packet bars at top-right
    fill_rounded_rect(buf, s, s, s * 0.68, s * 0.28, s * 0.77, s * 0.33, s * 0.02, cyan, 0.92)
    fill_rounded_rect(buf, s, s, s * 0.64, s * 0.36, s * 0.77, s * 0.41, s * 0.02, white, 0.80)


def draw_pixelforge_glyph(buf: bytearray, s: int) -> None:
    white = (255, 255, 255)
    palette = [
        (255, 255, 255),
        (233, 213, 255),
        (196, 181, 253),
        (103, 232, 249),
        (255, 255, 255),
        (244, 114, 182),
        (253, 230, 138),
        (196, 181, 253),
        (255, 255, 255),
    ]
    fill_rounded_rect(buf, s, s, s * 0.17, s * 0.17, s * 0.83, s * 0.83, s * 0.14, white, 0.15)
    gap = s * 0.04
    tile = s * 0.165
    start = s * 0.215
    for row in range(3):
        for col in range(3):
            x0 = start + col * (tile + gap)
            y0 = start + row * (tile + gap)
            opacity = 0.95 if (row + col) % 2 == 0 else 0.78
            fill_rounded_rect(
                buf, s, s, x0, y0, x0 + tile, y0 + tile, s * 0.045,
                palette[row * 3 + col], opacity,
            )


def draw_wavepad_glyph(buf: bytearray, s: int) -> None:
    white = (255, 255, 255)
    sky = (186, 230, 253)
    # Grid cards
    fill_rounded_rect(buf, s, s, s * 0.16, s * 0.20, s * 0.84, s * 0.80, s * 0.12, white, 0.16)
    # Horizontal axis
    fill_rounded_rect(buf, s, s, s * 0.22, s * 0.49, s * 0.78, s * 0.515, s * 0.01, sky, 0.50)
    # Smooth sine wave samples
    steps = 72
    for i in range(steps + 1):
        t = i / steps
        px = s * (0.22 + t * 0.56)
        py = s * (0.50 - math.sin(t * math.pi * 2.0) * 0.20)
        fill_circle(buf, s, s, px, py, s * 0.038, white, 0.96)
    # Highlight dots
    fill_circle(buf, s, s, s * 0.36, s * 0.30, s * 0.06, sky, 1.0)
    fill_circle(buf, s, s, s * 0.64, s * 0.70, s * 0.06, sky, 1.0)


def generate_screenshot_png(
    path: Path,
    c1: str,
    c2: str,
    accent: str,
    variant: int,
    width: int = 640,
    height: int = 400,
) -> None:
    bg = fill_gradient_bg(width, height, hex_to_rgb(c1), hex_to_rgb(c2), (255, 255, 255))
    white = (255, 255, 255)
    slate = (15, 23, 42)
    ac = hex_to_rgb(accent)

    # Mock iPadOS app window frame
    fill_rounded_rect(bg, width, height, 34, 28, width - 34, height - 28, 22, slate, 0.26)
    fill_rounded_rect(bg, width, height, 40, 34, width - 40, height - 34, 18, (248, 250, 252), 0.96)

    # Sidebar
    fill_rounded_rect(bg, width, height, 48, 42, 168, height - 42, 12, (241, 245, 249), 1.0)
    for row in range(5):
        y = 66 + row * 38
        is_active = row == (variant % 3)
        fill_rounded_rect(
            bg, width, height, 58, y, 158, y + 26, 7,
            ac if is_active else (203, 213, 225),
            0.22 if is_active else 0.55,
        )
        fill_rounded_rect(
            bg, width, height, 68, y + 9, 134 if is_active else 120, y + 17, 4,
            ac if is_active else (148, 163, 184),
            0.90 if is_active else 0.70,
        )

    # Top header banner inside main pane
    fill_rounded_rect(bg, width, height, 184, 50, width - 56, 146, 14, ac, 0.90)
    fill_rounded_rect(bg, width, height, 204, 74, 340, 92, 6, white, 0.95)
    fill_rounded_rect(bg, width, height, 204, 102, 420, 114, 5, white, 0.55)
    fill_rounded_rect(bg, width, height, width - 146, 84, width - 74, 114, 15, white, 0.92)

    if variant == 0:
        # 2x2 metric & content cards
        for r in range(2):
            for c in range(2):
                x0 = 184 + c * 204
                y0 = 164 + r * 96
                fill_rounded_rect(bg, width, height, x0, y0, x0 + 190, y0 + 82, 12, white, 1.0)
                fill_rounded_rect(bg, width, height, x0 + 14, y0 + 16, x0 + 50, y0 + 52, 10, ac, 0.20)
                fill_rounded_rect(bg, width, height, x0 + 62, y0 + 22, x0 + 150, y0 + 34, 4, (51, 65, 85), 0.75)
                fill_rounded_rect(bg, width, height, x0 + 62, y0 + 42, x0 + 128, y0 + 51, 4, (148, 163, 184), 0.80)
                fill_rounded_rect(bg, width, height, x0 + 14, y0 + 63, x0 + 174, y0 + 70, 3, ac, 0.45)
    else:
        # Wide analytical chart & rows
        fill_rounded_rect(bg, width, height, 184, 164, width - 56, 268, 12, white, 1.0)
        for idx in range(12):
            bx = 204 + idx * 31
            bh = 24 + int(abs(math.sin((idx + variant) * 0.7)) * 56)
            fill_rounded_rect(bg, width, height, bx, 254 - bh, bx + 18, 254, 5, ac, 0.35 + (idx % 3) * 0.22)
        for row in range(2):
            ry = 282 + row * 38
            fill_rounded_rect(bg, width, height, 184, ry, width - 56, ry + 28, 8, white, 1.0)
            fill_rounded_rect(bg, width, height, 198, ry + 9, 340, ry + 19, 4, (71, 85, 105), 0.65)
            fill_rounded_rect(bg, width, height, width - 130, ry + 8, width - 70, ry + 20, 6, ac, 0.25)

    write_png_rgba(path, width, height, bg)


def write_svg_icon(path: Path, c1: str, c2: str, label: str) -> None:
    svg = f"""<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">
  <defs>
    <linearGradient id="g" x1="0%" y1="0%" x2="100%" y2="100%">
      <stop offset="0%" stop-color="{c1}"/>
      <stop offset="100%" stop-color="{c2}"/>
    </linearGradient>
  </defs>
  <rect width="512" height="512" rx="112" fill="url(#g)"/>
  <rect x="76" y="76" width="360" height="360" rx="82" fill="#ffffff" fill-opacity="0.14"/>
  <rect x="118" y="132" width="122" height="122" rx="30" fill="#ffffff" fill-opacity="0.96"/>
  <rect x="272" y="132" width="122" height="122" rx="30" fill="#99f6e4" fill-opacity="0.92"/>
  <rect x="104" y="280" width="304" height="34" rx="17" fill="#ffffff" fill-opacity="0.98"/>
  <text x="256" y="388" text-anchor="middle" font-family="-apple-system, SF Pro Rounded, sans-serif"
        font-size="44" font-weight="700" fill="#ffffff" fill-opacity="0.92">{label}</text>
</svg>
"""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(svg, encoding="utf-8")


def build_demo_ipa(
    dest_path: Path,
    bundle_id: str,
    display_name: str,
    version: str,
    build: str,
    min_os: str,
    license_name: str,
) -> Tuple[str, int]:
    """Create a tiny valid placeholder .ipa ZIP containing Payload/<Name>.app/Info.plist."""
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    app_exec = "".join(ch for ch in display_name if ch.isalnum()) or "DemoApp"
    info_plist = plistlib.dumps(
        {
            "CFBundleIdentifier": bundle_id,
            "CFBundleDisplayName": display_name,
            "CFBundleName": display_name,
            "CFBundleExecutable": app_exec,
            "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": version,
            "CFBundleVersion": build,
            "MinimumOSVersion": min_os,
            "UIDeviceFamily": [1, 2],
            "UniShelfDemoPackage": True,
            "UniShelfLicense": license_name,
        },
        fmt=plistlib.FMT_XML,
        sort_keys=True,
    )
    notice = (
        f"UniShelf Demo Package: {display_name} ({bundle_id}) v{version} ({build})\n"
        f"License: {license_name}\n"
        "This lightweight archive is a sample placeholder for verifying UniShelf catalog,\n"
        "HTTP Range downloads, SHA-256 checksum validation, and OTA manifest generation.\n"
        "Replace it with a real compiled .ipa via `python3 backend/ingest_ipa.py <your.ipa>`.\n"
    ).encode("utf-8")

    # Fixed timestamp for deterministic SHA-256 across regenerations.
    ts = (2026, 1, 15, 12, 0, 0)
    with zipfile.ZipFile(dest_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        z_info = zipfile.ZipInfo(f"Payload/{app_exec}.app/Info.plist", date_time=ts)
        zf.writestr(z_info, info_plist)
        z_readme = zipfile.ZipInfo(f"Payload/{app_exec}.app/DEMO_README.txt", date_time=ts)
        zf.writestr(z_readme, notice)

    data = dest_path.read_bytes()
    return hashlib.sha256(data).hexdigest(), len(data)


def main() -> None:
    backend_dir = Path(__file__).resolve().parent
    hub_dir = backend_dir.parent
    icons_dir = backend_dir / "assets" / "icons"
    shots_dir = backend_dir / "assets" / "screenshots"
    packages_dir = backend_dir / "packages"
    catalog_path = backend_dir / "data" / "catalog.json"

    icon_specs: Dict[str, Tuple[str, str, Callable[[bytearray, int], None], str]] = {
        "unishelf": ("#4338CA", "#0D9488", draw_unishelf_glyph, "US"),
        "notecraft": ("#4F46E5", "#6366F1", draw_notecraft_glyph, "NC"),
        "packetlens": ("#0F766E", "#06B6D4", draw_packetlens_glyph, "PL"),
        "pixelforge": ("#6D28D9", "#EC4899", draw_pixelforge_glyph, "PF"),
        "wavepad": ("#0369A1", "#14B8A6", draw_wavepad_glyph, "WP"),
    }

    for key, (c1, c2, drawer, label) in icon_specs.items():
        size = 256
        buf = fill_gradient_bg(size, size, hex_to_rgb(c1), hex_to_rgb(c2), (255, 255, 255))
        drawer(buf, size)
        write_png_rgba(icons_dir / f"{key}.png", size, size, buf)
        write_svg_icon(icons_dir / f"{key}.svg", c1, c2, label)

    # Also generate iPadOS AppIcon PNGs for the SwiftUI app asset catalog.
    appicon_dir = hub_dir / "ios-app" / "Resources" / "Assets.xcassets" / "AppIcon.appiconset"
    icon_512 = fill_gradient_bg(512, 512, hex_to_rgb("#4338CA"), hex_to_rgb("#0D9488"), (255, 255, 255))
    draw_unishelf_glyph(icon_512, 512)
    write_png_rgba(hub_dir / "ios-app" / "Resources" / "AppIcon-512.png", 512, 512, icon_512)
    # 167x167 (iPad Pro 83.5@2x) and 152x152 (iPad 76@2x) for Asset Catalog compilation
    for dim in (152, 167):
        b = fill_gradient_bg(dim, dim, hex_to_rgb("#4338CA"), hex_to_rgb("#0D9488"), (255, 255, 255))
        draw_unishelf_glyph(b, dim)
        write_png_rgba(appicon_dir / f"AppIcon-{dim}.png", dim, dim, b)

    demo_defs = [
        {
            "key": "notecraft",
            "bundleIdentifier": "org.unishelf.demo.notecraft",
            "name": "NoteCraft",
            "subtitle": "本地 Markdown 与无限画布笔记（示例）",
            "developerName": "UniShelf Open Demo",
            "category": "productivity",
            "bannerColorHex": "#4F46E5",
            "bannerAccentHex": "#0D9488",
            "license": "MIT",
            "homepageURL": "https://example.org/unishelf-demos/notecraft",
            "localizedDescription": (
                "【示例开源条目 · Demo Package】NoteCraft 是一款面向 iPadOS 的轻量本地 Markdown "
                "与双向链接笔记本示例，支持分屏编辑、离线全文索引与局域网同步演示。\n\n"
                "注意：随仓库附带的 .ipa 为轻量占位示例包，用于端到端测试目录浏览、HTTP Range 断点续传、"
                "SHA-256 校验与 OTA manifest.plist 生成。请使用 `ingest_ipa.py` 导入您自己的自签名或开源 .ipa。"
            ),
            "versions": [
                ("2.4.1", "241", "2026-11-28T09:30:00Z", "16.0", "优化 iPadOS 分屏键盘快捷键；修复大文档表格渲染偏移；新增本地导出 ZIP 归档。"),
                ("2.3.0", "230", "2026-10-14T15:00:00Z", "16.0", "新增 LaTeX 公式实时预览与暗色模式 Indigo 主题配色。"),
                ("2.1.2", "212", "2026-08-22T11:20:00Z", "15.0", "改进双向链接索引速度与 Pencil 手写批注响应。"),
            ],
        },
        {
            "key": "packetlens",
            "bundleIdentifier": "org.unishelf.demo.packetlens",
            "name": "PacketLens",
            "subtitle": "局域网 HTTP / DNS 诊断与调试面板（示例）",
            "developerName": "UniShelf Open Demo",
            "category": "developer",
            "bannerColorHex": "#0F766E",
            "bannerAccentHex": "#0284C7",
            "license": "Apache-2.0",
            "homepageURL": "https://example.org/unishelf-demos/packetlens",
            "localizedDescription": (
                "【示例开源条目 · Demo Package】PacketLens 演示如何在 UniShelf 中分发自研开发工具。"
                "提供局域网服务可达性检查、HTTP 响应头与 TLS 证书链查看、mDNS 发现等功能介绍。\n\n"
                "附带的 .ipa 为轻量测试包，可通过 `ingest_ipa.py` 替换为实际构建产物。"
            ),
            "versions": [
                ("1.8.0", "180", "2026-12-01T14:15:00Z", "17.0", "新增 Range 断点续传吞吐基准面板与 JSON Schema 格式化视图。"),
                ("1.7.4", "174", "2026-09-30T08:45:00Z", "16.0", "修复 IPv6 链路本地地址显示问题；降低后台轮询功耗。"),
            ],
        },
        {
            "key": "pixelforge",
            "bundleIdentifier": "org.unishelf.demo.pixelforge",
            "name": "PixelForge",
            "subtitle": "矢量网格、图标与像素精灵工坊（示例）",
            "developerName": "UniShelf Open Demo",
            "category": "graphics",
            "bannerColorHex": "#6D28D9",
            "bannerAccentHex": "#EC4899",
            "license": "GPL-3.0",
            "homepageURL": "https://example.org/unishelf-demos/pixelforge",
            "localizedDescription": (
                "【示例开源条目 · Demo Package】PixelForge 是一款面向独立开发者的图标与像素素材工坊示例，"
                "支持多分辨率 Asset Catalog 导出、对称绘制网格与 sRGB/Display P3 色板。\n\n"
                "附带的 .ipa 为轻量测试包，用于演示 UniShelf 下载校验与多版本回滚切换。"
            ),
            "versions": [
                ("3.1.2", "312", "2026-11-19T18:00:00Z", "17.0", "新增 SVG 路径精简导出；支持自定义圆角矩形蒙版预览。"),
                ("3.0.0", "300", "2026-09-05T10:10:00Z", "16.0", "全新 Metal 加速画布与 iPadOS 侧边栏工作区布局。"),
            ],
        },
        {
            "key": "wavepad",
            "bundleIdentifier": "org.unishelf.demo.wavepad",
            "name": "WavePad",
            "subtitle": "科学计算器与信号波形绘图纸（示例）",
            "developerName": "UniShelf Open Demo",
            "category": "utilities",
            "bannerColorHex": "#0369A1",
            "bannerAccentHex": "#14B8A6",
            "license": "BSD-3-Clause",
            "homepageURL": "https://example.org/unishelf-demos/wavepad",
            "localizedDescription": (
                "【示例开源条目 · Demo Package】WavePad 面向工程与科研场景的本地离线计算器示例，"
                "提供 FFT 频谱对比、单位换算表与 CSV 数据快速绘图。\n\n"
                "附带的 .ipa 为轻量测试包，不包含任何专有二进制或联网账号功能。"
            ),
            "versions": [
                ("1.5.3", "153", "2026-11-08T12:00:00Z", "16.0", "新增复数矩阵求解器与双指缩放坐标轴吸附。"),
                ("1.4.0", "140", "2026-07-18T16:40:00Z", "15.0", "新增 CSV 拖放导入与 PNG 高清图表导出。"),
            ],
        },
    ]

    apps_json: List[Dict[str, object]] = []
    for spec in demo_defs:
        key = str(spec["key"])
        c1 = str(spec["bannerColorHex"])
        c2 = str(spec["bannerAccentHex"])
        screenshots: List[str] = []
        for idx in (0, 1):
            shot_name = f"{key}-{idx + 1}.png"
            generate_screenshot_png(shots_dir / shot_name, c1, c2, c1, idx)
            screenshots.append(f"/assets/screenshots/{shot_name}")

        version_entries: List[Dict[str, object]] = []
        for ver, build, date_iso, min_os, notes in spec["versions"]:  # type: ignore[attr-defined]
            ipa_name = f"{spec['bundleIdentifier']}-{ver}.ipa"
            sha256, size_bytes = build_demo_ipa(
                packages_dir / ipa_name,
                str(spec["bundleIdentifier"]),
                str(spec["name"]),
                ver,
                build,
                min_os,
                str(spec["license"]),
            )
            version_entries.append(
                {
                    "version": ver,
                    "build": build,
                    "date": date_iso,
                    "localizedDescription": notes,
                    "sizeBytes": size_bytes,
                    "sha256": sha256,
                    "minOSVersion": min_os,
                    "downloadURL": f"/packages/{ipa_name}",
                    "installManifestURL": f"/manifest/{spec['bundleIdentifier']}/{ver}.plist",
                }
            )

        latest = version_entries[0]
        apps_json.append(
            {
                "bundleIdentifier": spec["bundleIdentifier"],
                "name": spec["name"],
                "subtitle": spec["subtitle"],
                "developerName": spec["developerName"],
                "category": spec["category"],
                "version": latest["version"],
                "build": latest["build"],
                "releaseDate": latest["date"],
                "sizeBytes": latest["sizeBytes"],
                "sha256": latest["sha256"],
                "minOSVersion": latest["minOSVersion"],
                "iconURL": f"/assets/icons/{key}.png",
                "bannerColorHex": c1,
                "bannerAccentHex": c2,
                "screenshots": screenshots,
                "localizedDescription": spec["localizedDescription"],
                "versions": version_entries,
                "downloadURL": latest["downloadURL"],
                "installManifestURL": latest["installManifestURL"],
                "license": spec["license"],
                "homepageURL": spec["homepageURL"],
                "isDemo": True,
            }
        )

    catalog = {
        "schemaVersion": 1,
        "sourceName": "UniShelf",
        "sourceSubtitle": "Self-Hosted IPA Hub · 本地自托管应用库",
        "sourceDescription": (
            "100% 本地/局域网自托管 IPA 目录，仅用于管理您自己的开源、企业内测与自签名 iPadOS 应用。"
        ),
        "identifier": "dev.unishelf.local",
        "iconURL": "/assets/icons/unishelf.png",
        "tintColor": "#4F46E5",
        "featured": [
            {
                "id": "feat-notecraft",
                "bundleIdentifier": "org.unishelf.demo.notecraft",
                "eyebrow": "编辑精选 · DEMO",
                "headline": "NoteCraft 2.4",
                "tagline": "本地离线 Markdown 与无限画布，演示多版本归档与 SHA-256 校验。",
                "gradientStartHex": "#312E81",
                "gradientEndHex": "#0D9488",
            },
            {
                "id": "feat-packetlens",
                "bundleIdentifier": "org.unishelf.demo.packetlens",
                "eyebrow": "开发者工具 · DEMO",
                "headline": "PacketLens",
                "tagline": "专为局域网自托管环境打造的 HTTP Range 与 DNS 诊断面板。",
                "gradientStartHex": "#0F766E",
                "gradientEndHex": "#0284C7",
            },
            {
                "id": "feat-pixelforge",
                "bundleIdentifier": "org.unishelf.demo.pixelforge",
                "eyebrow": "创意工坊 · DEMO",
                "headline": "PixelForge 3",
                "tagline": "矢量网格与像素精灵工坊，支持多分辨率图标快速导出。",
                "gradientStartHex": "#5B21B6",
                "gradientEndHex": "#DB2777",
            },
        ],
        "categories": [
            {"id": "productivity", "name": "效率工具", "englishName": "Productivity", "symbol": "doc.text.fill", "colorHex": "#4F46E5"},
            {"id": "developer", "name": "开发工具", "englishName": "Developer", "symbol": "terminal.fill", "colorHex": "#0D9488"},
            {"id": "graphics", "name": "图形设计", "englishName": "Graphics & Design", "symbol": "paintbrush.pointed.fill", "colorHex": "#7C3AED"},
            {"id": "utilities", "name": "实用工具", "englishName": "Utilities", "symbol": "wrench.and.screwdriver.fill", "colorHex": "#0284C7"},
        ],
        "apps": apps_json,
    }

    catalog_path.parent.mkdir(parents=True, exist_ok=True)
    catalog_path.write_text(json.dumps(catalog, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Generated {len(icon_specs)} icons, {len(demo_defs) * 2} screenshots, {sum(len(d['versions']) for d in demo_defs)} demo .ipa packages.")
    print(f"Wrote catalog: {catalog_path}")


if __name__ == "__main__":
    main()
