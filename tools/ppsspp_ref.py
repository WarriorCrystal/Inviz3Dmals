#!/usr/bin/env python3
"""Reference screenshots from PPSSPP for comparing against the 3DS port.

Drives PPSSPP through its remote debugger (WebSocket, localhost only): replays an
autoinput file in the runtime's format ("start_ms end_ms button_mask" per line, PSP
button bits) and saves the PSP framebuffer every --every seconds.

PPSSPP must run with the remote debugger on a fixed port; this script sets that in
ppsspp.ini (keeping a backup) and starts PPSSPP itself:
  python -I tools/ppsspp_ref.py --iso Game.iso --inputs work/inputs_capture.txt
         --seconds 360 --every 5 --out work/ref
Needs: pip install websocket-client
"""
import argparse
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import time

import websocket
from PIL import Image

PORT = 45679
EXE = r'C:\Program Files\PPSSPP\PPSSPPWindows64.exe'
INI = os.path.join(os.path.expanduser('~'), 'Documents', 'PPSSPP', 'PSP', 'SYSTEM', 'ppsspp.ini')
BITS = {0x1: 'select', 0x8: 'start', 0x10: 'up', 0x20: 'right', 0x40: 'down', 0x80: 'left',
        0x100: 'ltrigger', 0x200: 'rtrigger', 0x1000: 'triangle', 0x2000: 'circle',
        0x4000: 'cross', 0x8000: 'square'}


def set_ini(enable):
    bak = INI + '.portbak'
    if not enable:
        if os.path.exists(bak):
            shutil.copyfile(bak, INI)
            os.remove(bak)
        return
    if not os.path.exists(bak):
        shutil.copyfile(INI, bak)
    s = open(INI, encoding='utf-8').read()
    for k, v in (('RemoteDebuggerOnStartup', 'True'), ('RemoteDebuggerLocal', 'True'),
                 ('RemoteISOPort', str(PORT)), ('SoftwareRenderer', 'True'), ('GraphicsBackend', '0 (OPENGL)')):
        s = re.sub(r'(?m)^%s = .*$' % k, '%s = %s' % (k, v), s)
    open(INI, 'w', encoding='utf-8').write(s)


def load_inputs(path):
    ev = []
    if path:
        for line in open(path):
            p = line.split()
            if len(p) >= 3:
                ev.append((int(p[0]) / 1000.0, int(p[1]) / 1000.0, int(p[2], 16)))
    return ev


class Dbg:
    def __init__(self):
        self.ws = websocket.create_connection('ws://127.0.0.1:%d/debugger' % PORT, timeout=20)
        self.n = 0

    def call(self, event, **kw):
        self.n += 1
        ticket = str(self.n)
        kw.update(event=event, ticket=ticket)
        self.ws.send(json.dumps(kw))
        while True:
            m = json.loads(self.ws.recv())
            # stepping/resume answer with a broadcast event that carries no ticket
            if m.get('ticket') == ticket or m.get('event') in ('error', event):
                return m


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iso', required=True)
    ap.add_argument('--inputs')
    ap.add_argument('--seconds', type=float, default=120)
    ap.add_argument('--every', type=float, default=5)
    ap.add_argument('--out', default='work/ref')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    ev = load_inputs(a.inputs)
    set_ini(True)
    proc = subprocess.Popen([EXE, os.path.abspath(a.iso)])
    try:
        d = None
        for _ in range(60):
            try:
                d = Dbg()
                break
            except Exception:
                time.sleep(0.5)
        if not d:
            sys.exit('no debugger connection on port %d' % PORT)
        t0 = time.time()
        held = 0
        next_shot = a.every
        while True:
            t = time.time() - t0
            if t > a.seconds:
                break
            want = 0
            for s, e, m in ev:
                if s <= t < e:
                    want |= m
            if want != held:
                btn = {BITS[b]: bool(want & b) for b in BITS if (want ^ held) & b}
                d.call('input.buttons.send', buttons=btn)
                held = want
            if t >= next_shot:
                # the software renderer draws into emulated VRAM: read both 8888 buffers
                d.call('cpu.stepping')
                for i, fb in enumerate((0x04000000, 0x04088000)):
                    r = d.call('memory.read', address=fb, size=512 * 272 * 4)
                    if 'base64' not in r:
                        print('read failed:', r)
                        continue
                    raw = base64.b64decode(r['base64'])
                    img = Image.frombytes('RGBA', (512, 272), raw).crop((0, 0, 480, 272))
                    img.convert('RGB').save(os.path.join(a.out, 'ref_%04d_%d.png' % (int(t), i)))
                d.call('cpu.resume')
                next_shot += a.every
            time.sleep(0.02)
    finally:
        proc.terminate()
        try:
            proc.wait(10)
        except Exception:
            proc.kill()
        set_ini(False)


if __name__ == '__main__':
    main()
