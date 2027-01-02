Devil Summoner 3DS - unofficial fan engine (version 15.7, 2027-01-02)
====================================================================

This program runs the Sega Saturn game Shin Megami Tensei: Devil Summoner (1995)
on a Nintendo 3DS by running the game's own program from YOUR OWN copy of the
disc. It contains no music, text, code or pictures from the game, except for its
title logo (the .cia's HOME Menu banner) and an insignia (the app's icon).
Without your disc image it does nothing.
Not made by, affiliated with or endorsed by Atlus or Sega.

WHICH FILE
  New 3DS / New 2DS XL (use these: they have the recompiler)
    ds3ds_new3ds.cia   goes on the HOME Menu, or
    ds3ds_new3ds.3dsx  starts from the Homebrew Launcher
  Any 3DS / 2DS model (much slower)
    ds3ds.cia  or  ds3ds.3dsx
  The .cia and the .3dsx are the same program and use the same saves. You only
  need one of them. The New 3DS .cia has been played on a real console, the standard ones have not.

WHAT YOU NEED
  1. A 3DS with custom firmware (Luma3DS), system version 9.0 or newer.
  2. A backup of your own disc: the "Track 1" .bin file (MODE1/2352),
     with the English fan translation patch applied if you want English text.
  3. For sound: the file  sdmc:/3ds/dspfirm.cdc  (most modded consoles already
     have it; otherwise make it with the "DSP1" homebrew app).

INSTALL
  1. The .cia: copy it to the SD card and install it with a title manager such
     as FBI. Or the .3dsx: copy it to the folder  /3ds/  on the SD card.
  2. Make a folder  /3ds/ds/  on the SD card and copy the Track 1 .bin into it.
     Saves, states, settings and the log are kept in that folder too.
     (The .3dsx files can also go in there.)
     Coming from build 14.6 or older: the app moves your saves, states and
     settings from  /ds/  by itself. The disc image is found in either folder.
  3. Start it from the HOME Menu (.cia) or the Homebrew Launcher (.3dsx). It
     boots straight into the game.

UPDATING FROM AN OLDER VERSION
  There is no separate update file: the normal .cia updates the app you have.
  1. Save inside the game. A newer version may not load older save states.
  2. Take the same file as last time: ds3ds_new3ds.cia or ds3ds.cia. They count
     as two different apps, so the other one would add a second icon.
  3. Install it with FBI over the old one. Do not delete the old one first.
     For the Homebrew Launcher, replace the .3dsx in /3ds/ instead.
  4. Leave the folder /3ds/ds/ alone: your disc image, saves and settings are
     in it.

BUTTONS (Saturn pad)
  A = A, B = B, X = C, Y = X, L / R = L / R, START = START, D-pad = D-pad
  SELECT + ZL = Y, SELECT + ZR = Z
  ZL / ZR: the menu's section before / after (SELECT + L / R does the same)
  SELECT + START: quit

BOTTOM SCREEN MENU (touch)
  Main menu (Pause, Credits, Debug, Quit), Party, Battle (during a battle),
  Options, Screen, Buttons, Save / load state. ZL and ZR go from one to the next,
  or touch the ZL and ZR on the screen. The letters, windows, moon and picture are the game's own, read
  from your disc; the menu's layout is this app's.

SAVING
  The game's own saves: use Save in the game, Load at the title screen. Three
  fit, as in the Saturn's own memory. They are in  /3ds/ds/backup.bkr  on the SD card
  (the one before is kept as backup.bkr.old). Copy that file to back them up.
  Save states: three, anywhere in the game, in  /3ds/ds/state1.dss  to  state3.dss
  (4.4 MB each). A later build may not be able to load them, so keep a normal
  save too. Loading a state never changes your normal saves.

IF IT CRASHES
  Press A on the crash screen to save the dump (sdmc:/luma/dumps/arm11/).
  To try without the recompiler: make an empty file  sdmc:/3ds/ds/satnojit

REPORTING A PROBLEM
  The app writes a log to  sdmc:/3ds/ds/satlog.txt  (speed, sound, disc reads).
  Sending that file back helps find what to fix next.
  You can turn it off: Options > Satlog on the bottom screen.

NEW IN BUILD 15.7
  - Long demon names, as in version 0.12.1 of the English patch, are shown in
    full on the Party page and never run into the level in the Battle section.

NEW IN BUILD 15.6
  - The Battle section is there only during a battle; ZL / ZR pass over it
    at other times.
  - Credits and Debug open from the main menu; ZL / ZR no longer stop there.

NEW IN BUILD 15.5
  - The list of enemies in the Battle section scrolls when there are more than
    three kinds: touch the arrows beside it, or swipe it with the stylus.

