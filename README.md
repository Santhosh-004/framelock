<p align="center">
  <img src="assets/poster-hero.png" alt="FRAMELOCK — Butter-smooth FPS capping for Linux gaming" width="100%" />
</p>

<h1 align="center">framelock</h1>

<p align="center">
  <strong>Finally, a 30 or 60 FPS cap on Linux that actually feels smooth.</strong><br/>
  A tiny (~600-line C) Vulkan layer that eliminates the hidden micro-stutter of traditional FPS limiters like MangoHud — completely free, open source, and works with Steam, Heroic, Lutris &amp; Proton.
</p>

---

## Why Other Limiters Stutter — And How `framelock` Fixes It

Ever lock a game on Linux to 30 or 60 FPS with MangoHud and wonder *"why does it still feel choppy when the frametime graph is totally flat?"*

Other limiters slam the brakes **at the very end of the pipeline** right before frames hit your screen — creating a hidden traffic jam of queued frames and uneven pacing. **`framelock` acts like a precision metronome at the start of every frame**, releasing each frame right on beat so it flows straight to your screen with zero stutter and lower input lag.

<p align="center">
  <img src="assets/poster-how-it-works.png" alt="Why other FPS limiters stutter and how FRAMELOCK fixes it" width="100%" />
</p>

<p align="center">
  <img src="assets/poster-features.png" alt="FRAMELOCK key features: Zero Stutter, Zero Drift, 3x Less Lag, Works Everywhere" width="100%" />
</p>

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

The layer stays **100% dormant** unless `FRAMELOCK=1` is set — it never touches your other games.

### Steam Launch Options

```bash
FRAMELOCK=1 FRAMELOCK_FPS=60 %command%
```

### Heroic Games Launcher

Open **Game → Settings → Advanced → Environment Variables** and add:

- `FRAMELOCK` = `1`
- `FRAMELOCK_FPS` = `30` *(or match your monitor's exact refresh ÷ N, e.g. `29.9994` for a `119.998 Hz` display)*

> **Tip:** Set the game's built-in FPS cap to **Unlimited** and remove any `fps_limit` line from `MangoHud.conf` so two limiters never fight each other. You can keep MangoHud enabled as a display-only FPS overlay!

To uninstall:

```bash
./uninstall.sh
```

---

## MangoHud vs `framelock`

| Feature / Metric | MangoHud (`early`, default) | MangoHud (`late`) | `framelock` v3 |
|---|---|---|---|
| **How it feels in DX12 games** | Constant micro-stutter | Much better, occasional hiccups | **Silky smooth (matches in-game limiter)** |
| **Pacing location (DX12 VSync OFF)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitSemaphores` (`vkd3d-swapchain-sync`)** |
| **Pacing location (DX12 VSync ON)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | **`vkWaitForPresent2KHR` / `vkWaitForPresentKHR`** |
| **VKD3D direct queue lock held while sleeping** | ~32.7 ms / frame (98%) | ~32.7 ms / frame (98%) | **0.0 ms** |
| **Active frames in flight (DX12)** | 3 frames (~100 ms) | 2–3 frames | **1 active frame (~33 ms)** |
| **Clock model** | Relative sleep | Relative sleep | **Exact double-precision fixed grid** |
| **Cumulative clock drift (4 s @ 30 FPS)** | +11.5 ms (slips >1× 120 Hz refresh) | +11.5 ms | **0.000 ms** |
| **Fractional refresh targets (`29.9994`, `59.94`)** | Integer FPS only | Integer FPS only | **Full double precision** |
| **Adaptive OS oversleep compensation** | No | No | **Yes** |
| **Hitch recovery without short catch-up frames** | No | No | **Yes** |
| **Works alongside MangoHud overlay** | N/A | N/A | **Yes** (display-only HUD) |

---

## Measured Benchmarks & Under the Hood

### Real Gameplay Telemetry (The Witcher 3 Next-Gen DX12, 1440p, RTX 3050 Mobile)

![Real-world Witcher 3 DX12 telemetry comparing present-blocking limiters vs framelock v3](assets/witcher3-real-world.png)

Actual telemetry from `framelock.log` during live gameplay (`119.998 Hz` display, `FRAMELOCK_FPS=29.9994`, `VSync=false`):

```text
01:48:15 [3177 witcher3.exe] detected swapchain completion timeline semaphore (0x5555833353d0, val=2)
01:48:16 [3177 witcher3.exe] pacing at vkWaitSemaphores (swapchain sync thread, zero queue-lock)
01:49:16 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.331 max=33.337 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.01 max=33.38 ms | headroom avg=33.32 ms margin=1848us
01:49:26 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.332 max=33.336 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1787us
01:49:36 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.334 max=33.334 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1789us
```

### Technical Deep Dive: Pipeline Architecture & Timing Core

<details>
<summary><strong>Click to expand: DX12 VKD3D-Proton Pipeline Diagram &amp; Timing Precision Benchmark</strong></summary>

#### Why `vkQueuePresentKHR` Starves DX12 — And Why `vkWaitForPresent[2]KHR` Alone Isn't Enough

1. In **VKD3D-Proton**, `vkQueuePresentKHR` runs on the D3D12 direct queue submission thread while holding `vkd3d_queue_acquire()`. Sleeping inside `vkQueuePresentKHR` freezes GPU command submission for ~98% of every frame.
2. When **VSync is OFF** (`IMMEDIATE` / `MAILBOX`), VKD3D-Proton skips `vkWaitForPresentKHR` and `vkWaitForPresent2KHR` completely — its `vkd3d-swapchain-sync` thread waits on a post-present completion timeline semaphore via `vkWaitSemaphores` instead.
3. `framelock` auto-detects that semaphore (via `vkQueueSubmit2`/`vkQueueSubmit`), paces **lock-free** right after `vkWaitSemaphores` (or `vkWaitForPresent2KHR`/`vkWaitForPresentKHR` when VSync is ON), and seamlessly falls back to lock-free before-present pacing for native Vulkan games.

![Pipeline architecture comparison: present-blocking Vulkan layers vs framelock v3 sync-thread pacing](assets/pipeline-architecture.png)

#### Frame-by-Frame Timing, Hitch Recovery & Clock Drift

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

Runs both `test_limiter` (steady-state precision, hitch recovery with zero short catch-up frames, adaptive oversleep compensation) and `test_layer` (mock-ICD Vulkan layer integration test for VKD3D VSync-OFF `vkWaitSemaphores`, VSync-ON `vkWaitForPresent2KHR`, teardown/recreation, and fallback).

## License

[MIT](LICENSE)
