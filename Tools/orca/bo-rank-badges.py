#!/usr/bin/env python3
"""Orca's own plain rank badges for the Brawl Online card overlay (BO 0.2.64 and later).

Her plugin draws a rank badge on the Ranked character select and stage select
(game-code/PPOnline: room_bar.cpp, sss_portraits.cpp) from rank_badge_art.h, which her
tools/gamecode/rank_badge_art.py writes from licensed art that only her site serves. Orca never
contacts that site, so without these the badges draw transparent. Here, each badge is an original
Orca kit plate (the rim, inner line, gradient body and gloss of Source/Core/Core/Orca/UX/Kit.cpp's
PaintOf) with the tier and division written on it in Roboto Medium, the font Orca ships
(Data/Sys/Orca/Fonts, Apache 2.0). Nothing is copied or traced from her art.

    python3 Tools/orca/bo-rank-badges.py [--out DIR] [--sheet PNG]

writes the 19 badges as PNGs named the way her rank_badge_art.py looks for them (bronze-3.png ..
master-1.png, legendary.png: badge 1 Bronze 3 .. 19 Legendary), SIZE x SIZE RGBA, into
Tools/orca/bo-rank-badges/ by default. Those PNGs are committed, so a port needs no Pillow: the
overlay build drops them where her script reads its art
(launcher/src/renderer/components/rank_badge/images/) and runs her script, which scales them to the
plugin's texture size and writes the header in her format. Needs Pillow only to re-render.
"""
from __future__ import annotations

import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(__file__).resolve().parent / "bo-rank-badges"
FONT = ROOT / "Data" / "Sys" / "Orca" / "Fonts" / "Roboto-Medium.ttf"
SIZE = 192  # 4x her default 48 texels; her script area-averages it down

# Tier tones: (body top, body bottom, text outline). Plain metal and gem colours in the style of
# Kit.cpp's tones; Gold is Kit.cpp's Tone::Gold, Legendary its Tone::Red.
TIERS = {
    "bronze": ((232, 150, 92), (150, 74, 30), (60, 24, 4)),
    "silver": ((236, 238, 244), (148, 152, 166), (40, 42, 52)),
    "gold": ((255, 236, 96), (244, 164, 0), (70, 40, 0)),
    "emerald": ((118, 232, 150), (14, 132, 70), (0, 44, 18)),
    "diamond": ((150, 220, 255), (28, 118, 214), (0, 26, 70)),
    "master": ((206, 150, 255), (110, 40, 196), (36, 0, 70)),
    "legendary": ((255, 112, 98), (204, 18, 22), (90, 0, 0)),
}
RIM_TOP, RIM_BOTTOM, LINE = (255, 255, 255), (186, 190, 202), (10, 10, 16)


def badges() -> list[tuple[str, str, str]]:
    """(file name, tier label, division label) for badge 1 (Bronze 3) .. 19 (Legendary)."""
    out = [(f"{t}-{d}", t.upper(), str(d)) for t in list(TIERS)[:-1] for d in (3, 2, 1)]
    return out + [("legendary", "LEGENDARY", "")]


