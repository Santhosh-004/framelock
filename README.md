# framelock

**A tiny (~600-line C) Vulkan FPS limiter for Linux gaming that matches native in-game frame pacing and latency.**

Works with **DX12 (VKD3D-Proton)** (VSync ON & OFF), **DX11/10/9 (DXVK)**, and **native Vulkan** games across Steam, Heroic, Lutris, and Proton. Completely dormant unless `FRAMELOCK=1` is set — pair it with MangoHud as a display-only FPS overlay.

![Frametime graph over 30 seconds at a 30 FPS cap: framelock stays flat on 33.3 ms while a MangoHud-style relative sleep jitters a few tenths of a millisecond above target](assets/frametime-30fps.png)

![Dot plot of how late each of 120 frames starts: framelock within ±4 µs of target, MangoHud-style relative sleep 67 to 255 µs late on every frame](assets/frame-pacing-lateness.png)

![Line chart of frame start drift against a perfect 30 FPS clock over 4 seconds: MangoHud-style relative sleep slips +18.0 ms, framelock stays at 0.5 µs](assets/clock-drift-4s.png)

![Estimated frames queued between game and screen at 30 FPS in DX12: MangoHud default 3 frames (~100 ms), MangoHud late mode 2 (~67 ms), in-game cap 1 (~33 ms), framelock 1 (~33 ms)](assets/latency-frames-queued.png)

<sub>Frametime, pacing and drift charts are CPU timing tests of framelock's `limiter.h` vs a MangoHud-style relative sleep, not in-game captures; the latency chart is an estimate from frames in flight. Sources and data: [`bench/`](bench/).</sub>

---

## Why Traditional Limiters Still Stutter on Linux (Even With a Flat Graph)

If you have ever locked a DX12 game under Proton to 30 or 60 FPS with MangoHud and wondered why it still feels choppy even when the frametime graph looks flat:

1. **Present-blocking freezes VKD3D-Proton's queue lock.** Sleeping inside `vkQueuePresentKHR` holds `vkd3d_queue_acquire()` for ~98% of every frame (`32.7 ms`), backs up a 3-frame pipeline queue (~100 ms latency), and feeds jittery timing back to the game loop.
2. **Relative sleeps drift out of sync with your monitor.** Accumulating Linux timer slack drifts about `+18 ms` in just 4 seconds at 30 FPS (varies by machine) — slipping past a full 120 Hz display refresh (`8.33 ms`) about every 2 seconds.
3. **`framelock` paces on the sync thread with a fixed grid.** It starts every frame right on beat with **0.0 ms** GPU queue lock held, **0.000 ms** steady jitter, and **1 active frame** in flight — matching native in-game smoothness and latency.

---

## Quick Install & Usage

### Prerequisites

- `gcc` (or `clang`) and `make`
- Vulkan headers:
  - **Fedora:** `sudo dnf install vulkan-headers`
  - **Arch / SteamOS:** `sudo pacman -S vulkan-headers`
  - **Debian / Ubuntu:** `sudo apt install libvulkan-dev`

### Install

```bash
git clone https://github.com/Santhosh-004/framelock.git
cd framelock

# Native Linux (Steam, Lutris, native Vulkan games):
./install.sh --native

# Heroic Games Launcher (Flatpak):
./install.sh --heroic
```

### Steam Launch Options

```bash
FRAMELOCK=1 FRAMELOCK_FPS=60 %command%
```

### Heroic Games Launcher

Open **Game → Settings → Advanced → Environment Variables** and add:

- `FRAMELOCK` = `1`
- `FRAMELOCK_FPS` = `30` *(supports exact decimals too, e.g. `29.9994` for a `119.998 Hz` screen)*

> **Tip:** Set the game's built-in FPS limit to **Unlimited** and remove `fps_limit` from `MangoHud.conf` so two limiters don't fight each other. MangoHud can stay on as a display-only overlay.

To remove:

