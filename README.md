# GTA: Vice City Stories — PlayStation 2 recompilation

A source-only port of **Grand Theft Auto: Vice City Stories and Liberty City Stories** (SLUS_215.90) and (SLUS_214.23) to PC, built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j.

**No game code or data is in this repository** — only our own code, the
recompiler configuration (addresses), and scripts. The game is generated on your
machine, from your own disc. That is deliberate: the point is that nothing of
Rockstar's is distributed here.

Download the launcher from https://github.com/theurbanninja1993-sketch/thestoriescollection-launcher it is the easiest way to build the games.

## Built with AI

This port was written with substantial help from AI. The code was produced by
coding assistants under human direction, and every change was built and run
before it was kept. The numbers in `docs/vcs-handoff.md` are measurements from
real runs, and the things that did not work are written down there with the
reason they were set aside.

AI was also used for some artwork. The retry screen's buttons and lettering
(`games/*/retry/`) and the wheels' Modern name fonts (`games/*/name_font.png`,
redrawn after the games' own fonts) were generated with Google Gemini, then cut
out and resized. Codex used earlier Gemini artwork as a reference to redraw the
[Custom Soundtracks logos](tools/radio_art/) (`games/*/custom_logo.png`)
and [Modern weapon icons](tools/weapon_art/) (`games/*/weapon_icons/`)
as editable vectors. The weapon wheel can show the game's
own icons instead (PC Options > Options > Gameplay > Icon style), and any
of this art can be replaced with your own: see *Customising the art* below.
The settings menu's backgrounds and heading letters (`games/*/menu/`,
`tools/menu_art/`) were drawn by scripts that Claude wrote. The achievement pictures
(`games/*/achievements/`) were generated with OpenAI's Codex. The mission
retry backgrounds (`games/*/retry/retry_background.jpg`) were illustrated
with OpenAI ImageGen using the previous backgrounds as references.

This is here, near the top, on purpose: some people would rather not use
software made this way, and that is a fair position to hold. If it is yours, no
argument from me — and you have found out before spending an evening on a build
rather than after it.

For everyone else, the licence is unchanged: GPL-3.0, inherited from PS2Recomp.

## Playing it

