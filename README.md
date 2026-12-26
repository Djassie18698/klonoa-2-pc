# Splashdown: Rides Gone Wild, PC port (work in progress)

An unofficial native PC port of *Splashdown: Rides Gone Wild* (PS2, 2003, USA version SLUS-20686), built from your own
copy of the game. The game's PS2 code is translated to C++ and compiled for x86-64, and the PS2 hardware around it is
being replaced by PC code one layer at a time: renderer, sound, files, controller, saving. The game stays playable after
every step.

**This repository contains no game code and no game data.** You need your own disc. Nothing here runs without it.

![Port progress](assets/sd2-progress.svg)

**It is not finished.** The percentage counts how many of the PS2's parts have been replaced and how much of the game
has been played and checked. It is a count of parts, not of the hours of work left: the parts that remain are the hard
ones.

## Where each part stands

<!-- progress:start -->
| Part | Done | | Where it stands |
|---|---:|---|---|
| Game code | 100% | `██████████` | The main processor's code is translated to C++ and compiled for x86-64. Nothing is interpreted. |
| File loading | 100% | `██████████` | Game data loads from a plain folder through PC code (1506 reads in a boot-to-race run). |
| Controller | 100% | `██████████` | PC code answers the game's pad calls. Rumble only tried with a virtual controller. |
| Saving | 100% | `██████████` | Saves are plain files in a folder. Format, save, overwrite and reload tested. Old memory card files can be imported. |
| Second processor (IOP) | 100% | `██████████` | None of the game's six PS2 modules are loaded. The emulated IOP runs 0 cycles of module code. |
| Sound | 95% | `██████████` | Own sound engine, matches the emulated chip in the compared scenes. The echo effect is not ported; menu music after quitting a race starts about 0.15 s late. |
| Renderer | 85% | `████████░░` | Direct3D 11 renderer made for this game, 2x to 4x resolution, 60 fps. It still takes PS2-style draw commands. Some overlapping transparent shapes blend slightly wrong. |
| Vertex programs (VU1) | 5% | `░░░░░░░░░░` | 2 of about 25 modules rewritten as PC code (off by default). The rest, the water among them, run as translated PS2 vector-unit code. |
| Films | 0% | `░░░░░░░░░░` | Still played through the emulated PS2 film decoder. |
| Runs without a disc image | 0% | `░░░░░░░░░░` | Films and streamed music are still read from the disc image. |
| Played and checked | 5% | `░░░░░░░░░░` | Menus, films and arcade races on two tracks, mostly by scripted runs. Career, Versus and most tracks are not played yet. |
| **Total** | **63%** | `██████░░░░` | Plain average of the rows above. |
<!-- progress:end -->

The numbers come from [`port/splashdown2/progress.json`](port/splashdown2/progress.json);
`python scripts/sd2_progress.py` redraws the bar and this table.

## What works today

- Boot, intro films, menus and arcade races, at 60 fps in a window at three times the PS2's resolution, 16:9.
- Sound, file loading, controller input and saving all run as PC code; the PS2's second processor has nothing left to do.
- Two renderers: the Direct3D 11 one written for this game (`PS2_GS=native`) and PCSX2's (`PS2_GS=pcsx2`) as a fallback.

## What does not

- The vertex programs (the water above all) are still translated PS2 vector-unit code, not PC shaders.
- Films go through the emulated PS2 film decoder, and films and music still need the disc image.
- Most of the game has not been played on the port yet: Career, Versus and most tracks.
- Windows only so far.

## Building it

You need Windows 10 or 11, your own dump of the US disc as an ISO, and Git Bash. The tools are downloaded by the setup
script.

```sh
bash scripts/setup.sh --native-only
bash scripts/port.sh splashdown2 /path/to/your/disc.iso --native-only --no-explore
```

Then start `build/native-splashdown2/ps2run.exe` as described in
[README-ps2-native-recomp.md](README-ps2-native-recomp.md). The game-specific code is in
[`port/splashdown2/`](port/splashdown2); the switch `PS2_NATIVE` turns the native parts on and off by group
(`files`, `pad`, `sound`, `card`), `PS2_NATIVE_DISC` names the folder with the extracted disc.

## Credits and licence

Built on [ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp) by exoteric33 (GPL-3.0), which builds on
[ps2-web-recomp](https://github.com/snuri00/ps2-web-recomp) by Samir Nuri (MIT), and uses PCSX2's renderer. Its original
README is kept as [README-ps2-native-recomp.md](README-ps2-native-recomp.md). This port is GPL-3.0 as well; see
[LICENSE](LICENSE) and [NOTICE.txt](NOTICE.txt).

*Splashdown* is a trademark of its owners. This project is not affiliated with or endorsed by them, and it ships none of
their code, art or sound.
