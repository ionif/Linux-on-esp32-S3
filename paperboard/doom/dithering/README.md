# Doom on a 1-bit e-ink window: dithering comparison

The comparison sheet (six dithering methods on the Doom title screen and a demo frame) isn't in the
repository, because it shows Doom's artwork. `dither_preview.py` below renders it from your own copy
of the game data.

The PaperS3 panel engine drives pixels black or white only, so each Doom frame (320x200, 256-colour
palette) is converted to 1 bit and scaled to the 480x300 picture area of the panel window. The sheet
shows six ways of doing that on two frames from the shareware demo: the title screen (left) and a
gameplay frame (right). Every image is the real 480x300 output; the panel itself shows it at about
235 dpi, so dots look much finer there than in the sheet.

Every row first turns each palette colour into a gray level with the usual luma weights
(0.299 R + 0.587 G + 0.114 B).

| Row | Scaling to 480x300 | Tone | Dithering |
|---|---|---|---|
| 1 | Nearest neighbour (source x = 2x/3), uneven pixel widths | Gamma 0.55 (brightened) | Ordered, 8x8 Bayer matrix. **What the first board build used.** |
| 2 | Nearest neighbour | Gamma 1.0 (game's own brightness) | Ordered, 8x8 Bayer |
| 3 | Bilinear (smooth) | Levels stretched so the 2nd-98th percentile spans black to white, then gamma 0.8 | Ordered, 8x8 Bayer |
| 4 | Bilinear | Levels + gamma 0.8, then unsharp mask (Gaussian blur radius 1.2, amount 1.0) | Ordered, 8x8 Bayer |
| 5 | Bilinear | Levels + gamma 0.8 | Error diffusion, Floyd-Steinberg (7/16, 3/16, 5/16, 1/16 to the right and the row below) |
| 6 | Bilinear | Levels + gamma 0.8 + unsharp mask | Error diffusion, Atkinson (1/8 to six neighbours: two right, three below, one two rows below; 2/8 of the error is dropped, which keeps contrast) |

What the sheet shows:

- **Ordered dithering (rows 1-4)** turns every gray into a fixed dot pattern. It is stable from frame
  to frame (good for e-ink: unchanged areas never redraw), but fine detail and text drown in the
  pattern, and the brightened curve in row 1 washes out the dark game.
- **Smooth scaling and the levels stretch (rows 3-4)** fix the uneven pixel widths of 1.5x nearest
  scaling and use the full black-to-white range; sharpening brings edges back.
- **Error diffusion (rows 5-6)** keeps far more detail. Atkinson's dropped error gives cleaner blacks
  and whites than Floyd-Steinberg: the DOOM logo, the marine, the "picked up the armor" message and
  the status-bar numbers are all readable in row 6. The cost is more CPU per frame and dot patterns
  that change wherever the picture changes.

## Reproducing it

- `dg_dump.c` is a doomgeneric platform for a desktop build that saves every 60th rendered frame as
  raw 320x200 palette indices plus the 768-byte palette (`frameNNN.raw`). Build doomgeneric with
  `-DCMAP256 -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200` and this file instead of a platform file,
  then run it with `-iwad doom1.wad`.
- `dither_preview.py OUTDIR frameA.raw frameB.raw` (Pillow, NumPy) renders the six rows and writes
  `OUTDIR/dither-compare.png`. The original sheet used frames 4 and 9 of the shareware v1.9 demo.

The title screen and game frames are from the Doom shareware release (id Software, 1993).