The easiest way is a download from the releases of
[lcs-recomp](https://github.com/theurbanninja1993-sketch/lcs-recomp/releases) or
[vcs-recomp](https://github.com/theurbanninja1993-sketch/vcs-recomp/releases): unzip it,
open the program named after the game, choose your disc image, then Build and Play.
[The Stories Collection launcher](https://github.com/theurbanninja1993-sketch/thestoriescollection-launcher)
and RecompLauncher do the same for you.

## Building it

You need a PlayStation 2 copy of the game — the disc itself, or an image you made
from it (`.iso`, `.bin`, `.cue` or `.chd`) — and a C++ toolchain.

```sh
./build.sh --image /dev/sr0          # read straight from a disc drive
./build.sh --image ~/vcs.chd         # or from an image: .iso / .bin / .cue / .chd
./build.sh --image /path/extracted   # or from a folder already extracted
```

It runs these stages, and each one is timed so you can see where the time goes:

| Stage | What it does | Time |
|---|---|---|
| tools | configures and builds the tools the stages call | ~2 min on a fresh clone, seconds after |
| 0 check | verifies the disc is the right game (boot-file hash) | instant |
| 1 extract | pulls the files off it | ~17 min from a disc, instant from a folder |
| 2 recompile | turns the game's ELF into C++ | ~1 s |
| 3 install | copies it into the runtime | seconds |
| 4 build | compiles the port (Linux, then Windows) | ~14 min |
| 5 vu1 | runs the game to learn its VU1 microprograms, twice | ~4 min |
| 6 assemble | makes a ready-to-run folder | seconds |

`--from N` / `--to N` resume a long build. The tools are built first whatever
range is asked for: a fresh clone has none of them, and every stage calls one.

The VU1 stage runs the game with `PS2X_HIDDEN_WINDOW=1`, so no window appears
while it learns.

## What is here

- `ps2xRuntime/` — the runtime the generated code runs on, including the GS
  renderer and the game-specific overrides.
- `ps2xRecomp/` — the recompiler.
- `ps2xBuilder/` — reading the disc (`ps2x_iso`: drives, info, list, hash,
  extract). Verified against real discs on Linux and Windows.
- `games/vcs/` — **the recompiler configuration and the per-game manifest**
  (`game.toml`), plus the analysis tools. See its README.
- `docs/vcs-handoff.md` — the working notes: what was tried, what was measured,
  and what is parked.

## Status

Playable and fast: full speed in gameplay, audio, cutscenes, the settings menu,
controllers (Xbox, DualSense, DualShock, Switch, Steam), texture packs,
rumble, and mouse look. See `docs/vcs-handoff.md` for the open list and the
things that are parked with reasons.

## Customising the art

The radio and weapon wheels use art you can replace with your own. All of it is
plain PNG files in folders beside the game; restart the game after changing
them. `config/` below is the settings folder beside the runner (or
`~/.config/ps2recomp` on Linux outside a portable install). Files in `config/`
survive updates.

| What | File | Size | Colour and transparency |
| --- | --- | --- | --- |
| Custom Soundtracks logo (radio wheel) | `custom_logo.png` beside the runner | square, 256 x 256 or larger | full colour, transparent background; drawn as it is (darkened until pointed at) |
| Radio station logos | `config/radio_icons/<game>/station_N.png` | square, 64 x 64 or larger | full colour, transparent background; drawn as they are |
| Weapon icons | `config/weapon_icons/<Weapon>.png` | square, 256 x 256 recommended | **white or light grey art with a dark outline**, transparent background; the wheel recolours it (see below) |
| Achievement pictures | `config/achievements/<game>/<name>.png` (names as in `games/<game>/achievements/`) | square, 256 x 256 | full colour; shown in grey until earned |
| Name font (both wheels) | `config/name_font.png` + `config/name_font.txt` | any; letters about 100 px tall | **white letters on a transparent background** (tinted when drawn); the `.txt` lists each letter's box (see below) |

**Settings menu.** Its look comes from `menu/` beside the runner
(`games/<game>/menu` here): `background.jpg` and the colours in `theme.txt`.
Your own pictures go in `config/menu/lcs/` or `config/menu/vcs/`, as `.png` or
`.jpg`, and are used instead:

- `background`: 16:9, 2560 x 1440 recommended. Keep the right side calm: the
  settings are drawn over it.
- `character`: shown on the first page, right of the middle, as tall as the
  window. Transparent background, cut off at the bottom edge, 1400 pixels tall
  or more. None is included.
- `logo`: top left, in place of the game's name. Transparent background, about
  square, 600 pixels wide or more. None is included.

It opens from the game's own pause menu: *PC Options* on the *Display and PC* page (in
the place of Screen Position, which moved the picture on a television). It also comes
up before the game at the first start, or at every start if you choose so. The line
that says so while the game starts can be turned off there (*This menu*).

**Motion aiming** (DualSense and DualShock 4; on Windows only by USB cable): turn the controller to
move the camera on foot, while aiming or always. PC Options > Options > Gamepad.
The right stick and the motion add up; if you would rather have only the stick count while
you move it, choose "Stick only" there.

**Modern gamepad layout**, in vehicles: the triggers drive and brake, A / Cross is the
handbrake, RB / R1 shoots, X and B / Square and Circle look left and right, L3 is the
horn. Every button can be changed on the same page, by what it does: on foot, in a
vehicle and in menus.

**The camera in vehicles with the mouse** points where you aim it while the vehicle turns
underneath, as in San Andreas. A second after you stop moving the mouse it drifts back behind
the vehicle, as fast as you drive; parked, it stays where it is. After a look to the left or
right it looks ahead again. *PC Options > Options > Keyboard > Camera in vehicles* has four
other kinds: "Quick centering" (earlier versions), "Stays at its angle" (turns with the
vehicle, never goes back), "Free" (keeps its direction, never goes back) and "GTA III and
Vice City" (always behind the vehicle; only the look left / right keys turn it).

**The camera on foot** (*Camera on foot*, on the same page): "Stories" faces the way you walk
and turns you along with the camera at once; "GTA III and Vice City" always faces where the
camera looks while you walk, with side and back steps; "San Andreas" faces the way you walk
and leaves the camera free.

**Drive-bys with keyboard and mouse** (with a sub-machine gun): turn the camera to one
side with the mouse and hold fire; the game's side view stays until you let go. Or hold
Q / E to look left / right and fire (in helicopters they turn). C looks behind, H is the
horn, R the radio, T starts taxi, vigilante and other side missions, F gets in and out.

The menu plays the game's own menu sounds, read from your copy of the game (none
are included); *Menu sounds* on the same page turns them off.

Achievement pop-ups have a sound of their own, made for this project. *Pop-up sound* in
PC Options > Extras > Achievements changes it: this game's, a classic console-style
chime, or your own (an `unlock.wav`, `.ogg` or `.mp3` in the folder that page opens).

PC Options > Options > Display > *Open the menu art folder* opens the right folder;
*Look for new menu pictures* reads it again without a restart. Without a logo
the game's name is written in the menu's own letters, and without a character
its place stays empty.

The official logos and cover art belong to Rockstar Games, so they are not part
of this project and we cannot send them to you. Fan sites such as SteamGridDB
collect game logos and artwork; if you use pictures from there or anywhere
else, they are your own choice, for your own copy. A cover picture needs its
background removed first (an image editor does this), or it shows as a
rectangle.

**Radio station logos.** The game's own logos are copied to
`config/radio_icons/vcs/` (or `lcs/`) the first time the game starts, as
`station_0.png`, `station_1.png` ... in the game's station order. Replace any of
them; the game only fills in files that are missing.

- VCS: 0 Flash FM, 1 V-Rock, 2 Paradise FM, 3 VCPR, 4 VCFL Radio, 5 The Wave
  103, 6 Fresh 105 FM, 7 Espantoso, 8 Emotion 98.3.
- LCS: 0 Head Radio, 1 Double Clef FM, 2 K-Jah, 3 Rise FM, 4 Lips 106, 5 Radio
  Del Mundo, 6 MSX 98, 7 Flashback FM, 8 The Liberty Jam, 9 LCFR.

**Weapon icons.** PC Options > Gameplay Enhancements > Weapons > *Open my icons
folder* opens the folder. Name each file after the weapon, with `_` for spaces:
`Fist`, `Brass_Knuckles`, `Screwdriver`, `Golf_Club`, `Nightstick`, `Knife`,
`Baseball_Bat`, `Hammer`, `Meat_Cleaver`, `Machete`, `Katana`, `Chainsaw`,
`Grenades`, `Remote_Grenades`, `Land_Mines`, `Tear_Gas`, `Molotovs`, `Pistol`,
`Python`, `Shotgun`, `SPAS-12`, `Stubby_Shotgun`, `Skorpion`, `Uzi`,
`Silenced_Ingram`, `MP5`, `M4`, `AK-47`, `Sniper_Rifle`, `Laser_Scope_Sniper`,
`Rocket_Launcher`, `Flamethrower`, `M249`, `Minigun`, `Detonator`, `Camera`,
`Binoculars` (VCS). LCS: the same names where it has the weapon, plus
`Magnum`, `Combat_Shotgun`, `Tec-9`, `Micro_SMG`, `M60` (its `Pistol` is the
Colt 45). Any you leave out
keep the chosen icon style (Modern or the game's Original).

The wheel recolours weapon icons to the *Icon colour* setting, so draw them
light: the light parts take the colour (shading kept) and the dark outline
stays dark. With *Gradient* on, each icon blends diagonally from the icon
colour (bottom left) to the *Second colour* (top right). Point the weapon up and to the right like the other icons,
fill most of the square, and leave the background transparent (a real alpha
channel, not a checkerboard painted in).

**Name font.** The station and weapon names use the port's font (*Name font:
Modern*) or the game's own (*Original*), in PC Options > Gameplay Enhancements. To use
your own, put `name_font.png` and `name_font.txt` in `config/`; copy the files
beside the runner as a starting point. The `.txt` starts with
`line <height> space <width> size <scale>`, then one line per character:
`<character code> <x> <y> <width> <height> <y offset from the line top>
<space before> <space after>` (pixels in the `.png`; a negative space after
lets script letters join).

**Texture packs.** A PCSX2 texture pack in the `mods` folder that replaces the
game's HUD weapon icons or radio logos is used by the wheels too.

## Not affiliated

Not affiliated with, endorsed by, or connected to Rockstar Games or Take-Two
Interactive. "Grand Theft Auto" and the game names are their trademarks, used
here only to say which game this is for.

## Licence

GPL-3.0 — see `LICENSE`, inherited from PS2Recomp. The history here includes
upstream's commits; the port is the work on top of it.

## Special Thanks
Thank you to AL2009man for their gamepad asset pack. You can find their pack 
here: https://github.com/AL2009man/Gamepad-Asset-Pack
