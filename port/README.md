# inviZimals for New Nintendo 3DS (static recompilation)

This folder builds `invizimals.cia` / `invizimals.3dsx`, a native 3DS program made
from your own copy of the PSP game (UCUS-98746). The game's code is translated
ahead of time from PSP MIPS to C. A runtime layer (`runtime/`) stands in for the
PSP system software, graphics, sound, camera and movie player.

No game data is included or produced in shareable form: everything below is
generated from your own `Game.iso` and stays on your machine. **Once built, the
port no longer needs the ISO**: the game data it uses is repacked into the build.

## Two ways to install

**A. `invizimals.cia` (recommended, self-contained).** Install it with FBI (or any
CIA installer). It carries everything: code, game data, music and cutscenes
(about 2.4 GB). It appears on the HOME Menu with the game's own icon and banner.
It runs with the New 3DS settings: 804 MHz, L2 cache, 124 MB memory mode and the
extra cores. On the SD card you only need:

```
sdmc:/3ds/dspfirm.cdc                  DSP firmware, dumped from your console (needed for sound)
```

**B. `invizimals.3dsx` (Homebrew Launcher, for development).** The data sits next to it:

```
sdmc:/3ds/dspfirm.cdc                  DSP firmware (needed for sound)
sdmc:/3ds/invizimals/invizimals.3dsx   the program
sdmc:/3ds/invizimals/game.pak          game data repacked from the ISO (~470 MB)
sdmc:/3ds/invizimals/audio/            converted music and voices (~780 MB, 5,428 files)
sdmc:/3ds/invizimals/movies/           converted cutscenes (~1.1 GB, 38 movies with 13 language tracks)
```
(Everything in `work/romfs/` after the build goes into `sdmc:/3ds/invizimals/`.)
After the first copy, testing a new build means replacing only the 10 MB
`invizimals.3dsx`; `port/sd_3dsx/` holds it in SD card layout. The Homebrew
Launcher runs it inside another app's memory: the first line of `log.txt` after
"game data" says how much it got. If the game runs out of memory there, start the
launcher by title takeover (hold R while starting a game).

Both versions write to `sdmc:/3ds/invizimals/`: `ms0/PSP/SAVEDATA/...` holds your
saves, and `log.txt` the runtime log (the last 64 KB of it), saved when the game is
closed or stops on an error. Send it along with a bug report.

- **Without `dspfirm.cdc`** the game runs silently. Dump it on the console with
  the standard DSP1 homebrew tool.
- `game.pak` keeps the disc's layout but leaves out what the port replaces:
  the original movie streams and ATRAC music (converted instead) and the PSP
  boot code and firmware update (recompiled or not needed). That takes it from
  1.6 GB to 470 MB.

## Building from scratch

`python tools/build_cia.py --iso Game.iso --eboot <decrypted EBOOT>` runs all of these
steps in order (see the top-level README). Step by step:

Tools: devkitPro (3DS: devkitARM, libctru, citro3d), Python 3, ffmpeg, PPSSPP
(only once, to decrypt the EBOOT), makerom + bannertool (for the .cia, in
`C:/devkitPro/tools/extra`).

1. **Decrypt the game code.** In PPSSPP's `ppsspp.ini`, set `[General] DumpFileTypes = 3`
   and boot the game once. Copy `Documents/PPSSPP/PSP/SYSTEM/DUMP/UCUS98746_EBOOT.BIN`
   to `work/eboot.dump`.
2. **Recompile it to C:**
   `python -I tools/recomp/main.py work/eboot.dump port/gen`
   (writes `port/gen/*.c` and `port/data/image.bin`).
3. **Build:** in devkitPro's MSYS2 shell,
   `cd port && make -j8`  → `invizimals.3dsx` and `invizimals.elf` (release).
   `make -j8 DEV=1` → `invizimals_dev.3dsx`, the development build: log console on
   the bottom screen, `log.txt` written as it goes, and the testing aids below.
4. **Convert audio and movies** (needs the extracted archive from `tools/fpak_extract.py`):
   ```
   python -I tools/fpak_extract.py <iso>/PSP_GAME/USRDIR/data.mpak work/mpak
   python -I tools/convert_audio.py  work/mpak               work/audio
   python -I tools/convert_movies.py <iso>/PSP_GAME/USRDIR    work/movies
   ```
