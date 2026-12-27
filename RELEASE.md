Ridge Racer Type 4 for the New Nintendo 3DS, with stereoscopic 3D on the top screen (3D slider): a work in progress. **No game data is included**, and none of the game's program code: each time it starts, the program reads the code from your own disc image and translates it in memory.

New in this version:

- **Analog steering:** in races the car follows how far you push the Circle Pad. Pressing left or right on the D-pad gives digital steering again, and menus work as before.
- In races the speedometer always stays on the top screen, with the course map and the lap times below. Tapping the bottom screen no longer moves it.

You need:

- a New 3DS, New 3DS XL or New 2DS XL with custom firmware. The original 3DS / 3DS XL / 2DS has not been tested.
- your own disc image of the US version (SLUS-00797) as CUE/BIN, with one 2352-byte track
- `/3ds/dspfirm.cdc` for sound (dumped with DSP1)

Pick one:

- `r4native.cia` puts the game on the HOME menu: install it with FBI
- `r4native.3dsx` starts from the Homebrew Launcher: copy it to `/3ds/r4native/`

Put the CUE and BIN on the SD card as `/roms/psx/R4 - Ridge Racer Type 4 (USA).cue` and `.bin`. If they are anywhere else, write the CUE's full path in `/3ds/r4native/disc.txt`, for example `sdmc:/3ds/r4native/r4.cue`. Every start begins with a few seconds of "Preparing the game from your disc". Saves are kept in `/3ds/r4native/card/`. Updating from v0.1.0: install the new CIA over the old one, and your saves stay.

What has been tested:

- On a New 3DS: a CIA built from this source works well, including analog steering and the bottom screen in races.
- In the Azahar emulator: the program starts, and a Grand Prix race runs with analog steering.

There is no 60 fps mode, and the game has not been played from start to finish. More in the [README](https://github.com/KClough/ridge-racer-type-4-3ds#readme). Please report problems as [GitHub issues](https://github.com/KClough/ridge-racer-type-4-3ds/issues).

An unofficial fan project, not connected to Bandai Namco or Sony.
