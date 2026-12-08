# framelock

**A tiny (~600-line C) Vulkan FPS limiter for Linux gaming that actually feels as smooth as an in-game cap.**

Works with **DX12 (VKD3D-Proton)** (VSync ON & OFF), **DX11/10/9 (DXVK)**, and **native Vulkan** games across Steam, Heroic, Lutris, and Proton. Stays 100% dormant unless `FRAMELOCK=1` is set — pair it with MangoHud as a display-only FPS overlay.

![Same 30 FPS, completely different feel — bar chart comparison of MangoHud / present-blocking limiters vs framelock](assets/hero-comparison.png)

---

## Why Traditional Limiters Still Stutter on Linux (Even With a Flat Graph)

If you have ever locked a DX12 game under Proton to 30 or 60 FPS with MangoHud and wondered why it still feels choppy even when the frametime graph looks completely flat:

1. **Other limiters sleep in the wrong place.** They pause inside `vkQueuePresentKHR`, which in VKD3D-Proton freezes the direct command queue lock for ~98% of every frame, piles up a 3-frame backlog, and feeds jittery timing back to the game loop.
2. **Relative sleeps drift out of sync with your monitor.** Sleeping relative to the previous frame accumulates Linux timer slack (+11.5 ms in 4 seconds at 30 FPS), slipping past a full 120 Hz display refresh every few seconds.
3. **`framelock` paces on the sync thread with a fixed grid.** It starts every frame right on beat with **0.0 ms** of GPU queue lock held, **0.000 ms** steady jitter, and **1 active frame** in flight — matching the smoothness and feel of a native in-game cap.

![Worst frame spike every 10 seconds in The Witcher 3 — traditional present-blocking limiter vs framelock](assets/smoothness-graph.png)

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
| **Pacing point (DX12 VSync OFF)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitSemaphores` (`vkd3d-swapchain-sync`)** |
| **Pacing point (DX12 VSync ON)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitForPresent2KHR` / `vkWaitForPresentKHR`** |
| **GPU queue lock held / frame** | ~32.7 ms (98%) | ~32.7 ms (98%) | **0.0 ms** |
| **Active frames in flight** | 3 frames (~100 ms) | 2–3 frames | **1 active frame (~33 ms)** |
| **Clock drift (4 s @ 30 FPS)** | +11.5 ms | +11.5 ms | **0.000 ms** |
| **Fractional caps (`29.9994`, `59.94`)** | Integer only | Integer only | **Full double precision** |
| **Adaptive OS oversleep recovery** | No | No | **Yes** |
| **Clean hitch recovery (no short catch-up)** | No | No | **Yes** |
| **Pairs with MangoHud HUD** | N/A | N/A | **Yes** (display-only) |

---

## Technical Deep Dive & Real Telemetry

Actual lines from `framelock.log` during live gameplay in The Witcher 3 Next-Gen (DX12, 1440p, RTX 3050 Mobile, `119.998 Hz`, `FRAMELOCK_FPS=29.9994`, `VSync=false`):

```text
01:48:15 [3177 witcher3.exe] detected swapchain completion timeline semaphore (0x5555833353d0, val=2)
01:48:16 [3177 witcher3.exe] pacing at vkWaitSemaphores (swapchain sync thread, zero queue-lock)
01:49:16 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.331 max=33.337 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.01 max=33.38 ms | headroom avg=33.32 ms margin=1848us
01:49:26 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.332 max=33.336 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1787us
01:49:36 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.334 max=33.334 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1789us
```

<details>
<summary><strong>Expand: Pipeline Architecture &amp; 120-Frame Drift / Hitch Benchmark</strong></summary>

![Pipeline architecture comparison: present-blocking Vulkan layers vs framelock v3 sync-thread pacing](assets/pipeline-architecture.png)

![Timing precision, hitch recovery, and cumulative clock drift benchmark](assets/timing-benchmark.png)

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