NEW IN BUILD 15.4
  - A new look for the bottom screen: metal, like the game's own save / load
    screen, read from your disc. Screen > Menu style brings back the green
    windows with a picture (this row was "Menu picture").
  - A Battle section: the enemies still standing, what they are weak to and what
    does nothing to them, from the game's own tables. Touch an enemy for every
    type of attack. It comes up by itself when a battle starts and goes when it
    ends. ZL / ZR still go to Options and the others; Back leads to the battle.
    Blade = the hero's swords and whips, Spear, Throw and Gun = his other
    weapons, Demon = a demon's plain attack; Rush, Skill and Sword = skills.

NEW IN BUILD 15.3
  - Options > Satlog: On (the start value) or Off. Off = the app writes nothing
    to satlog.txt; a file that is already there stays. It can be changed while
    you play and is remembered.

NEW IN BUILD 15.2
  - The .cia versions have a banner on the HOME Menu's top screen: the game's
    title logo, with the English patch's lettering (by u/janos42us).
  - The app's icon is the Kuzunoha insignia.
    The program itself is the same as in 15.1. Install it over 15.1: your saves,
    save states and settings stay.

NEW IN BUILD 15.1
  - Save states: the page opens on the first empty slot instead of always on
    State 1, the chosen slot has a green outline, and the buttons say which
    slot they use. To load a state, touch its picture first.
  - The game's own load and save screens mark the chosen slot again (it glows,
    the others are darker). Shading on other pictures is drawn now, too.
  - The game's echo (reverb) is there. Many sounds use it, such as the one of a
    demon dying. It is extra work for the 3DS: if the sound crackles or stops,
    turn it off in Options > Reverb.
  - Loud moments in battles are rounded off instead of cut flat.
  - The Map and Saved games sections are gone, the main menu is shorter, and
    there is a Credits section. Saving in the game works as before.

NEW IN BUILD 15
  - Party: moon, yen, magnetite, and everyone's HP and MP, live.
    The party page is there again the next time you start.
  - Buttons: choose what each button does. Touch the right side of a box for
    the next choice, the left end for the one before. SELECT + L / R always
    goes through the menu, whatever you choose.
  - Options > Fast forward: Off, 2x, 3x, 4x or Max while you hold the C-stick
    (or the button you give "Fast" to). How fast it gets depends on the scene.
  - Save / load state: a small picture of each state. States made before this
    build still load, they just have no picture.
  - Screen > Picture look: Smooth or Sharp (for Taller and Full).
  - Screen > Menu color: six colors.
  - Screen > Hide menu: the menu goes away after the time you choose and
    leaves only its picture. Touch the screen to bring it back.

NEW IN BUILD 14.9.2
  - New menu section "Screen":
      Picture size: Original, Taller (the screen's full height) or Full
      Border:       Off, Emblems or Moons
      Menu picture: Insignia, Seal, Star, Coin, COMP, Title or Off
    All of it is drawn from your own disc. Full hides the border.
  - The sound takes much less of the processor in battles.

NEW IN BUILD 14.8
  - Options > Load speed: Saturn, 2x, 4x, 8x (the start value) or 16x.
    It works at once and is remembered. If movies or voices stutter, go lower.
    (A satcd file, if you made one, still decides the speed at the start.)
  - Sounds that fade in were about 7 times too slow, so short ones could stay
    silent. They now fade in at the right speed.
  - The slow waver in pitch and loudness that many sounds have is now there.

NEW IN BUILD 14.7
  - Everything the app keeps is in one folder:  /3ds/ds/

NEW IN BUILD 14.6 (tested in an emulator, not yet on a real 3DS)
  - Loading is much faster: the disc drive runs at 8 times the Saturn's speed,
    and a mistake that made loads slower than on a Saturn is fixed.
    To go back to another speed: a file  sdmc:/3ds/ds/satcd  with a number (1 to 64).
  - Missing sound effects: many are made by voices bending each other (FM), which
    the app did not do before. The noise generator works too.
  - Sounds that had ended no longer start again when another sound plays.
  - The sound takes less work, so it should crackle less.
  - Save states and saves are checked on the card before "saved" is shown.
  Save states from build 14.5 still load.

NEW IN BUILD 14.5 (played on a New 3DS)
  - Saving and loading in the game work and are kept on the SD card.
  - Save states, and the touch menu on the bottom screen.
  - The game sees the 3DS's real date and time.

NEW IN BUILD 14 (measured in an emulator)
  - 3D rooms and the town map: about twice as many new pictures a second.
  - Movies: less work per frame. Fades and see-through panels draw faster.
  - Voices: when the game runs slow, a voice slows down and sounds a little
    lower instead of being cut into pieces (a stand-in, not the Saturn's way).
  - A fix for the LIKELY cause of the crash when entering a 3D area. It can not
    be tested in the emulator, so please report if it still happens.

STATE
  Work in progress. Later parts of the game are less tested.
