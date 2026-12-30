# Custom Soundtracks logos

The two SVGs contain the original vector paths for the lettering and artwork.
No installed fonts are needed. Keep the square view box and transparent margins.
At 720p the wheel displays the logos at about 80 pixels wide for LCS and
87 pixels for VCS. It dims the RGB channels to 110/255 when unselected.

To export both 512×512 PNGs from the repository root, use Bash with
librsvg and ImageMagick 7.

```bash
set -eo pipefail
for game in lcs vcs; do
    rsvg-convert -w 2048 "tools/radio_art/$game.svg" |
        magick - -resize 512x512 -strip -depth 8 -define png:color-type=6 \
            "games/$game/custom_logo.png"
done
```

The build copies each game's PNG beside its runner. The radio wheel loads the
logo on first display, so restart the runner after changing that copy.
