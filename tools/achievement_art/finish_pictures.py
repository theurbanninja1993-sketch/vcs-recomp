#!/usr/bin/env python3
"""Makes the games' achievement pictures from the full-size art.

    finish_pictures.py <folder with lcs/ and vcs/>

The art is square, any size, named after each achievement's event, plus hidden.png.
This scales it to 256 x 256, adds the number where one belongs and the frame (gold for
the 50 point ones), and writes games/<game>/achievements/. Needs Pillow.
"""
import pathlib, re, sys
from concurrent.futures import ProcessPoolExecutor
from PIL import Image, ImageDraw, ImageFont

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
INK, GOLD = (20, 17, 15), (242, 182, 50)
WORK, SIZE = 1024, 256
NUMBERS = {
    "lcs": {"finders-keepers": "100", "no-runway-required": "26", "twenty-bad-days": "20", "turf-accountant": "100", "look-no-front-wheel": "30"},
    "vcs": {"99-red-balloons": "99", "wheels-up": "36", "vice-city-mogul": "30", "street-sweeper": "100", "one-is-better-than-two": "30", "is-that-all-youve-got": "100"},
}

def finish(source, target, number, gold):
    picture = Image.open(source).convert("RGB").resize((WORK, WORK), Image.LANCZOS)
    pen = ImageDraw.Draw(picture)
    if number:
        font = ImageFont.truetype(HERE.parent / "menu_art/stories_block.ttf", 250)
        pen.text((WORK - 74, WORK - 74), number, font=font, anchor="rs", fill="white", stroke_width=26, stroke_fill=INK)
    if gold:
        pen.rectangle((0, 0, WORK - 1, WORK - 1), outline=INK, width=68)
        pen.rectangle((14, 14, WORK - 15, WORK - 15), outline=GOLD, width=42)
    else:
        pen.rectangle((0, 0, WORK - 1, WORK - 1), outline=INK, width=24)
    picture = picture.resize((SIZE, SIZE), Image.LANCZOS)
    picture.quantize(256, Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE).save(target, optimize=True)

def main():
    art = pathlib.Path(sys.argv[1])
    jobs = []
    for game, numbers in NUMBERS.items():
        points = {}
        for block in re.split(r"(?m)^\[achievement\]$", (ROOT / f"games/{game}/achievements.toml").read_text())[1:]:
            entry = dict(re.findall(r"(?m)^(\w+) = (.*)$", block))
            points[entry["event"]] = entry["points"]
        there = {file.stem for file in (art / game).glob("*.png")}
        if there != set(points) | {"hidden"}:
            sys.exit(f"{game}: pictures and achievements differ: {sorted(there ^ (set(points) | {'hidden'}))}")
        folder = ROOT / f"games/{game}/achievements"
        folder.mkdir(exist_ok=True)
        for name in there:
            jobs.append((art / game / f"{name}.png", folder / f"{name}.png", numbers.get(name), points.get(name) == "50"))
    with ProcessPoolExecutor(4) as pool:
        for done in [pool.submit(finish, *job) for job in jobs]:
            done.result()
    print(f"{len(jobs)} pictures")

if __name__ == "__main__":
    main()