5. **Repack the game data** (after this the ISO is not needed):
   `python -I tools/make_pack.py Game.iso work/romfs --audio work/audio --movies work/movies`
6. **Make the .cia:** `python -I tools/make_cia.py` → `port/invizimals.cia`
   (icon, banner and banner jingle are made from the game's own ICON0 and SND0).

## Controls

| 3DS | PSP |
|-----|-----|
| B / A / Y / X | Cross / Circle / Square / Triangle (same positions) |
| D-pad, Circle Pad | D-pad, analog stick |
| L / R (also ZL / ZR) | L / R |
| START / SELECT | START / SELECT |
| L + R + START + SELECT | quit |

The outer camera stands in for the PSP camera. As in the original, you scan for
creatures by pointing it at strongly coloured surfaces (the game plays a
"hot/cold" sound as you get close). Trapping and battles need the game's
square **trap card** in view of the camera; keep it well lit and fully in frame.

## Status

- Plays on a real New 3DS: menus, name entry (3DS keyboard), saves, cutscenes,
  music, sound, microphone, the camera scanner, trapping with the trap card and
  AR battles, the HOME menu and closing the game.
- Battles draw on a second CPU core alongside the game (New 3DS only).
- The bottom screen shows the game's menu artwork under a bar with the time,
  date and battery level.
- Other PSP message dialogs auto-confirm.

## Testing aids

Development build only (`make DEV=1`). Put these in `sdmc:/3ds/invizimals/`:
- `debug.txt`: `shots 150` saves screenshots every 150 frames, `texcheck 1`
  records decoded textures for `tools/texcheck.py`, `trace <frame>` dumps
  every draw call of one frame, `prof 1` adds per-call timing to the log's
  status lines, `skincheck 1` checks the fast 3D-model vertex path against the
  generic one. For hunting rendering bugs: `tracetex <decimal address>` and
  `traceafter <frames>` trace one frame a set time after a texture is first
  used; `drawsweep <frame>` cuts each frame's draw count step by step;
  `vwatchval <decimal value>` logs VFPU stores of one 32-bit value with their
  guest PC; `gedefer 1` queues display lists until a sync, as the PSP does.
  `tracecam 1` traces `traceafter` frames after the camera starts and
  `shotburst N` saves a screenshot every frame for N frames from the traced
  frame. `rangecull 0` and `rtt 0` turn off PSP range culling and
  render-to-texture. `seallog 1` logs the seal mini-game quads; `autoseal N`
  presses X when the two seal copies are within N degrees (test runs only).
  `sliverlog 1` logs long, very thin triangles (and the matrices for the
  light-ray texture) to track down flickering slivers. `micgain N` sets the
  microphone gain (0-119, default 28). `fakehome N` replays a HOME-menu round trip N seconds in
  (Azahar cannot open the HOME menu); with `pregall 1` it also writes back every
  restorable GPU register after it. `pregs 1` reads GPU registers back around HOME and
  logs the differences (off by default: a full-range read froze a console). `zflat 0`
  keeps the game's junk z in through-mode draws without depth test (default: z = 0, the fix
  for the WARNING screen breaking after HOME; confirmed on hardware). `quitafter N` leaves through the normal
  exit path after N seconds, to test the shutdown in Azahar. `bottomui 1` shows the release build's bottom screen instead of the log console. `geasync 0` runs GE display
  lists when they are enqueued, on the game's thread (default: on a worker thread on core 2,
  alongside the game; faster battles).
- Seeing the game in PPSSPP for comparison: `python tools/ppsspp_ref.py --iso
  Game.iso --inputs <autoinput file> --seconds 120 --every 5 --out work/ref`
  saves PPSSPP's framebuffer every few seconds while replaying the same input
  (needs `pip install websocket-client`; it edits ppsspp.ini and restores it).
- `camfeed.izmv`: replaces the camera with a scripted image sequence
  (`tools/make_camfeed.py`), for testing the AR modes in an emulator.
- `autoinput.txt`: scripted button presses, one per line as
  `from_ms to_ms psp_buttons_hex` (4000 = Cross), up to 256 lines.
- `audiodump.on`: records 90 s of mixed audio to `audio_dump.raw`.

`tools/verify_run.ps1` builds the program, runs it in Azahar with scripted
input, and checks every texture against the game files.
