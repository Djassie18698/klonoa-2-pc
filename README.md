# Klonoa 2: Lunatea's Veil, PC recompilation (early work in progress)

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

An unofficial static recompilation of *Klonoa 2: Lunatea's Veil* (PS2, 2001, USA version SLUS-20151) for Windows.
**You give it the ISO of your own disc**: the game's PS2 code is translated to C++ and compiled for x86-64, and the PS2
hardware around it is provided by PC code.

**This repository contains no game code and no game data.** The release download is the ready-built program: it has the
translated code of the game in it, but no file of the disc. You need your own disc image to play.

It is built with [ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp).

## What works today

Checked with scripted runs, **not yet played through by hand**:

- Boot, logo, the 3D intro, title screen, making a save file, saving and loading, options.
- The opening cutscenes.
- Part of the first level, Sea of Tears: running, jumping, gems, enemies, damage, losing a life, pause.
- Full speed there (60 pictures per second), at 1x to 6x the PS2's resolution with PCSX2's renderer.
  v0.1.0 could fall below full speed on slower processors wherever there is open water (level 1, the storm cutscene). That is fixed in v0.1.1.
- A 16:9 picture that shows more at the sides, on by default. F1 switches between 16:9 and 4:3 while playing. (New in v0.1.1.)
- The save menu and entering a level no longer stumble: the graphics shaders are made when the game starts, not while you play. In v0.1.1 that
  could make the save menu jittery and break the music for a moment, as on entering level 2. (New in v0.1.2.)
- Controllers: the game itself reads only the D-pad, so the left stick presses the D-pad as well.

## What is not done or not checked

- **Everything after the first part of the first level.** It may work, or stop.
- Sound has only been checked by numbers, not by ear: the music of 40 areas, levels 1 to 3 among them, was compared with the disc.
- In 16:9 the flat parts of the picture (letters, menus, text boxes) are stretched. Levels after the first are not checked in 16:9. The intro
  shows a black patch at the left edge for about 10 pictures, where the game has no sky.
- Windows only. Only the US disc (SLUS-20151) is supported.

## Installing it with RecompLauncher

The release download works with [RecompLauncher](https://recomplauncher.com): pick your own disc image of the USA version
(SLUS-20151, `.iso` or `.chd`), press Set Up, then Play. The setup checks the image and keeps it with the game. The
resolution, the window and the renderer can be set on the game's page.

Without the launcher: unpack the zip, drop your disc image onto `Klonoa2.exe`, and start `Klonoa2.exe` from then on.
Saves and settings are in the folder `data` next to it; the memory card is `data\saves\card.ps2`. You need Windows 10 or
11 (64-bit), a processor with AVX2 and a graphics card with Direct3D 11. F1 opens the settings, F11 switches full screen.

## Building it yourself

On Windows in Git Bash, with your own disc image:

```
bash scripts/port.sh klonoa2 <your disc image> --native-only
```

then start `Play Klonoa 2.cmd`. `bash scripts/make_release.sh v0.1.2 <your disc image>` makes the release zip.
The vector unit programs the game loads while it runs are recorded in `games/klonoa2/vu0` as you play and compiled in by the
next build. The released program was also given function start addresses (`games/klonoa2/entries.txt`, optional) worked out
with the symbol list of the [Klonoa 2 decompilation](https://github.com/SalustLab/klonoa2_decomp). That list is not included.

The graphics shaders the game needs are made before the first picture from a list, `port/klonoa2/gs_pipelines.cpp`, so that no scene stops for
one. To extend it: play with `PS2_GS_PIPELINES=rec.bin` set, then run `python3 scripts/gs_pipelines.py klonoa2 rec.bin` and build again.

## License

GNU GPL version 3 (`LICENSE`); parts under other licenses are named in `NOTICE.txt` and `licenses/`.
This is a fan project. It is not made or approved by the owners of the game. Klonoa is a trademark of Bandai Namco
Entertainment Inc.
