# XKCD on Pebble

Two Pebble projects that put the entire XKCD archive on a 200×228 wrist display:

- **[xkcd-face/](xkcd-face/)** — **XKCD Daily**, a watchface. Shows the current comic with time, date, and battery. Shake to reveal the alt-text.
- **[xkcd-app/](xkcd-app/)** — **XKCD Reader**, an interactive watchapp. `SELECT` rolls a random comic from the full archive, `UP` / `DOWN` scroll, long-press `SELECT` or shake for alt-text.

Both ship as a single PBW covering all seven Pebble platforms: `aplite`, `basalt`, `chalk`, `diorite`, `emery`, `flint`, `gabbro`.

Live on the rePebble appstore:
- **XKCD Daily** → https://apps.rePebble.com/b68b8fba9a664893a9d16a25
- **XKCD Reader** → https://apps.rePebble.com/b626e39712aa46adb6d09fe1

---

## Architecture

The problem is simple to state and annoying to solve: *put an arbitrary PNG from xkcd.com onto a Pebble display*. What makes it hard is that the smallest Pebble (aplite) gives you **24 KB of RAM for your whole app**. A PNG decoder alone wouldn't fit. Bilinear resize? No. Image library? Obviously not. You can't even hold an intermediate RGBA buffer — a 200×228 RGBA image is ~180 KB, more than 7× the entire heap.

So the pipeline is inverted: **the phone does everything, and the watch does literally zero image processing.** The watch just receives bytes and `memcpy`s them into a `GBitmap`. The trick that makes this work is that the phone pre-packs those bytes *in the exact layout Pebble's `GBitmapFormat1Bit` expects*, so no reshaping is needed on arrival.

### The inverted pipeline

```
                     PHONE (PebbleKit JS)                          │              WATCH (C)
                                                                   │
   ┌────────────────────────────────────────────────────────┐      │       ┌──────────────────────────────┐
   │  xkcd.com/<n>/info.0.json       (metadata)              │      │       │   AppMessage inbox (1 KB)     │
   │            │                                            │      │       │            │                  │
   │            ▼                                            │      │       │            ▼                  │
   │  imgs.xkcd.com/…/strip.png       (ArrayBuffer)          │      │       │   handle_meta()              │
   │            │                                            │      │       │   gbitmap_create_blank(      │
   │            ▼                                            │      │       │       GSize(w, h),           │
   │  UPNG.decode() → RGBA Uint8Array                        │      │       │       GBitmapFormat1Bit)     │
   │            │                                            │      │       │            │                  │
   │            ▼                                            │      │       │            ▼                  │
   │  resizeForScroll()  (bilinear, axis-selecting)          │      │       │   handle_chunk(idx, bytes): │
   │            │                                            │      │       │     bits = gbitmap_get_data() │
   │            ▼                                            │      │       │     memcpy(bits + idx*512,   │
   │  ditherTo1Bit()  (grayscale + Floyd-Steinberg)         │──────┼──────▶ │            bytes, len)       │
   │            │                                            │      │       │            │                  │
   │            ▼                                            │      │       │            ▼                  │
   │  pack bits in Pebble's 1-bit layout                     │      │       │   draw_bitmap_in_rect(ctx,   │
   │  (LSB-first, 4-byte-padded stride)                      │      │       │       bitmap, GRect(x,y,w,h))│
   │            │                                            │      │       │                              │
   │            ▼                                            │      │       │   scroll = shift draw origin │
   │  streamComic():                                         │      │       │   (no redraw, Pebble clips)  │
   │    META  { num, title, alt, w, h, bpr, chunk_total }    │      │       │                              │
   │    CHUNK { idx=0,  data=bytes[0..511]    }              │      │       │                              │
   │    CHUNK { idx=1,  data=bytes[512..1023] }              │      │       │                              │
   │    CHUNK { idx=2,  …                    }              │      │       │                              │
   │            │                                            │      │       │                              │
   └────────────┼────────────────────────────────────────────┘      │       └──────────────────────────────┘
                ▼                                                   │
         Pebble.sendAppMessage (512-byte slices over BLE)           │
```

