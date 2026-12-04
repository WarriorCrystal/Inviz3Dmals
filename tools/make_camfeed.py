#!/usr/bin/env python3
"""Make a scripted test camera feed (camfeed.izmv) for the 3DS runtime.

Put the output at sdmc:/3ds/invizimals/camfeed.izmv and the runtime uses it in
place of the camera (it loops). That makes AR scenes testable in an emulator
whose camera can only show a still image.

  python -I tools/make_camfeed.py <out.izmv> "<segment>;<segment>;..."

segment = comma-separated key=value, e.g.
  dur=8,bg=d8b440,trap=1,scale=0.45,wave=0,shake=0
  dur    seconds
  bg     surface colour (hex RGB); the surface gets a paper/wood-like texture
  trap   1 = the trap card (the game's own trap art, work/png or decoded from
         work/mpak/base_effects/trap.ptex) lies on the surface
  scale  card size relative to the frame height
  wave   1 = a hand sweeps over the card (for "wave your hand" moves)
  shake  1 = strong side-to-side camera shake (for "shake your PSP" moves)
Hand-held jitter and sensor noise are always added.
"""
import io
import math
import os
import struct
import subprocess
import sys

import numpy as np
from PIL import Image, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W, H, FPS = 480, 272, 15


def trap_card():
    src = os.path.join(ROOT, 'work', 'mpak', 'base_effects', 'trap.ptex')
    out = os.path.join(ROOT, 'work', 'preview', 'trap_card.png')
    if not os.path.exists(out):
        tmp = os.path.join(ROOT, 'work', 'preview', 'trap_dec')
        subprocess.run([sys.executable, '-I', os.path.join(ROOT, 'tools', 'ptex.py'), src, tmp], check=True)
        for dp, _, fn in os.walk(tmp):
            for f in fn:
                if f.endswith('.png'):
                    Image.open(os.path.join(dp, f)).convert('RGB').save(out)
    card = Image.open(out).convert('RGB')
    # printed card: white margin around the art
    m = card.width // 12
    framed = Image.new('RGB', (card.width + 2 * m, card.height + 2 * m), (235, 235, 230))
    framed.paste(card, (m, m))
    return framed


def surface(rgb, rng):
    base = np.zeros((H * 2, W * 2, 3), np.float32) + np.array(rgb, np.float32)
    grain = rng.normal(0, 1, (H * 2 // 8, W * 2 // 8)).astype(np.float32)
    grain = np.array(Image.fromarray(((grain + 4) * 32).clip(0, 255).astype(np.uint8)).resize((W * 2, H * 2), Image.BICUBIC), np.float32) / 32 - 4
    streak = np.sin(np.linspace(0, 40, W * 2))[None, :] * 4
    light = np.linspace(1.08, 0.88, H * 2)[:, None]
    img = (base + grain[..., None] * 6 + streak[..., None]) * light[..., None]
    return img.clip(0, 255)


def main():
    out, spec = sys.argv[1], sys.argv[2]
    rng = np.random.default_rng(1)
    card = None
    frames = []
    t_all = 0
    for seg in spec.split(';'):
        p = dict(kv.split('=') for kv in seg.split(',') if kv)
        dur = float(p.get('dur', 5))
        bg = tuple(int(p.get('bg', 'a0a0a0')[i:i + 2], 16) for i in (0, 2, 4))
        base = surface(bg, rng)
        if p.get('trap', '0') == '1':
            card = card or trap_card()
            s = int(H * float(p.get('scale', 0.45)))
            c = card.resize((s, s), Image.LANCZOS)
            pil = Image.fromarray(base.astype(np.uint8))
            # slight perspective: card lying on the table, seen from above at an angle
            c = c.transform((s, s), Image.PERSPECTIVE, (1, 0.08, -s * 0.04, 0, 1.05, 0, 0, 0.0002), Image.BICUBIC,
                            fillcolor=None)
            mask = Image.new('L', (s, s), 255).transform((s, s), Image.PERSPECTIVE,
                                                       (1, 0.08, -s * 0.04, 0, 1.05, 0, 0, 0.0002), Image.BICUBIC)
            pil.paste(c, (W - s // 2, H - s // 2), mask)
            base = np.array(pil, np.float32)
        wave, shake = p.get('wave', '0') == '1', p.get('shake', '0') == '1'
        n = int(dur * FPS)
        for i in range(n):
            t = (t_all + i) / FPS
            dx = 6 * math.sin(t * 1.3) + 3 * math.sin(t * 3.7)
            dy = 4 * math.sin(t * 1.7 + 1) + 2 * math.sin(t * 4.1)
            if shake:
                dx += 70 * math.sin(t * 2 * math.pi * 2.5)
            x0, y0 = int(W / 2 + dx), int(H / 2 + dy)
            f = base[y0:y0 + H, x0:x0 + W].copy()
            if wave:
                hx = (math.sin(t * 2 * math.pi * 1.2) * 0.8 + 0.5) * W
                yy, xx = np.mgrid[0:H, 0:W]
                hand = ((xx - hx) / 70) ** 2 + ((yy - H * 0.55) / 150) ** 2 < 1
                f[hand] = f[hand] * 0.25 + np.array([200, 150, 120]) * 0.55
            f += rng.normal(0, 3.5, f.shape)
            img = Image.fromarray(f.clip(0, 255).astype(np.uint8))
            if shake:
                img = img.filter(ImageFilter.BoxBlur(2))
            b = io.BytesIO()
            img.save(b, 'JPEG', quality=85, subsampling=2, optimize=False, progressive=False)
            frames.append(b.getvalue())
        t_all += n
    offs, pos = [], 4 * 8 + 4 * (len(frames) + 1)
    for fr in frames:
        offs.append(pos)
        pos += len(fr)
    offs.append(pos)
    with open(out, 'wb') as o:
        o.write(b'IZMV' + struct.pack('<7I', 1, W, H, FPS, 1, len(frames), len(frames)))
        o.write(struct.pack(f'<{len(offs)}I', *offs))
        for fr in frames:
            o.write(fr)
    print(f'{out}: {len(frames)} frames, {pos / 1e6:.1f} MB')


if __name__ == '__main__':
    main()
