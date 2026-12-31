Klonoa 2: Lunatea's Veil for Windows, @VERSION@

The PlayStation 2 game as a Windows program. It needs your own disc image (.iso or .chd) of the USA release, SLUS-20151: no file of
the disc is in this download. Other versions of the game do not work.

With RecompLauncher: pick your disc image and press Set Up, then Play.
Without it: unpack this folder somewhere you can write, drop your disc image onto Klonoa2.exe, and from then on start Klonoa2.exe.
The image becomes game\disc.iso (no extra space on the same drive); saves, keys.ini and logs are in the folder "data". Your saves are on the memory card file data\saves\card.ps2.

This is an early version: only the start of the game, up to and including part of the first level, has been tested.
The left stick of a controller works as the D-pad. The picture is 16:9; F1 switches it to the console's 4:3.
F1 opens the settings, F11 switches full screen.
You need Windows 10 or 11 (64-bit), a processor with AVX2 (Intel Core from 2013, most AMD from 2015) and a graphics card
with Direct3D 11.

Source and license
This program is under the GNU GPL, version 3 (LICENSE.txt); parts of others are named in the folder licenses. It was built from
  @REPO@/tree/@COMMIT@
with scripts/make_release.sh. The game's code in it was translated from the disc by the recompiler in that source. To build it
yourself from your own disc image, download that source and run: bash scripts/make_release.sh @VERSION@ <your disc image>

This is a fan project. It is not made or approved by the owners of the game.
