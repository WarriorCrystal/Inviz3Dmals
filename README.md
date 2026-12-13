# inviZimals: New Nintendo 3DS Port

An unofficial port of the PSP game **inviZimals** (UCUS-98746, North America) to the
**New Nintendo 3DS**. It runs natively on the console: no emulator.

This repository contains **no game code, data or artwork**. It contains the tools that
build an installable `.cia` from **your own copy** of the game.

> **Why?** I was bored and have no PSP.

## Which consoles

**New Nintendo 3DS, New 3DS XL and New 2DS XL only.**

The port relies on the "New" models' extra power:
- the 804 MHz CPU mode with L2 cache;
- the extra CPU cores, one of which renders the game's graphics alongside the game itself;
- the larger memory mode.

The original 3DS, 3DS XL and 2DS are far slower, and it is very unlikely the game is
playable on them, if it starts at all. They are not supported.

## What works

- Menus, name entry (with the 3DS keyboard) and saving.
- Cutscenes, music, voices and sound effects.
- The augmented-reality parts. The 3DS's outer camera stands in for the PSP camera, so you
  can scan for inviZimals, use the trap card to capture them, and fight AR battles.
- The microphone.
- The HOME Menu (suspend and resume) and closing the game.
- The bottom screen shows the game's artwork with the time, date and battery level.

Known limits:
- So far there's crashes in different parts of the game depending on each playthrough, will be further looked into in the future. Any PRs and contributions are appreciated.
- Battles can run below full speed.
- PSP message dialogs other than name entry confirm themselves.
- Only the North American release (UCUS-98746) has been tested.

## How it works

- A **static recompiler** (`tools/recomp`) translates the game's PSP code (MIPS Allegrex
  with the VFPU vector unit) into C. That C is compiled for the 3DS together with a
  runtime (`port/runtime`).
- The runtime re-implements the parts of the PSP system software the game uses:
  threads, files, saves, audio, the camera, movies and so on.
- The PSP's GE graphics commands are translated to the 3DS GPU through citro3d.
- Music, voices and cutscenes are converted once, at build time, into formats the 3DS can
  play cheaply.
- The game data is repacked into the `.cia`, so the disc image is not needed after the
  build.

The technical details and testing aids are in [port/README.md](port/README.md).

## Building the .cia

### You need

- **Your own disc image** of inviZimals (UCUS-98746) as an ISO. Dump your own UMD;
  nothing here helps you obtain the game.
- **PPSSPP**, once, to decrypt the game's code (see step 1).
- **Python 3.8+** and **ffmpeg** (with `ffprobe`) on your PATH.
- **devkitPro** with 3DS development (devkitARM, libctru, citro3d):
  https://devkitpro.org/wiki/Getting_Started
- **makerom** ([Project_CTR](https://github.com/3DSGuy/Project_CTR)) and
  **bannertool** on your PATH, or placed in `tools/`.
- About 6 GB of free disk space.

### Steps

1. **Decrypt the game code.** The PSP's EBOOT is encrypted; PPSSPP can write out the
   decrypted copy:
   - In PPSSPP's `ppsspp.ini`, under `[General]`, set `DumpFileTypes = 3`.
   - Start the game once in PPSSPP.
   - The decrypted file is `Documents/PPSSPP/PSP/SYSTEM/DUMP/UCUS98746_EBOOT.BIN`
     (under PPSSPP's memstick folder).
2. **Build:**
   ```
   python tools/build_cia.py --iso path/to/Game.iso --eboot path/to/UCUS98746_EBOOT.BIN
   ```
   The script does everything else:
   - recompiles the game code and builds the 3DS program;
   - converts the audio and the cutscenes;
   - repacks the game data;
   - packages `port/invizimals.cia` (about 2.4 GB).

   The first run takes a while, mostly for the audio and movie conversion. If it is
   interrupted, run it again: finished steps are skipped.

Everything the build produces (`port/gen`, `port/data`, `work/`, the `.cia`) is made from
the game. **Keep it to yourself; do not share it.**

### Optional: your own HOME Menu icon and banner

By default the icon and banner come from the game's own PSP menu icon. To use your own
pictures (needs `pip install pillow`):

```
python tools/prepare_cia_art.py --icon my_icon.png --banner my_logo.png
```

Then build again. The tool fills transparent icon corners with the nearby colours, and
removes the plain background around the banner logo.

## Installing

You need a 3DS with custom firmware (for example [Luma3DS](https://github.com/LumaTeam/Luma3DS))
and **FBI**.

1. Copy `invizimals.cia` to the SD card, for example into `/cias/`.
2. In FBI, open the SD card, select the file and install it.
   ("Install and delete CIA" frees the space afterwards.)
3. **For sound**, the console needs its DSP firmware dump at `sdmc:/3ds/dspfirm.cdc`. Make it
   once with the DSP1 homebrew. Without it the game runs silently.

Saves and the log go to `sdmc:/3ds/invizimals/`. Saves are in `ms0/PSP/SAVEDATA/`, and
`log.txt` is written when the game closes. Send `log.txt` along with a bug report.

## Controls

| 3DS | PSP |
|-----|-----|
| B / A / Y / X | Cross / Circle / Square / Triangle (same positions) |
| D-pad, Circle Pad | D-pad, analog stick |
| L / R (also ZL / ZR) | L / R |
| START / SELECT | START / SELECT |
| L + R + START + SELECT | quit |

You scan for creatures by pointing the outer camera at strongly coloured surfaces. The
game plays a "hot/cold" sound as you get close. Trapping and battles need the game's square
**trap card** in front of the camera: keep it well lit and fully in frame.

## Development

`make DEV=1` in `port/` builds `invizimals_dev.3dsx`, a development build with:
- a log console on the bottom screen;
- the test aids: debug options, scripted input, and a scripted camera feed for emulators.

`tools/verify_run.ps1` builds it, runs it in the Azahar emulator, and checks every texture
the game decodes against the game files. See [port/README.md](port/README.md).

## Credits

- [devkitPro](https://devkitpro.org/): devkitARM, libctru and citro3d.
- [PPSSPP](https://www.ppsspp.org/): its documented PSP behaviour was the reference for
  much of the runtime (re-implemented here, not copied). It is also used once to decrypt
  the game code.
- [FFmpeg](https://ffmpeg.org/), for the audio and movie conversion.
- makerom (Project_CTR) and bannertool, for the `.cia`.
- FBI, for installing it.

## Legal

This is an unofficial fan project. It is **not affiliated with, endorsed by, or connected
to** Sony Interactive Entertainment, Novarama, or Nintendo.

inviZimals is a trademark of Sony Interactive Entertainment Europe; the game was developed
by Novarama. Nintendo 3DS is a trademark of Nintendo. All other trademarks belong to their
owners.

This repository contains no part of the game. You must own a legitimate copy and supply it
yourself. Do not ask for, or share, game files or built `.cia` files.

The code in this repository is released under the [MIT License](LICENSE). The license does
not extend to the game or to anything the tools produce from it.
