"""Makes assets/app.ico (Lune.exe's icon, and the window's) from assets/icons/app.svg, and the
documentation site's logo and favicon (docs/images/logo.png, favicon.png).

app.svg wraps a PNG of the logo (an <image> in a 1080 x 1080 view box). The script takes that
PNG, crops it to the logo with a small margin (Windows icons fill their square: at 16 x 16 the
SVG's own padding would leave a few pixels of moon), and writes one .ico with every size
Windows asks for. Run it again when the logo changes:

    python tools/make_app_icon.py

Needs Pillow (the tools/mitsuba virtual environment has it).
"""

import base64
import io
import re
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
SVG = ROOT / "assets" / "icons" / "app.svg"
ICO = ROOT / "assets" / "app.ico"
LOGO = ROOT / "docs" / "images" / "logo.png"     # the site's header (zensical.toml)
FAVICON = ROOT / "docs" / "images" / "favicon.png"
SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
MARGIN = 0.03  # of the side, around the logo


def logo() -> Image.Image:
    text = SVG.read_text(encoding="utf-8")
    found = re.search(r'data:image/png;base64,([A-Za-z0-9+/=\s]+)"', text)
    if not found:
        raise SystemExit(f"{SVG}: no embedded PNG (export the logo as an SVG with its image inside)")
    image = Image.open(io.BytesIO(base64.b64decode(re.sub(r"\s", "", found.group(1))))).convert("RGBA")
    box = image.getchannel("A").getbbox()
    if not box:
        raise SystemExit(f"{SVG}: the image is empty")
    return image.crop(box)


def square(image: Image.Image) -> Image.Image:
    side = round(max(image.size) * (1 + 2 * MARGIN))
    out = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    out.paste(image, ((side - image.width) // 2, (side - image.height) // 2), image)
    return out


def main() -> None:
    icon = square(logo())
    icon.resize((256, 256), Image.LANCZOS).save(ICO, sizes=[(s, s) for s in SIZES])
    print(f"{ICO.relative_to(ROOT)}: {', '.join(map(str, SIZES))} px")
    for path, size in ((LOGO, 128), (FAVICON, 64)):
        icon.resize((size, size), Image.LANCZOS).save(path, optimize=True)
        print(f"{path.relative_to(ROOT)}: {size} px")


if __name__ == "__main__":
    main()
