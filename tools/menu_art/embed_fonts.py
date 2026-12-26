#!/usr/bin/env python3
"""Writes the menu's two fonts as C arrays: ps2xRuntime/src/lib/ps2_menu_fonts.inc."""
import pathlib
here = pathlib.Path(__file__).resolve().parent
out = ["// Made by tools/menu_art/embed_fonts.py; do not edit.",
       "// kMenuTextFont: Inter (as Adwaita Sans), bold, Latin letters only; SIL OFL 1.1,",
       "// see tools/menu_art/LICENSE-menu_text-OFL.txt.",
       "// kMenuHeadingFont: \"Stories Block\", drawn for this port (make_heading_font.py)."]
for name, file in (("kMenuTextFont", "menu_text.ttf"), ("kMenuHeadingFont", "stories_block.ttf")):
    data = (here / file).read_bytes()
    out.append(f"static const unsigned char {name}[{len(data)}] = {{")
    out += [",".join(map(str, data[i:i + 32])) + "," for i in range(0, len(data), 32)]
    out.append("};")
(here.parents[1] / "ps2xRuntime/src/lib/ps2_menu_fonts.inc").write_text("\n".join(out) + "\n")
