# Devil Summoner 3DS

Play the Sega Saturn game *Shin Megami Tensei: Devil Summoner* (1995) on a Nintendo 3DS, from **your own copy of the disc**.
The app runs the game's own program on the 3DS and stands in for the Saturn's hardware.

> **DISCLAIMER!!! THIS PROJECT WAS MADE USING AI!**
> The English translation was also made with AI!!!

**You need your own disc image.** This app contains nothing from the game: no pictures, music, text or code. Without your disc image
it does nothing. This project does not help you find, download or share game files.
It is an unofficial fan project, **not made by, affiliated with or endorsed by Atlus or Sega**.

## What works
- The game boots from your disc and plays: movies, story scenes, town map, 3D areas, battles, saving and loading.
- Sound, with the game's own echo (reverb).
- A touch menu on the bottom screen, drawn with the game's own letters and windows from your disc: party overview, three save states
  with pictures, picture size and borders, menu colors, button setup, load speed, fast forward.

**This is a test build.** It has been played on a New 3DS, where it mostly runs at the Saturn's full speed, with some slow moments. Later parts of the
game are less tested. On the older 3DS and 2DS models it is much slower, and that version has not been tested on a real console.

## What you need
1. A 3DS or 2DS with custom firmware (Luma3DS), system version 9.0 or newer. A New 3DS or New 2DS XL is strongly recommended.
2. A backup of your own disc: the "Track 1" `.bin` file (MODE1/2352). For English text, apply the
   [English patch by Janos42us](https://github.com/Janos42us/SMT-DS-Saturn-EN-Patch) to it first. The patch is a separate project and is not included here.
3. For sound: `sdmc:/3ds/dspfirm.cdc`. Most modded consoles already have it; otherwise make it with the "DSP1" homebrew app.

## Installing
Download the zip from [Releases](https://github.com/DXstarman/DevilSummoner3DS/releases).

| File | For |
|---|---|
| `ds3ds_new3ds.cia` | New 3DS / New 2DS XL, starts from the HOME Menu (install it with a title manager such as FBI) |
| `ds3ds_new3ds.3dsx` | New 3DS / New 2DS XL, starts from the Homebrew Launcher (copy it to `/3ds/`) |
| `ds3ds.cia`, `ds3ds.3dsx` | Any 3DS / 2DS model (much slower) |

You only need one of them. Then make a folder `/3ds/ds/` on the SD card, copy your Track 1 `.bin` into it, and start the app.
Saves, save states and settings are kept in the same folder. Buttons and everything else are in the `README.txt` in the zip.

If the sound crackles in battles, turn off **Options > Reverb** on the bottom screen (ZL / ZR go through the menu).

## Reporting a problem
Open an issue and say which console you have, what you were doing, and attach `/3ds/ds/satlog.txt`.
**Never upload your disc image or save states:** they contain parts of the game.

## Building it yourself
`3ds/` builds with devkitARM and libctru: `make` for the standard version, `make TARGET=ds3ds_new3ds EXTRA=-DDS_ENHANCED BDIR=build_new`
for the New 3DS version. Add `cia` for the `.cia` (needs [makerom](https://github.com/3DSGuy/Project_CTR)). GitHub Actions builds the `.3dsx` files, too.

Research notes and tools from before the app could run the game itself are in [SMT-DS-Battle-Test](https://github.com/DXstarman/SMT-DS-Battle-Test).

## Credits
- AI used: Claude AI
- Maker: u/DXstarman
- English translation: u/janos42us

## License
MIT for the original code in this repository, see [LICENSE](LICENSE). *Shin Megami Tensei* and *Devil Summoner* belong to their owners.