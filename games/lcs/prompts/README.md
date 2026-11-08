# Button-prompt art for Liberty City Stories

One folder per prompt set (`xbox`, `steam`, `dualsense`, `dualshock`, `switch`,
`keyboard`). Each file replaces a game texture by its texture-pack key; the
`preview_*.png` files and `manifest.txt` are what the settings menu shows. The
builder copies this folder beside the built game as `prompts/`.

**No separate LCS art was needed:** the button textures in both Stories games
have the same texture-pack keys (`60a3a644467171e5-acbe9ae672fed823-00001113`
for Cross, and so on), so the Vice City Stories packs apply unchanged.

Made with `games/vcs/tools/make_prompt_packs.py` from **AL2009man's Gamepad
Prompt Asset Pack and Controller Asset Pack**, used under the MIT licence (see
`LICENSE-AL2009man.txt`):

- <https://github.com/AL2009man/Gamepad-Prompt-Asset-Pack>
- <https://github.com/AL2009man/Controller-Asset-Pack>

The HUD tutorial font sheet (`3ece7b57667e958b-f663bcea3bca5023-00002213.png`)
is not here: it is the game's own font texture with the glyphs drawn in, so the
runtime captures the original from the running game and draws the glyphs into
it (`ps2_prompt_art.cpp`).
