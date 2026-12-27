# Ridge Racer Type 4 on the New Nintendo 3DS and the RG DS Plus

Your own copy of the PlayStation game as a native New 3DS program, with stereoscopic 3D, or as one for the Anbernic
RG DS Plus at its full 1024x768. It is a work in progress and has not been played from start to finish.

**This repository contains no game code and no game data.** The New 3DS program doesn't either: each time it starts, it
reads the game's code from your disc image and translates it to ARM code in memory (`runtime/xlate.c`). For the RG DS
Plus, `tools/lift.py` translates the code on your disc into C on your own computer, and **that program contains the game's
code: do not share it.** The same goes for the `gen/` and `data/disc/` folders.

On a New 3DS, races run at the game's full speed (30 pictures a second), with music, sound effects, memory card saves
and the 3D slider. On the RG DS Plus the 3D scenes held full speed in
the one session measured so far: see [its section](#rg-ds-plus).

## What you need

- Your own disc image of the US version (SLUS-00797) as CUE/BIN, with one 2352-byte track.
- A New 3DS, New 3DS XL or New 2DS XL, with custom firmware and the Homebrew Launcher.
- `/3ds/dspfirm.cdc` on the SD card (dumped with DSP1), for sound.

## Building

The program is built without a disc. You need devkitPro's `3ds-dev` packages with a recent GCC (GCC 16 is tested), Python 3, Perl
and [makerom](https://github.com/3DSGuy/Project_CTR):

```sh
git clone --recursive https://github.com/KClough/ridge-racer-type-4-3ds.git
cd ridge-racer-type-4-3ds
export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM
cia/build.sh
```

This writes `r4native.cia` and `r4native.3dsx` to `out-3ds/`. GitHub Actions does the same for every push to `main`. For the
`.3dsx` alone, `make -f Makefile.3ds -j8` is enough and needs no makerom.

`tools/extract.py` and `tools/lift.py` make the C version of the code (`gen/`), which the RG DS Plus build and the test build
for macOS (plain `make`, writes pictures instead of opening a window) use. `tools/mkmeta.py` makes the translator's list of
function addresses, `runtime/xlate_meta.inc`.

## Running it

Download `r4native.cia` or `r4native.3dsx` from the [releases](https://github.com/KClough/ridge-racer-type-4-3ds/releases), or build them as above. Install `r4native.cia` with FBI, or put `r4native.3dsx` in `/3ds/r4native/` on the SD card for the Homebrew Launcher. The CUE
and BIN go anywhere on the card. If the CUE is not
`/roms/psx/R4 - Ridge Racer Type 4 (USA).cue`, write its full path in `/3ds/r4native/disc.txt`, for example
`sdmc:/3ds/r4native/r4.cue`. Saves are kept in `/3ds/r4native/card/`.
Every start begins with a few seconds of "Preparing the game from your disc".

The buttons lie as on the PlayStation's pad: B is cross, A circle, Y square, X triangle.
In races the Circle Pad steers by how far you push it, like a DualShock's left stick, and pressing left or right on
the D-pad gives digital steering again; in menus it works as the D-pad. Races fill the wide top screen; menus stay
4:3. In a race the bottom screen shows the lap times and the course map at twice its size; the speedometer stays on
the top screen.

For timings, create an empty file `/3ds/r4native/test/profile`: the game then writes `trace.txt` and `log.txt` next to
it. Leave it off for normal play, since writes to a large SD card can stall for a second or two.

## RG DS Plus

<p>
  <img src="https://img.shields.io/badge/tested%20on-RG%20DS%20Plus%20only-ffce5f?labelColor=1f3b47" alt="Tested only on the Anbernic RG DS Plus">
  <a href="https://github.com/Bananalinux/BananaLinux"><img src="https://img.shields.io/badge/BananaOS-tested%20on%200.8-ffce5f?labelColor=1f3b47" alt="Tested on BananaOS 0.8"></a>
  <a href="#rg-ds-plus"><img src="https://img.shields.io/badge/install-one%20script%20from%20your%20disc-ffce5f?labelColor=1f3b47" alt="No download: one script builds it from your own disc"></a>
  <img src="https://img.shields.io/badge/status-work%20in%20progress-ffce5f?labelColor=1f3b47" alt="Work in progress">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-ffce5f?labelColor=1f3b47" alt="License: MIT"></a>
</p>

The same game, translated to C, with an OpenGL ES 3 renderer, on the top screen at 1024x768: filtered, perspective-correct
textures, sound and memory card saves. It was made for [BananaOS](https://github.com/Bananalinux/BananaLinux); other
systems are untested.

There is no download: the program is made from your own disc. You need Git, Python 3, Docker (it builds in an arm64
container, with its own SDL 3) and the same disc image as CUE and BIN. One script does everything:

```sh
git clone https://github.com/KClough/ridge-racer-type-4-3ds.git
cd ridge-racer-type-4-3ds
tools/make-rgds.sh "R4 - Ridge Racer Type 4 (USA).cue"
```

It reads the disc, translates its code, builds the program, copies your CUE and BIN in, and makes
`out-rgds/r4-rgds-for-your-card.zip`. Unzip it at the top of the SD card that holds BananaOS (the one with the `roms`
folder in it). If the game is not in Ports, restart the handheld. **Like everything built here, it contains the game's
code: don't share it.** When updating, keep the card's `r4native/card/` and `r4native/r4.cfg`.

The steps it runs are `tools/extract.py`, `tools/lift.py` and `tools/build-rgds.sh`, which writes `out-rgds/`. Saves are kept in `r4native/card/`, settings are in `r4native/r4.cfg`,
and `r4native/log.txt` has timings.

The buttons lie as on the PlayStation's pad. In races the stick steers by how far you push it; left or right on the D-pad
gives digital steering again. Holding Select and Start for half a second quits.

## Known gaps

- It hasn't been tested on an original 3DS.
- There is no 60 fps mode.
- On the RG DS Plus, saving and loading pass a test on the computer but aren't confirmed on the handheld, the bottom
  screen stays dark, and antialiasing (`aa` in `r4.cfg`) is untested.

## Thanks

- [wipeout-xl-rewrite](https://github.com/Yash-Singh1/wipeout-xl-rewrite): the graphics, sound and disc layers started
  from it (a submodule here).
- [PSXRecomp](https://github.com/omegakatana92/RidgeRacer4Recomp), through RidgeRacer4Recomp: the list of function
  addresses in `data/functions.txt`.
- [psx_psyq_signatures](https://github.com/lab313ru/psx_psyq_signatures): the library function names in `data/hle.txt`.
- [psx-spx](https://psx-spx.consoledev.net/): the hardware documentation.

An unofficial fan project, not connected to Bandai Namco or Sony. License: [MIT](LICENSE) for the code written for this
project; see the file for what it does not cover.
