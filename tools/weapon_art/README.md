# Modern weapon icons

Edit the SVGs in `svg/`. Each filename matches a PNG in one or both games.
A game prefix takes precedence over the shared drawing. For example, LCS
uses `AK-47.svg` and VCS uses `vcs-AK-47.svg`.

The two uses of the same drawing give it a heavier outer contour and finer
interior lines. Leave a transparent margin. The wheel tints pixels with
alpha above 40 and average RGB above 90, keeping differences in brightness.
It uses nearby dark pixels as ink. The VCS export lightens the midtones.

From the repository root, use Bash, librsvg's `rsvg-convert` and ImageMagick 7
to preview both sets in a separate directory.

```sh
bash tools/weapon_art/export.sh /tmp/stories-weapon-preview
```

Omit the directory to replace the existing 256×256 RGBA PNGs in
`games/{lcs,vcs}/weapon_icons/`. The exporter reads its inventory from those
directories. Keep the PNGs in place when regenerating.