def draw(tier: str, label: str, division: str):
    from PIL import Image, ImageDraw, ImageFont

    s = SIZE
    top, bottom, outline = TIERS[tier]

    def gradient(a, b, h):
        g = Image.new("RGBA", (1, h))
        for y in range(h):
            t = y / max(1, h - 1)
            g.putpixel((0, y), tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(3)) + (255,))
        return g.resize((s, h))

    def plate(box, radius):
        m = Image.new("L", (s, s), 0)
        ImageDraw.Draw(m).rounded_rectangle(box, radius, fill=255)
        return m

    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    # A wide plate, the badge's square height cut top and bottom, so it reads as a label, not an emblem.
    x0, y0, x1, y1 = 2, 22, s - 3, s - 23
    rim = Image.new("RGBA", (s, s))
    rim.paste(gradient(RIM_TOP, RIM_BOTTOM, s), (0, 0))
    img.paste(rim, (0, 0), plate((x0, y0, x1, y1), 34))
    line = Image.new("RGBA", (s, s), LINE + (255,))
    img.paste(line, (0, 0), plate((x0 + 9, y0 + 9, x1 - 9, y1 - 9), 26))
    body = Image.new("RGBA", (s, s))
    body.paste(gradient(top, bottom, y1 - y0 - 26), (0, y0 + 13))
    inner = plate((x0 + 13, y0 + 13, x1 - 13, y1 - 13), 22)
    img.paste(body, (0, 0), inner)
    # Gloss over the top half, as Kit.cpp's Paint.gloss (0.3).
    gloss = Image.new("RGBA", (s, s), (255, 255, 255, 0))
    mid = (y0 + y1) // 2
    gm = Image.new("L", (s, s), 0)
    ImageDraw.Draw(gm).rectangle((0, 0, s, mid), fill=77)
    gm.paste(0, (0, 0), Image.eval(inner, lambda v: 255 - v))
    gloss.putalpha(gm)
    img.alpha_composite(gloss)

    inner_w = x1 - x0 - 34

    def text(t, cy, px):
        # Drawn on its own layer, then narrowed (to 62 % at most) rather than shrunk to fit, so a long
        # tier name keeps its height and stays readable at the plugin's 48 texels.
        f = ImageFont.truetype(str(FONT), px)
        stroke = max(3, round(px / 11))
        w = int(f.getlength(t)) + 4 * stroke
        h = px + 4 * stroke
        layer = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        ld = ImageDraw.Draw(layer)
        ld.text((w / 2, h / 2 + max(2, px // 16)), t, font=f, anchor="mm", fill=(0, 0, 0, 110),
                stroke_width=stroke, stroke_fill=(0, 0, 0, 110))
        ld.text((w / 2, h / 2), t, font=f, anchor="mm", fill=(255, 255, 255, 255),
                stroke_width=stroke, stroke_fill=outline + (255,))
        if w > inner_w:
            k = inner_w / w
            if k < 0.62:
                return text(t, cy, px - 2)
            layer = layer.resize((inner_w, h), Image.Resampling.LANCZOS)
        img.alpha_composite(layer, (round(s / 2 - layer.width / 2), round(cy - h / 2)))

    if division:
        text(label, y0 + 48, 46)
        text(division, y1 - 46, 66)
    else:
        text(label, (y0 + y1) / 2, 52)
    return img


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, default=OUT)
    ap.add_argument("--sheet", type=Path, help="also write a contact sheet of the 19 badges here")
    args = ap.parse_args()
    from PIL import Image, ImageDraw, ImageFont

    args.out.mkdir(parents=True, exist_ok=True)
    made = []
    for name, label, division in badges():
        img = draw(name.split("-")[0], label, division)
        img.save(args.out / f"{name}.png", optimize=True)
        made.append((name, img))
    print(f"{len(made)} badges, {SIZE}x{SIZE}, in {args.out}")
    if args.sheet:
        # Each badge at her texture size (48) and at 2x, the way the plugin sees it, on a dark and a
        # light ground.
        cell, cols = 120, 7
        rows = (len(made) + cols - 1) // cols
        sheet = Image.new("RGBA", (cols * cell, rows * cell * 2), (0, 0, 0, 255))
        font = ImageFont.truetype(str(FONT), 12)
        dr = ImageDraw.Draw(sheet)
        for band, ground in enumerate(((24, 24, 32, 255), (226, 226, 232, 255))):
            dr.rectangle((0, band * rows * cell, cols * cell, (band + 1) * rows * cell), fill=ground)
        for i, (name, img) in enumerate(made):
            for band in (0, 1):
                x, y = (i % cols) * cell, (band * rows + i // cols) * cell
                small = img.resize((48, 48), Image.Resampling.BOX)
                sheet.alpha_composite(small.resize((96, 96), Image.Resampling.NEAREST), (x + 12, y + 4))
                dr.text((x + cell / 2, y + 110), f"{i + 1} {name}", font=font, anchor="mm",
                        fill=(200, 200, 210) if band == 0 else (40, 40, 50))
        sheet.save(args.sheet)
        print(f"contact sheet: {args.sheet}")


if __name__ == "__main__":
    main()
