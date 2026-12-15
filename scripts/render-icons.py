#!/usr/bin/env python3
"""Render the RemoteX icon PNGs from the SVG sources in web/.

  web/icon.svg          -> icon-192.png, icon-512.png       (tile with transparent margin)
  web/icon-maskable.svg -> icon-180.png (iOS home screen),
                           icon-maskable-512.png (Android adaptive icon)

Needs Playwright with Chromium and Pillow:  python3 scripts/render-icons.py
"""

from pathlib import Path

from PIL import Image
from playwright.sync_api import sync_playwright

WEB = Path(__file__).resolve().parents[1] / "web"
TARGETS = [
    ("icon.svg", "icon-192.png", 192),
    ("icon.svg", "icon-512.png", 512),
    ("icon-maskable.svg", "icon-180.png", 180),
    ("icon-maskable.svg", "icon-maskable-512.png", 512),
]


def main() -> None:
    with sync_playwright() as pw:
        browser = pw.chromium.launch()
        for src, out, size in TARGETS:
            page = browser.new_page(viewport={"width": size, "height": size}, device_scale_factor=1)
            svg = (WEB / src).read_text()
            page.set_content(
                "<style>html,body{margin:0;background:transparent}svg{display:block;"
                f"width:{size}px;height:{size}px}}</style>{svg}"
            )
            page.screenshot(path=str(WEB / out), omit_background=True,
                            clip={"x": 0, "y": 0, "width": size, "height": size})
            page.close()
            Image.open(WEB / out).save(WEB / out, optimize=True, compress_level=9)
            print(f"{out:24} {size}x{size}  from {src}")
        browser.close()


if __name__ == "__main__":
    main()