```bash
./uninstall.sh
```

---

## MangoHud vs `framelock`

| Metric / Behavior | MangoHud (`early`, default) | MangoHud (`late`) | `framelock` v3 |
|---|---|---|---|
| **In-game feel (DX12)** | Constant micro-stutter | Much better, occasional hiccups | **Silky smooth (matches in-game cap)** |
| **Pipeline latency (30 FPS DX12)** | ~100 ms (3-frame queue) | ~67 ms (2-frame queue) | **~33 ms (1 active frame · -67%)** |
| **Pacing point (DX12 VSync OFF)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitSemaphores` (`vkd3d-swapchain-sync`)** |
| **Pacing point (DX12 VSync ON)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitForPresent2KHR` / `vkWaitForPresentKHR`** |
| **GPU queue lock held / frame** | ~32.7 ms (98%) | ~32.7 ms (98%) | **0.0 ms** |
| **Clock drift (4 s @ 30 FPS)** | ~+18 ms (varies by machine) | ~+18 ms (varies by machine) | **0.000 ms** |
| **Fractional caps (`29.9994`, `59.94`)** | Integer only | Integer only | **Full double precision** |
| **Adaptive OS oversleep recovery** | No | No | **Yes** |
| **Clean hitch recovery (no short catch-up)** | No | No | **Yes** |
| **Pairs with MangoHud HUD** | N/A | N/A | **Yes** (display-only) |

---

## Technical Deep Dive & Real Telemetry

Actual lines from `framelock.log` during live gameplay in The Witcher 3 Remastered (2026) (DX12, 1440p, RTX 3050 Mobile, `119.998 Hz`, `FRAMELOCK_FPS=29.9994`, `VSync=false`):

```text
01:48:15 [3177 witcher3.exe] detected swapchain completion timeline semaphore (0x5555833353d0, val=2)
01:48:16 [3177 witcher3.exe] pacing at vkWaitSemaphores (swapchain sync thread, zero queue-lock)
01:49:16 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.331 max=33.337 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.01 max=33.38 ms | headroom avg=33.32 ms margin=1848us
01:49:26 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.332 max=33.336 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1787us
01:49:36 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.334 max=33.334 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1789us
```

<details>
<summary><strong>Expand: Pipeline Architecture</strong></summary>

![Schematic thread timeline of one 33.3 ms frame: MangoHud sleeps on the queue thread inside vkQueuePresentKHR holding the queue lock for 32.7 ms, while framelock sleeps on the swapchain sync thread in vkWaitSemaphores and leaves the queue thread free](assets/how-it-works-wait-points.png)

<sub>Schematic: the 32.7 ms lock time is measured, other block lengths are illustrative.</sub>

</details>

---

## Environment Variables

| Variable | Default | Description |
|---|---|---|
| `FRAMELOCK` | *(unset)* | Set to `1` to activate the layer (`DISABLE_FRAMELOCK=1` force-disables) |
| `FRAMELOCK_FPS` | `0` (measure only) | Target FPS (`> 0` to `1000`, supports arbitrary decimals like `29.9994` or `59.94`) |
| `FRAMELOCK_MODE` | `auto` | `auto` (sync-thread pacing with automatic fallback), `before`, or `after` (`wait` is an alias for `auto`) |
| `FRAMELOCK_SPIN_US` | `1500` | Final busy-wait window in µs (`0`–`8000`; `0` = pure kernel sleep) |
| `FRAMELOCK_LOG` | `framelock.log` next to `.so` | Custom telemetry log path |

## Running Tests

```bash
make test
```

Runs both `test_limiter` (fractional-rate precision, hitch recovery with zero short catch-up frames, adaptive oversleep compensation) and `test_layer` (mock-ICD Vulkan layer integration suite covering VKD3D VSync-OFF `vkWaitSemaphores`, VSync-ON `vkWaitForPresent2KHR`, teardown/recreation, and fallback).

## License

[MIT](LICENSE)
