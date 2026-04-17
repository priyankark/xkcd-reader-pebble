# XKCD on Pebble

Two Pebble projects that put the entire XKCD archive on your wrist:

- **[xkcd-face/](xkcd-face/)** — **XKCD Daily**, a watchface that shows the current comic with time, date, and battery. Shake to reveal the alt-text.
- **[xkcd-app/](xkcd-app/)** — **XKCD Reader**, an interactive watchapp. Press `SELECT` to roll a random comic from the full archive, `UP` / `DOWN` to scroll, long-press `SELECT` or shake for alt-text.

Both ship as multi-platform PBWs covering `aplite`, `basalt`, `chalk`, `diorite`, `emery`, `flint`, and `gabbro`.

## How the bitmap pipeline works

A Pebble has 24–128 KB of app heap depending on the model — too small for a PNG decoder. So the work is split:

**Phone (PebbleKit JS, `src/pkjs/index.js`)**
1. Fetch `xkcd.com/<num>/info.0.json` for metadata.
2. Fetch the comic PNG as an `ArrayBuffer` via `XMLHttpRequest`.
3. Decode with bundled [UPNG.js](https://github.com/photopea/UPNG.js) to an RGBA `Uint8Array`.
4. Bilinear-resize into the watch's viewport (axis-preferring scroll: wide comics grow horizontally up to 400 px, tall ones vertically up to 520 px).
5. Grayscale + Floyd-Steinberg dither to 1 bit per pixel.
6. Pack bytes in Pebble's `GBitmapFormat1Bit` layout — LSB-first within each byte, rows padded to a multiple of 4 bytes.
7. Stream as 512-byte `AppMessage` chunks, each tagged with its index.

**Watch (C, `src/c/main.c`)**
1. `gbitmap_create_blank(GSize(w, h), GBitmapFormat1Bit)` allocates a buffer with the same stride the phone packed for.
2. Each chunk `memcpy`s directly into `gbitmap_get_data(bitmap) + idx * 512`. No decoding — the bytes the phone shipped already match the layout Pebble expects.
3. Once every chunk has landed, the bitmap is drawn via `graphics_draw_bitmap_in_rect`. Scrolling moves the draw origin (`x = -scroll_pos`), letting the 200×180 comic layer clip the overflow — no redrawing required.

## Build & install

```
cd xkcd-app      # or xkcd-face
pebble build
pebble install --cloudpebble     # or --emulator emery
```

Both projects have been published to the Pebble App Store:

- XKCD Daily (watchface): https://apps.rePebble.com/b68b8fba9a664893a9d16a25
- XKCD Reader (watchapp): https://apps.rePebble.com/b626e39712aa46adb6d09fe1

## Controls (XKCD Reader)

| Button | Action |
|---|---|
| `SELECT` | Load a random comic from the full archive |
| `SELECT` (long-press) | Toggle alt-text overlay |
| `UP` / `DOWN` | Manual scroll (hold to keep scrolling) |
| Shake | Toggle alt-text overlay |
| `BACK` | Exit |

## Licensing

XKCD comics are © Randall Munroe, licensed under [CC BY-NC 2.5](https://creativecommons.org/licenses/by-nc/2.5/). This project is non-commercial and fetches comics directly from xkcd.com at runtime — it does not redistribute comic assets.
