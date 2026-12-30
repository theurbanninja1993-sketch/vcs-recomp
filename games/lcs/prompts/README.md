# Button-prompt art for Liberty City Stories

One folder per prompt set (`xbox`, `steam`, `dualsense`, `dualshock`, `switch`,
`keyboard`). Each file replaces a game texture by its texture-pack key; the
`preview_*.png` files and `manifest.txt` are what the settings menu shows. The
builder copies this folder beside the built game as `prompts/`.

The controllers' buttons are this project's own drawings, made by
`tools/prompt_art/make_prompts.py`: `button_<name>.png` (one per controller
button; the runtime draws the help texts and remapped buttons with them), the
nine textures of single buttons and the previews. The controller diagram on the
pause menu's controls page and the `keyboard` folder's other files (not
`button_mouse_*.png`) come from
AL2009man's Gamepad Prompt Asset Pack and Controller Asset Pack (MIT, see
`LICENSE-AL2009man.txt`).

The keys are **Liberty City Stories'**, taken from a live capture
(`PS2X_TEXREPL_DUMP`). They are not Vice City's: the two games upload
different textures even for the same buttons, so a pack made for one does
nothing in the other. The art itself is the same, re-keyed:

| button | LCS key |
| --- | --- |
| Cross | `04b0fbf6eba64679-ce13bc31d28273c4-00001114` |
| Triangle | `78b5342568a073b0-b351d9fb58cfa8d9-00001113` |
| Square | `bde2c5160e43d599-691ab4a947dbf0b9-00001114` |
| D-pad up / down / left / right | `063b3b49…`, `067bef7b…`, `cdba748f…`, `758800ad…` (`-00001114`) |
| L1 / R1 (map zoom) | `b186c527…`, `256c2f68…` (`-00001114`) |
| Controller diagram | `894ac660a7bfab71-087c144e11c0b13f-00002213` |

The controller diagram is the 256x256 picture the pause menu's controls page
draws. Liberty City's and Vice City's originals are pixel-identical, so the
same composed art serves both.

These files are the fallback: the runtime regenerates the nine button textures
from the live bindings (`ps2_prompt_art.cpp`, written to
`config/ps2recomp/prompts_rt/<set>/`, which loads after this folder). The
controller diagram is only here, not runtime-generated.

The HUD tutorial font sheet (two 256x256 atlases, `59b8327d…` and
`c66cfb5f…`, both `-00002214`) is not here: it is the game's own font texture
with the glyphs drawn in, so the runtime captures the original from the running
game and draws the glyphs into it (`ps2_prompt_art.cpp`).

Made with `games/vcs/tools/make_prompt_packs.py` from **AL2009man's Gamepad
Prompt Asset Pack and Controller Asset Pack**, used under the MIT licence (see
`LICENSE-AL2009man.txt`):

- <https://github.com/AL2009man/Gamepad-Prompt-Asset-Pack>
- <https://github.com/AL2009man/Controller-Asset-Pack>
