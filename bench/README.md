# bench

Small, reproducible timing tests behind the charts in the main README.

**What these are:** CPU timing tests of framelock's own `limiter.h` against a
MangoHud-style relative `nanosleep` limiter (sleep `target − elapsed` after each
frame). Both run the same synthetic busy-wait workload (14–22 ms per frame,
fixed random seed) at a 30 FPS cap and record when each frame is released.
**They are not in-game captures** and involve no GPU, Vulkan or Proton. Results
depend on the machine, kernel and background load.

## Tests

| File | Frames | What it measures | Data |
|---|---|---|---|
| `trace.c` | 120 (4 s) | Per-frame interval and cumulative drift against a perfect 30 FPS clock. Frame 55 is a deliberate 44 ms hitch; hitch intervals (> 1.25 × target) are left out of the drift sum for both limiters. | `data/run1-3.csv` |
| `trace_nh.c` | 900 (30 s) | Frametime over 30 s, no injected hitches. | `data/frametime-run1-8.csv` |

CSV columns: `frame, fl_ms, rel_ms, fl_drift, rel_drift` (framelock interval,
relative-sleep interval, and the cumulative drift of each, all in ms).

Recorded results on one Linux laptop:

- **Drift (4 s):** relative sleep +18.0, +19.3, +19.2 ms (runs 1–3);
  framelock under 0.001 ms. A later run on the same machine under heavier load
  gave +26.6 ms for relative sleep, so treat ~+18 ms as typical, not fixed.
- **Frametime (30 s):** framelock was within ±0.1 ms of 33.333 ms on 96.9–99.8%
  of frames in 7 of 8 runs (run 1, on a busy system, was 77.3%); relative sleep
  was 7.3–19.0%. The chart shows run 6, the cleanest; the other framelock runs
  had a few spikes from late OS wake-ups.

## Build and run

From this folder (needs only a C compiler and libm):

```bash
cc -O2 -o trace trace.c -lm
cc -O2 -o trace_nh trace_nh.c -lm
./trace    > data/run4.csv
./trace_nh > data/frametime-run9.csv
```

Each run takes the test length twice (once per limiter): about 8 s and 60 s.
Close heavy background apps for steadier numbers.

## Charts

Sources are in `charts/`:

- `charts.html`: clock drift (`?c=1`), frame pacing (`?c=2`), latency (`?c=3`)
  and the how-it-works schematic (`?c=4`). Reads `data.js` (run 1 of `trace.c`).
- `frametime.html`: the 30 s frametime chart. Reads `ftdata.js` (frametime run 6).
- `render.sh`: renders all five into `../assets/`.

The latency chart is an estimate (frames in flight × 33.3 ms, from the numbers
in the main README), and the how-it-works chart is a schematic: only the 32.7 ms
queue-lock time is measured, other block lengths are illustrative.

To use new data, regenerate `data.js` / `ftdata.js` from your CSVs (they are
plain `const TRACE = {fl_ms, rel_ms, fl_drift, rel_drift}` and
`const FT = {fl, rel}` arrays). Note the titles and annotations in the HTML
(for example "+18.0 ms" and the stats table) are written by hand and need
updating to match.

To re-render, use headless Chrome or Chromium: each page is a 1600×900
screenshot at device scale 2, giving 3200×1800 PNGs.

```bash
./charts/render.sh              # all charts
./charts/render.sh drift        # one: frametime | pacing | drift | latency | how
# Flatpak Chrome:
CHROME="flatpak run --filesystem=$(git rev-parse --show-toplevel) com.google.Chrome" ./charts/render.sh
```

The pages load the Geist font from Google Fonts, so rendering needs network
access for an exact match.
