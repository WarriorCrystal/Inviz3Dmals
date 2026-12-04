#!/usr/bin/env python3
"""Optional: custom HOME Menu art for the .cia (needs Pillow: pip install pillow).

    python tools/prepare_cia_art.py [--icon icon.png] [--banner logo.png] [--out work/cia_art]

--icon    a square picture. Transparent or rounded corners are filled with the colours
          next to them, so the 48x48 icon has no white or black corners.
          -> <out>/icon_filled.png
--banner  a logo on a plain light background (e.g. white). The background around it is made
          transparent (a fill from the picture's edges, so light areas inside an outlined
          logo stay) and the empty margins are cut off.  -> <out>/banner_logo_cut.png

tools/make_cia.py uses these files when they exist, and otherwise makes the icon and
banner from the game's own ICON0.PNG.
"""
import argparse
import os

from PIL import Image, ImageChops, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def fill_icon(src, dst):
    im = Image.open(src).convert('RGBA')
    W, H = im.size
    px = im.load()
    filled = [[px[x, y][3] > 250 for x in range(W)] for y in range(H)]
    col = [[px[x, y][:3] for x in range(W)] for y in range(H)]
    todo = [(x, y) for y in range(H) for x in range(W) if not filled[y][x]]
    while todo:                         # grow the colours outward, one ring at a time
        new, rest = [], []
        for x, y in todo:
            acc, n = [0, 0, 0], 0
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    xx, yy = x + dx, y + dy
                    if 0 <= xx < W and 0 <= yy < H and filled[yy][xx]:
                        c = col[yy][xx]
                        acc[0] += c[0]; acc[1] += c[1]; acc[2] += c[2]; n += 1
            if n:
                new.append((x, y, (acc[0] // n, acc[1] // n, acc[2] // n)))
            else:
                rest.append((x, y))
        if not new:
            break
        for x, y, c in new:
            col[y][x] = c
            filled[y][x] = True
        todo = rest
    out = Image.new('RGB', (W, H))
    o = out.load()
    for y in range(H):
        for x in range(W):
            a = px[x, y][3]
            if 0 < a <= 250:            # soft edge: its own colour over the extended one
                o[x, y] = tuple((v * a + w * (255 - a)) // 255 for v, w in zip(px[x, y][:3], col[y][x]))
            else:
                o[x, y] = col[y][x] if a == 0 else px[x, y][:3]
    out.save(dst)


def cut_banner(src, dst, light=200):
    im = Image.open(src).convert('RGB')
    W, H = im.size
    lum = im.convert('L')
    mn = ImageChops.darker(ImageChops.darker(im.getchannel(0), im.getchannel(1)), im.getchannel(2))
    cand = mn.point(lambda v: 255 if v > light else 0)
    for x, y in [(0, 0), (W - 1, 0), (0, H - 1), (W - 1, H - 1)]:
        if cand.getpixel((x, y)) == 255:
            ImageDraw.floodfill(cand, (x, y), 128, thresh=0)
    bg = cand.point(lambda v: 255 if v == 128 else 0)
    ring = bg.filter(ImageFilter.MaxFilter(5))      # anti-aliased edge next to the background
    out = Image.new('RGBA', (W, H))
    px, lp, bp, rp, o = im.load(), lum.load(), bg.load(), ring.load(), out.load()
    for y in range(H):
        for x in range(W):
            if bp[x, y]:
                o[x, y] = (0, 0, 0, 0)
            elif rp[x, y] and 255 - lp[x, y] < 200:  # edge pixel: dark outline fading out
                o[x, y] = (0, 0, 0, 255 - lp[x, y])
            else:
                o[x, y] = px[x, y] + (255,)
    box = out.getchannel('A').point(lambda v: 255 if v > 8 else 0).getbbox()
    (out.crop(box) if box else out).save(dst)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--icon')
    ap.add_argument('--banner')
    ap.add_argument('--out', default=os.path.join(ROOT, 'work', 'cia_art'))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    if a.icon:
        fill_icon(a.icon, os.path.join(a.out, 'icon_filled.png'))
        print('wrote', os.path.join(a.out, 'icon_filled.png'))
    if a.banner:
        cut_banner(a.banner, os.path.join(a.out, 'banner_logo_cut.png'))
        print('wrote', os.path.join(a.out, 'banner_logo_cut.png'))


if __name__ == '__main__':
    main()
