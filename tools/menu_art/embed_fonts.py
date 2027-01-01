#!/usr/bin/env python3
"""Writes the fonts as C arrays: the menu's two in ps2xRuntime/src/lib/ps2_menu_fonts.inc, the keys' in ps2_prompt_font.inc."""
import pathlib
here = pathlib.Path(__file__).resolve().parent

def write(target, out, fonts):
    for name, file in fonts:
        data = (here / file).read_bytes()
        out.append(f"static const unsigned char {name}[{len(data)}] = {{")
        out += [",".join(map(str, data[i:i + 32])) + "," for i in range(0, len(data), 32)]
        out.append("};")
    (here.parents[1] / "ps2xRuntime/src/lib" / target).write_text("\n".join(out) + "\n")

write("ps2_menu_fonts.inc",
      ["// Made by tools/menu_art/embed_fonts.py; do not edit.",
       "// kMenuTextFont: Inter (as Adwaita Sans), bold, Latin letters only; SIL OFL 1.1,",
       "// see tools/menu_art/LICENSE-menu_text-OFL.txt.",
       "// kMenuHeadingFont: \"Stories Block\", drawn for this port (make_heading_font.py)."],
      (("kMenuTextFont", "menu_text.ttf"), ("kMenuHeadingFont", "stories_block.ttf")))
write("ps2_prompt_font.inc",
      ["// Made by tools/menu_art/embed_fonts.py; do not edit.",
       "// DejaVu Sans Bold, ASCII and the four arrows only, for the key and button",
       "// pictures; see tools/menu_art/LICENSE-prompt_keys-DejaVu.txt."],
      (("kPromptFont", "prompt_keys.ttf"),))