### The key insight: bytes-on-wire ≡ bytes-in-bitmap

Pebble's `GBitmapFormat1Bit` has a specific, documented layout:

- **1 bit per pixel**, LSB-first within each byte (pixel 0 is bit 0, pixel 7 is bit 7, pixel 8 is bit 0 of the next byte).
- **Rows padded to a multiple of 4 bytes.** So a 200-wide row isn't `ceil(200/8) = 25` bytes, it's 28. A 144-wide row isn't `18`, it's 20.

The phone computes the exact same stride (`pebbleStride` in `src/pkjs/index.js`) and writes pixels directly into that layout:

```js
function pebbleStride(w) {
  return Math.ceil(Math.ceil(w / 8) / 4) * 4;   // ceil_to_bytes, then 4-byte pad
}
…
packed[y * bpr + (x >> 3)] |= (1 << (x & 7));    // LSB-first within the byte
```

On the watch, the matching C macro:

```c
#define MAX_BPR   ((MAX_IMG_W + 31) / 32 * 4)    // same math, compile-time
```

Because both sides agree on stride to the byte, the watch never has to reassemble, shift, or re-pack anything. It's:

```c
uint8_t *bits = gbitmap_get_data(s_comic_bitmap);
memcpy(bits + idx * CHUNK_SIZE, chunk_bytes, chunk_len);
```

That's the whole "image decoder" on the watch — one `memcpy` per chunk.

### Why dithering, not thresholding

A pure threshold (`pixel > 128 ? white : black`) destroys every gray tone. XKCD comics look OK because they're already black-on-white, but anti-aliased edges become jagged, and fine features (printed text, hatching) drop out entirely.

Floyd-Steinberg error diffusion fixes this by *spreading* the quantization error to the next three pixels:

```
                  current pixel
                        │
                        ▼     7/16 →
              3/16  →  5/16  →  1/16
```

Whatever "grayness" the current pixel had to round off propagates into its neighbors, so over a small region the dithered 1-bit output preserves the average brightness of the source. Line art remains crisp; smooth gradients become textured but legible.

The implementation is a couple dozen lines in pure JS using a `Float32Array` as the error-accumulator:

```js
for (var y = 0; y < h; y++) {
  for (var x = 0; x < w; x++) {
    var i = y * w + x;
    var oldp = gray[i];
    var newp = oldp < 128 ? 0 : 255;
    gray[i] = newp;
    var err = oldp - newp;
    if (x + 1 < w)              gray[i + 1]     += err * 7 / 16;
    if (x - 1 >= 0 && y + 1 < h) gray[i + w - 1] += err * 3 / 16;
    if (y + 1 < h)              gray[i + w]     += err * 5 / 16;
    if (x + 1 < w && y + 1 < h) gray[i + w + 1] += err * 1 / 16;
  }
}
```

### Why a GIF preview, not a PNG snapshot

Published screenshot slots on the rePebble appstore accept animated GIFs, so the preview on each listing is a 6-frame clip showing the primary interaction (SELECT → random comic loads → scrolls). It communicates the app's value proposition in a way a static screenshot can't.

The capture flow (`xkcd-app/make_preview_gif.py`):
1. Snap 2 frames of the current comic (auto-scrolling).
2. Press `SELECT` via `pebble emu-button`.
3. Snap the "Loading…" frame.
4. Wait ~22 seconds for the new comic to fetch + stream.
5. Snap 3 frames of the new comic.
6. Pillow stitches them into a GIF.

There's a subtle palette trap I hit: `Image.ADAPTIVE` quantization on a near-monochrome screenshot can put `(255, 0, 0)` at palette index 1 and `(0, 0, 0)` at index 2, then encode every "black" pixel at index 1 — making the whole comic render **red** on the app store listing. Fix: keep frames in RGB during assembly and let Pillow quantize at save-time. Result is a clean 2-color white+black palette.

