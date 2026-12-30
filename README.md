# Devil Summoner 3DS

Play the Sega Saturn game *Shin Megami Tensei: Devil Summoner* (1995) on a Nintendo 3DS, from **your own copy of the disc**.
The app runs the game's own program on the 3DS and stands in for the Saturn's hardware.

> **DISCLAIMER!!! THIS PROJECT WAS MADE USING AI!**
> The English translation was also made with AI!!!

**You need your own disc image.** The app contains no music, text, code or pictures from the game, except for its title logo (the .cia's HOME Menu banner) and an insignia (the app's icon). Without your disc image
it does nothing. This project does not help you find, download or share game files.
It is an unofficial fan project, **not made by, affiliated with or endorsed by Atlus or Sega**.

## What works
- The game boots from your disc and plays: movies, story scenes, town map, 3D areas, battles, saving and loading.
- Sound, with the game's own echo (reverb).
- A touch menu on the bottom screen, drawn with the game's own letters and metal look from your disc: party overview, three save states
  with pictures, picture size and borders, menu colors, button setup, load speed, fast forward.
- A Battle page that opens by itself in a fight and shows each enemy's level, weaknesses and what it blocks.

The app has been played on a New 3DS, where it mostly runs at the Saturn's full speed, with some slow moments. Later parts of the
game are less tested. On the older 3DS and 2DS models it is much slower, and that version has not been tested on a real console.

## What you need
1. A 3DS or 2DS with custom firmware (Luma3DS), system version 9.0 or newer. A New 3DS or New 2DS XL is strongly recommended.
2. A backup of your own disc: the "Track 1" `.bin` file (MODE1/2352). For English text, apply the
   [English patch by Janos42us](https://github.com/Janos42us/SMT-DS-Saturn-EN-Patch) to it first. The patch is a separate project and is not included here.
3. For sound: `sdmc:/3ds/dspfirm.cdc`. Most modded consoles already have it; otherwise make it with the "DSP1" homebrew app.

## Installing

### 1. Pick your file
Download the zip from [Releases](https://github.com/DXstarman/DevilSummoner3DS/releases) and unzip it on your computer. You only need **one** of these files:

| Your console | HOME Menu version (`.cia`) | Homebrew Launcher version (`.3dsx`) |
|---|---|---|
| New 3DS / New 2DS XL | `ds3ds_new3ds.cia` | `ds3ds_new3ds.3dsx` |
| Older 3DS / 2DS (much slower) | `ds3ds.cia` | `ds3ds.3dsx` |

Both versions are the same program and share the same saves.

### 2. Copy your files to the SD card
Put the SD card in your computer, or send the files over Wi-Fi with an FTP app.

1. On the SD card, open the `3ds` folder and make a folder named `ds` inside it.
2. Copy your own disc image (the Track 1 `.bin`) into that `ds` folder. It can keep its name.
3. Copy the app: the `.cia` can go anywhere on the card, the `.3dsx` goes into the `3ds` folder.

It should look like this:

```
SD card
├── ds3ds_new3ds.cia            (HOME Menu version)
└── 3ds
    ├── ds3ds_new3ds.3dsx       (or the Homebrew Launcher version)
    ├── dspfirm.cdc             (for sound)
    └── ds
        └── your disc image (Track 1).bin
```

### 3. Install or start it
- **`.cia`:** open [FBI](https://github.com/Steveice10/FBI) or another title manager on the 3DS, choose **SD**, find the `.cia`, and choose **Install CIA**.
  The app then appears on the HOME Menu. You can delete the `.cia` file from the card afterwards.
- **`.3dsx`:** open the Homebrew Launcher and choose the app. There is nothing to install.

The game starts by itself. Saves, save states and settings are kept in `/3ds/ds/`.

### Updating
There is no separate update file: the normal `.cia` updates the app you already have.

1. Save inside the game. A newer version may not load older save states.
2. Download the newest zip from [Releases](https://github.com/DXstarman/DevilSummoner3DS/releases) and take the **same file** as last time
   (`ds3ds_new3ds.cia` or `ds3ds.cia`; they count as two different apps, so the other one would add a second icon).
3. Install it with FBI over the old one, without deleting the old one first. For the Homebrew Launcher version, replace the `.3dsx` instead.
4. Leave the `/3ds/ds/` folder alone: your disc image, saves and settings stay there.

### If something is wrong
- **"No disc found":** the disc image is not in `/3ds/ds/`, or it is not the Track 1 `.bin`.
- **No sound:** `/3ds/dspfirm.cdc` is missing. Run the "DSP1" homebrew app once to make it.
- **Crackling sound in battles:** turn off **Options > Reverb** on the bottom screen (ZL / ZR go through the menu).

Buttons and everything else are in the `README.txt` in the zip.

## Reporting a problem
Open an issue and say which console you have, what you were doing, and attach `/3ds/ds/satlog.txt` (if you turned it off, set **Options > Satlog** to On and make the problem happen again first).
**Never upload your disc image or save states:** they contain parts of the game.

## Building it yourself
`3ds/` builds with devkitARM and libctru: `make` for the standard version, `make TARGET=ds3ds_new3ds EXTRA=-DDS_ENHANCED BDIR=build_new`
for the New 3DS version. Add `cia` for the `.cia` (needs [makerom](https://github.com/3DSGuy/Project_CTR) and [bannertool](https://github.com/carstene1ns/3ds-bannertool)). GitHub Actions builds the `.3dsx` files, too.

Research notes and tools from before the app could run the game itself are in [SMT-DS-Battle-Test](https://github.com/DXstarman/SMT-DS-Battle-Test).

## Credits
- AI used: Claude AI
- Maker: u/DXstarman
- English translation: u/janos42us

## License
MIT for the original code in this repository, see [LICENSE](LICENSE). *Shin Megami Tensei* and *Devil Summoner* belong to their owners.