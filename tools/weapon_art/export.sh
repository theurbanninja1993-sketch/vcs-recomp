#!/usr/bin/env bash
# Export the tracked wheel inventory, preserving each game's filenames.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
output=${1:-"$root/games"}

for game in lcs vcs; do
    dest="$output/$game/weapon_icons"
    mkdir -p "$dest"
    tone=()
    if [[ $game == vcs ]]; then
        # The original Vice City set used brighter, flatter whites.
        tone=(-channel RGB -level 0%,82% +channel)
    fi
    for png in "$root/games/$game/weapon_icons/"*.png; do
        file=${png##*/}
        source="$here/svg/${file%.png}.svg"
        variant="$here/svg/$game-${file%.png}.svg"
        if [[ -f $variant ]]; then
            source=$variant
        fi
        rsvg-convert -w 1024 -h 1024 "$source" |
            magick - "${tone[@]}" -filter Mitchell -resize 256x256 \
                -strip -depth 8 -define png:color-type=6 "$dest/$file"
    done
done
