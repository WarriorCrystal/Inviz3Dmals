#!/usr/bin/env python3
"""Split a PSP PSMF (.pmf) movie into an H.264 elementary stream and one
ATRAC3plus .at3 (RIFF) file per audio track.

inviZimals movies carry one video stream (0xE0) and up to 13 ATRAC3plus
tracks in private stream 1 (0xBD, sub-stream 0..12), one per language.

Usage: pmf_demux.py <in.pmf> <out_prefix>
  -> <out_prefix>.h264, <out_prefix>.a00.at3, <out_prefix>.a01.at3, ...
"""
import struct, sys

AT3P_GUID = bytes.fromhex('bfaa23e958cb7144a119fffa01e4ce62')
RATES = [32000, 44100, 48000, 88200, 96000, 0, 0, 0]


def demux(d):
    video, audio = bytearray(), {}
    i = struct.unpack_from('>I', d, 8)[0]  # stream data offset
    while i < len(d) - 6:
        if d[i:i + 3] != b'\0\0\1':
            i += 1
            continue
        sid = d[i + 3]
        if sid == 0xBA:  # pack header (MPEG-2): 14 bytes + stuffing
            i += 14 + (d[i + 13] & 7)
            continue
        if sid == 0xB9:
            break
        ln = struct.unpack_from('>H', d, i + 4)[0]
        end = i + 6 + ln
        if sid == 0xE0 or sid == 0xBD:
            p = i + 9 + d[i + 8]  # skip PES header
            if sid == 0xE0:
                video += d[p:end]
            else:
                ch = d[p]
                audio.setdefault(ch, bytearray()).extend(d[p + 4:end])
        i = end
    return bytes(video), {k: bytes(v) for k, v in audio.items()}


def at3p_frames(raw):
    """Strip the 8-byte 0x0FD0 headers -> (frames, frame_size, chans, rate, b2b3)."""
    out, pos, fs, chans, rate, b2, b3 = bytearray(), 0, 0, 0, 0, 0, 0
    while pos + 8 <= len(raw):
        if raw[pos] != 0x0F or raw[pos + 1] != 0xD0:
            pos += 1
            continue
        b2, b3 = raw[pos + 2], raw[pos + 3]
        fs = (((b2 & 3) << 8) | b3) * 8 + 8
        chans = (b2 >> 2) & 7
        rate = RATES[b2 >> 5]
        frame = raw[pos + 8:pos + 8 + fs]
        if len(frame) < fs:
            break
        out += frame
        pos += 8 + fs
    return bytes(out), fs, chans, rate, bytes([b2, b3])


def riff_at3p(frames, fs, chans, rate, b2b3):
    """Wrap raw frames in the same RIFF/WAVEFORMATEXTENSIBLE layout the game's .at3 files use."""
    nch = 2 if chans >= 2 else 1
    mask = 3 if nch == 2 else 4
    fmt = struct.pack('<HHIIHH', 0xFFFE, nch, rate, rate * fs // 2048, fs, 0)
    # cbSize, samples-per-block, channel mask, subformat GUID, then the
    # ATRAC3plus config: version 1 + the two codec-parameter bytes of the frame header
    tail = struct.pack('<HI', 0, mask) + AT3P_GUID + b'\x01\x00' + b2b3 + bytes(8)
    fmt += struct.pack('<H', len(tail)) + tail
    fact = struct.pack('<II', (len(frames) // fs) * 2048, 0)
    body = b'WAVE' + b'fmt ' + struct.pack('<I', len(fmt)) + fmt
    body += b'fact' + struct.pack('<I', len(fact)) + fact
    body += b'data' + struct.pack('<I', len(frames)) + frames
    return b'RIFF' + struct.pack('<I', len(body)) + body


def main():
    src, prefix = sys.argv[1], sys.argv[2]
    video, audio = demux(open(src, 'rb').read())
    open(prefix + '.h264', 'wb').write(video)
    print(f'video: {len(video)} bytes')
    for ch, raw in sorted(audio.items()):
        frames, fs, chans, rate, b2b3 = at3p_frames(raw)
        if not frames:
            print(f'audio {ch}: no ATRAC3plus frames found')
            continue
        open(f'{prefix}.a{ch:02d}.at3', 'wb').write(riff_at3p(frames, fs, chans, rate, b2b3))
        print(f'audio {ch}: {len(frames) // fs} frames, frame={fs}, chans={chans}, rate={rate}')


if __name__ == '__main__':
    main()
