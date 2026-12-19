#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["resvg-py==0.5.0", "pillow==13.0.0"]
# ///
"""assets/brand/ の SVG(正本)から PNG と ICO を作り直し、manifest.json を更新する。

ICO の 32px 以下の層は icon_small.svg から、40px 以上の層は icon.svg から作る。

  uv run script/build_brand_assets.py

変換の依存は uv が一時環境に入れる(CI には入れない)。SVG(icon_small.svg を含む)を変えたら必ず実行し、派生物と
manifest.json を一緒にコミットする。tests/python/test_brand_assets.py が SVG と派生物のずれを検出する。
"""

from __future__ import annotations

import hashlib
import io
import json
import re
from pathlib import Path

import resvg_py
from PIL import Image, ImageChops

BRAND = Path(__file__).resolve().parents[1] / "assets/brand"
ICON_SVG = BRAND / "icon.svg"
# 32px 以下では icon.svg の文字がつぶれるので、K と H の間を広げ H の縦棒を太くした版で描く。
ICON_SMALL_SVG = BRAND / "icon_small.svg"
ICON_SMALL_MAX = 32
BANNER_SVG = BRAND / "banner.svg"
MANIFEST = BRAND / "manifest.json"

ICO_SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
README_WIDTH = 1280
SOCIAL_SIZE = (1280, 640)
EVAL_SIZE = (640, 360)
SOCIAL_LIMIT = 1_000_000


def view_box(svg: str) -> tuple[float, float, float, float]:
    match = re.search(r'<svg\b[^>]*\bviewBox="([^"]+)"', svg)
    if not match:
        raise SystemExit("viewBox が無い")
    x, y, w, h = (float(v) for v in match.group(1).split())
    return x, y, w, h


def render(svg: str, size: tuple[int, int], box: tuple[float, float, float, float] | None = None) -> Image.Image:
    if box:
        root = re.search(r"<svg\b[^>]*>", svg).group(0)
        cropped = re.sub(r'\b(viewBox|width|height)="[^"]*"', "", root).rstrip(">")
        cropped += f' viewBox="{" ".join(f"{v:g}" for v in box)}" width="{size[0]}" height="{size[1]}">'
        svg = svg.replace(root, cropped, 1)
    data = bytes(resvg_py.svg_to_bytes(svg_string=svg, width=size[0], height=size[1]))
    image = Image.open(io.BytesIO(data)).convert("RGB")
    if image.size != size:
        raise SystemExit(f"描画の大きさが違う: {image.size} != {size}")
    return image


def content_box(svg: str) -> tuple[float, float, float, float]:
    """背景色(左上の画素)と違う画素を囲む矩形を、viewBox の座標で返す。"""
    x, y, w, h = view_box(svg)
    image = render(svg, (round(w), round(h)))
    background = Image.new("RGB", image.size, image.getpixel((0, 0)))
    left, top, right, bottom = ImageChops.difference(image, background).getbbox()
    sx, sy = w / image.width, h / image.height
    return x + left * sx, y + top * sy, (right - left) * sx, (bottom - top) * sy


def vertical_crop(svg: str, aspect: float, content: tuple[float, float, float, float]) -> tuple:
    x, y, w, h = view_box(svg)
    crop_h = w / aspect
    if crop_h < content[3]:
        raise SystemExit(f"縦横比 {aspect:g} では絵柄が収まらない")
    top = content[1] + content[3] / 2 - crop_h / 2
    top = min(max(top, y), y + h - crop_h)
    return x, top, w, crop_h


def save_png(image: Image.Image, name: str) -> None:
    image.save(BRAND / name, optimize=True)


def build() -> dict[str, str]:
    icon = ICON_SVG.read_text(encoding="utf-8")
    icon_small = ICON_SMALL_SVG.read_text(encoding="utf-8")
    banner = BANNER_SVG.read_text(encoding="utf-8")
    _, _, banner_w, banner_h = view_box(banner)
    content = content_box(banner)

    # README 用: 上下の余白を左右の余白の半分まで削る。
    side = min(content[0], banner_w - content[0] - content[2])
    readme_h = round((content[3] + side) * README_WIDTH / banner_w)
    readme_box = vertical_crop(banner, README_WIDTH / readme_h, content)
    save_png(render(banner, (README_WIDTH, readme_h), readme_box), "banner-readme.png")

    social_box = vertical_crop(banner, SOCIAL_SIZE[0] / SOCIAL_SIZE[1], content)
    save_png(render(banner, SOCIAL_SIZE, social_box), "social-preview.png")
    if (BRAND / "social-preview.png").stat().st_size >= SOCIAL_LIMIT:
        raise SystemExit("social-preview.png が 1 MB 以上")

    save_png(render(banner, EVAL_SIZE), "banner-640x360.png")

    # 小さい大きさも縮小せず SVG から直接描くと、輪郭がつぶれにくい。
    images = [render(icon_small if size <= ICON_SMALL_MAX else icon, (size, size)) for size in ICO_SIZES]
    images[-1].save(BRAND / "icon.ico", sizes=[i.size for i in images], append_images=images[:-1])

    names = ["icon.svg", "icon_small.svg", "banner.svg", "banner-readme.png", "social-preview.png", "banner-640x360.png", "icon.ico"]
    return {name: hashlib.sha256((BRAND / name).read_bytes()).hexdigest() for name in names}


def main() -> int:
    digests = build()
    MANIFEST.write_text(json.dumps({"sha256": digests}, indent=2) + "\n", encoding="utf-8")
    for name, digest in digests.items():
        print(f"{name}: {(BRAND / name).stat().st_size} bytes {digest[:12]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