### Chunks are idempotent

Each chunk carries its own index and writes to `offset = idx * CHUNK_SIZE`. So:
- Chunks can arrive **out of order** (AppMessage doesn't guarantee order across retransmits).
- A dropped and retried chunk is **harmless** — it just overwrites the same bytes with the same bytes.
- There's no central reassembly buffer or sliding window. The `GBitmap` *is* the reassembly buffer, and it's allocated before the first chunk arrives.

A separate bitmask (`s_chunk_mask`, 1 bit per chunk index) tracks what's landed so we know when `s_chunks_received == s_chunk_total` and can flip `s_image_ready = true`.

### Scroll is a draw-origin shift

The comic layer is sized to the *viewport* (e.g. 200×208 on emery), but the `GBitmap` inside it might be bigger — up to 400×180 for a wide comic or 200×520 for a tall one. To "scroll", we don't redraw anything; we just pass a negative origin to `graphics_draw_bitmap_in_rect`:

```c
if (s_scroll_axis == SCROLL_X) {
    x = -s_scroll_pos;                        // shift left
    y = (bounds.size.h - img.h) / 2;          // center vertically
} else if (s_scroll_axis == SCROLL_Y) {
    x = (bounds.size.w - img.w) / 2;
    y = -s_scroll_pos;                        // shift up
}
graphics_draw_bitmap_in_rect(ctx, s_comic_bitmap, GRect(x, y, img.w, img.h));
```

Pebble's layer clipping handles the rest. Pixels drawn outside the layer's bounds are never rendered.

Auto-scroll is a 200 ms `app_timer_register` loop that:
- Increments `s_scroll_pos` by 2 px each tick.
- Reverses direction at each end of the bitmap.
- Pauses ~2.4 s at each end for reading time (a countdown of `pause_ticks` gates the position increment — the timer keeps running but the position doesn't change during the pause, so `layer_mark_dirty` is skipped and no redraw happens).

Manual scroll (UP/DOWN buttons) latches auto-scroll off (`s_auto_scroll = false`) until a new comic arrives — so if you stop on a panel you want to read, it stays there.

### Axis selection happens on the phone

The phone picks *before* dithering whether the comic should scroll horizontally or vertically, based on source aspect ratio:

```js
var isPortrait = sh >= sw * 1.2;
if (isPortrait) {
  tw = min(sw, VIEWPORT_W);                   // clamp width to viewport
  th = round(sh * tw / sw);                   // let height grow for vertical scroll
  if (th > MAX_H) { th = MAX_H; tw = …; }     // cap and re-scale
} else {
  th = min(sh, VIEWPORT_H);                   // clamp height to viewport
  tw = round(sw * th / sh);                   // let width grow for horizontal scroll
  if (tw > MAX_W) { tw = MAX_W; th = …; }
}
```

This gives the watch a **1-D scrolling problem** no matter what the source looks like. No pan-and-zoom UI, no 2-D scroll state machine, no button conflicts. For wide comics like #1313 *Regex Golf* (740×271), the phone emits a 400×146 bitmap → horizontal scroll, ~54% of source pixel density preserved. For tall ones like #3233 (284×438), 200×308 → vertical scroll, ~70% density.

### Platform-aware sizing, one codebase

Different Pebble platforms have different screens *and* different heaps. The C code picks its bitmap cap at compile time:

```c
#if defined(PBL_PLATFORM_APLITE) || defined(PBL_PLATFORM_DIORITE)
#  define MAX_IMG_W 200
#  define MAX_IMG_H 260              // ≈ 6.5 KB @ 1-bit, fits in 24 KB heap
#elif defined(PBL_PLATFORM_EMERY) || defined(PBL_PLATFORM_GABBRO)
#  define MAX_IMG_W 400
#  define MAX_IMG_H 520              // ≈ 27 KB, fine in 128 KB heap
#else   // basalt, chalk, flint
#  define MAX_IMG_W 288
#  define MAX_IMG_H 360              // ≈ 13 KB, fits in 64 KB heap
#endif
```

The phone reads `Pebble.getActiveWatchInfo().platform` on startup and matches those numbers, so the bitmap it packs is always within the watch's limits:

```js
var PLATFORM_CONFIG = {
  aplite:  { vw: 144, vh: 148, maxW: 200, maxH: 260 },
  diorite: { vw: 144, vh: 148, maxW: 200, maxH: 260 },
  basalt:  { vw: 144, vh: 148, maxW: 288, maxH: 360 },
  chalk:   { vw: 180, vh: 160, maxW: 288, maxH: 360 },
  flint:   { vw: 144, vh: 148, maxW: 288, maxH: 360 },
  emery:   { vw: 200, vh: 208, maxW: 400, maxH: 520 },
  gabbro:  { vw: 260, vh: 240, maxW: 400, maxH: 520 },
};
```

Viewport dimensions inside the C code use `layer_get_bounds()` rather than hardcoded values, so the scroll math adapts automatically.

### What pkjs gives you (and doesn't)

The phone-side runtime is **PebbleKit JS** — an embedded JS context inside the Pebble companion app. It has:
- `XMLHttpRequest` (with `responseType = 'arraybuffer'` for binary)
- `Pebble.sendAppMessage` / `Pebble.addEventListener('appmessage')`
- `Pebble.getActiveWatchInfo()`, `localStorage`, timers
- Standard JS primitives: `Uint8Array`, `Float32Array`, `ArrayBuffer`, `Math`

It does **not** have DOM, Canvas, `fetch`, WebAssembly, or IndexedDB. Which is why the PNG decoder is [UPNG.js](https://github.com/photopea/UPNG.js) (pure JS, no Canvas dep) and the resizer is hand-rolled bilinear in 30 lines.

---

## Controls

### XKCD Reader (watchapp)

| Input | Action |
|---|---|
| `SELECT` | Load a random comic from the full archive (skipping #404, which is a deliberate 404 page) |
| `SELECT` (long-press) | Toggle alt-text overlay |
| `UP` / `DOWN` | Manual scroll — hold to keep scrolling |
| Shake | Toggle alt-text overlay |
| `BACK` | Exit |

### XKCD Daily (watchface)

| Input | Action |
|---|---|
| Shake | Reveal alt-text overlay (6-second auto-hide) |

The watchface refreshes the comic hourly; the watchapp is on-demand only (no background wakeups).

---

## Build & install

```
cd xkcd-app                      # or xkcd-face
pebble build                     # produces build/<name>.pbw (all 7 platforms)
pebble install --emulator emery  # local test in qemu
pebble install --cloudpebble     # deploy to your watch via the companion app
```

---

## Project layout

```
xkcd-reader-pebble/
├── xkcd-face/                   # watchface
│   ├── package.json
│   ├── wscript
│   ├── src/
│   │   ├── c/main.c             # layout + appmessage receiver + scroll/alt/tap
│   │   └── pkjs/
│   │       ├── index.js         # fetch + decode + dither + pack + stream
│   │       └── upng.js          # bundled PNG decoder
│   ├── emery_preview.gif        # App Store primary screenshot
│   ├── icon_80x80.png
│   ├── icon_144x144.png
│   └── make_preview_gif.py      # reproducible GIF capture
│
└── xkcd-app/                    # watchapp (same structure)
    └── …
```

---

## Acknowledgments & license

- XKCD comics are © Randall Munroe, licensed under [CC BY-NC 2.5](https://creativecommons.org/licenses/by-nc/2.5/). This project fetches comics at runtime from xkcd.com and does not redistribute comic assets.
- [UPNG.js](https://github.com/photopea/UPNG.js) by Ivan Kuckir (MIT).
- Pebble SDK, rePebble appstore.

Code in this repo is MIT.
