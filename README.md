# framelock

**A tiny (~600-line C) Vulkan implicit layer that delivers in-game-grade, microsecond-accurate frame pacing for Linux gaming — eliminating the DX12 micro-stutter that plagues traditional present-blocking FPS limiters like MangoHud.**

- Works out of the box with **DX12 (VKD3D-Proton)** (both VSync **ON** and **OFF**), **DX11/10/9 (DXVK)**, and **native Vulkan** games
- **0.0 ms** Vulkan queue lock held during sleep — never starves GPU command submission
- **0.000 ms** steady-state interval jitter (`sd`) and **0.000 ms** cumulative clock drift
- Completely dormant unless `FRAMELOCK=1` is set — pair with MangoHud as a display-only HUD

![Real-world Witcher 3 DX12 telemetry comparing present-blocking limiters vs framelock v3](assets/witcher3-real-world.png)

---

## The Problem: Why MangoHud's Default Limiter Stutters on DX12 (Even With a Flat Frametime Graph)

If you have ever locked a DX12 game under Proton/VKD3D-Proton to 30 or 60 FPS with MangoHud and thought *"why does this feel stuttery when the frametime graph is completely flat?"*, three things are happening under the hood:

1. **Sleeping inside `vkQueuePresentKHR` freezes VKD3D-Proton's direct command queue.**
   In VKD3D-Proton, `vkQueuePresentKHR` executes on the D3D12 direct queue submission thread while holding `vkd3d_queue_acquire()`. Sleeping ~32 ms inside `vkQueuePresentKHR` holds that lock for ~98% of every frame, starving GPU command submissions, backing up 3 frames in flight (~100 ms latency), and feeding jittery wake-up times (`dt`) back to the game simulation thread.
2. **Relative sleeps drift slow and slip against your monitor.**
   A relative sleep (`nanosleep(target - elapsed)`) accumulates Linux kernel timer slack and scheduling jitter on every frame. At a 30 FPS cap, a relative limiter drifts **+11.5 ms in just 4 seconds**, crossing an entire 120 Hz display refresh (`8.33 ms`) every ~3 seconds and causing periodic judder that MangoHud's own graph cannot see (because it measures its own pacing).
3. **Even `vkWaitForPresent[2]KHR` hooks miss VSync-OFF games.**
   When VSync is disabled (`IMMEDIATE` / `MAILBOX`), VKD3D-Proton skips `vkWaitForPresentKHR` and `vkWaitForPresent2KHR` entirely. Instead, its dedicated `vkd3d-swapchain-sync` thread waits on a post-present completion timeline semaphore via `vkWaitSemaphores` right before releasing the game's frame-latency semaphore.

![Pipeline architecture comparison: present-blocking Vulkan layers vs framelock v3 sync-thread pacing](assets/pipeline-architecture.png)

---

## How `framelock` Fixes It

`framelock` paces frames at the **exact point where the game is released to start its next frame**, with **zero Vulkan locks held**:

| Scenario | Pacing Point | Queue Lock Held |
|---|---|---|
| **DX12 (VKD3D-Proton), VSync OFF** (`IMMEDIATE`/`MAILBOX`) | Auto-detects VKD3D's post-present completion timeline semaphore (`vkQueueSubmit2` / `vkQueueSubmit`) and paces right after `vkWaitSemaphores` on `vkd3d-swapchain-sync` | **0.0 ms** |
| **DX12 (VKD3D-Proton) & DXVK, VSync ON** (`FIFO`/`FIFO_RELAXED`) | Paces right after `vkWaitForPresent2KHR` / `vkWaitForPresentKHR` on the swapchain sync thread | **0.0 ms** |
| **Native Vulkan / fallback** | Seamlessly falls back to lock-free before-present pacing, and switches back automatically if sync-thread waits resume (e.g. toggling VSync mid-game) | — |

### Timing Core Highlights (`limiter.h`)

- **Exact double-precision timeline grid:** Deadlines are computed from a fixed anchor (`t0 + round(k * 1e9 / fps)`), eliminating cumulative drift even for fractional targets like `29.9994` (`119.998 Hz ÷ 4`) or `59.94`.
- **Two-phase lock-free wait:** Internal layer mutexes are held for nanoseconds to compute the deadline and are **never** held across sleeps, driver calls, or log writes.
- **Adaptive sleep + spin:** Uses `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` with `PR_SET_TIMERSLACK = 1 ns`, automatically widens the lead margin if the OS scheduler oversleeps, gently decays back to `FRAMELOCK_SPIN_US` (default `1500 µs`), and finishes with a short `pause` spin for sub-10 µs accuracy.
- **Double-judder-free hitch recovery:** Tiny jitter (`≤ 2 ms`) keeps the phase grid; real stalls or OS preemptions re-anchor immediately so the next frame gets a full, even interval instead of a jarring short catch-up frame.

---

## MangoHud vs `framelock` Comparison

| Feature / Metric | MangoHud (`early`, default) | MangoHud (`late`) | `framelock` v3 |
|---|---|---|---|
| **Pacing location (DX12 VSync OFF)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | `vkWaitSemaphores` (`vkd3d-swapchain-sync`) |
| **Pacing location (DX12 VSync ON)** | `vkQueuePresentKHR` | `vkQueuePresentKHR` | `vkWaitForPresent2KHR` / `vkWaitForPresentKHR` |
| **VKD3D direct queue lock held while sleeping** | ~32.7 ms / frame (98%) | ~32.7 ms / frame (98%) | **0.0 ms** |
| **Active frames in flight (DX12)** | 3 frames (~100 ms) | 2–3 frames | **1 active frame (~33 ms)** |
| **Clock model** | Relative sleep | Relative sleep | **Exact double-precision fixed grid** |
| **Cumulative clock drift (4 s @ 30 FPS)** | +11.5 ms (slips >1× 120 Hz refresh) | +11.5 ms | **0.000 ms** |
| **Fractional refresh targets (`29.9994`, `59.94`)** | Integer FPS only | Integer FPS only | **Full double precision** |
| **Adaptive OS oversleep compensation** | No | No | **Yes** |
| **Hitch recovery without short catch-up frames** | No | No | **Yes** |
| **Witcher 3 DX12 arrival max spike (10 s windows)** | Stutters constantly | Occasional hiccups | **33.36 ms (vs 39.6–51.2 ms present-blocking)** |
| **Witcher 3 DX12 lock interval `sd`** | — | — | **0.000 ms (0 oversleeps, 0 hitches)** |
| **Can be used alongside MangoHud overlay?** | N/A | N/A | **Yes** (remove `fps_limit` from `MangoHud.conf`) |

---

## Timing & Drift Benchmark

Reproducible 120-frame real-time trace at 30.000 FPS (`33.333 ms` target) with an identical simulated 44 ms shader hitch at Frame 55:

![Timing precision, hitch recovery, and cumulative clock drift benchmark](assets/timing-benchmark.png)

### Real Gameplay Telemetry (The Witcher 3 Next-Gen DX12, 1440p, RTX 3050 Mobile)

Actual lines captured in `framelock.log` during live gameplay (`119.998 Hz` display, `FRAMELOCK_FPS=29.9994`, `VSync=false`):

```text
01:48:15 [3177 witcher3.exe] detected swapchain completion timeline semaphore (0x5555833353d0, val=2)
01:48:16 [3177 witcher3.exe] pacing at vkWaitSemaphores (swapchain sync thread, zero queue-lock)
01:49:16 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.331 max=33.337 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.01 max=33.38 ms | headroom avg=33.32 ms margin=1848us
01:49:26 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.332 max=33.336 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1787us
01:49:36 [3177 witcher3.exe] lock    fps=30.00 | interval avg=33.334 sd=0.000 min=33.334 max=33.334 ms | hitches(>1.25x)=0 late=0 resync=0 oversleep=0 | arrival sd=0.00 max=33.36 ms | headroom avg=33.32 ms margin=1789us
```

Compare that against present-blocking pacing (`vkQueuePresentKHR`) on the exact same machine and scene:
- Arrival max spikes dropped from **39.64 ms** (up to **51.21 ms**) down to **33.36 ms**.
- `vkd3d_queue` lock time dropped from **32.7 ms/frame** to **0.0 ms**.
- Visible micro-stutters went from constant/periodic to **completely gone** — matching the smoothness of the in-game limiter.

---

## Installation

### Prerequisites

- `gcc` (or `clang`) and `make`
- Vulkan headers:
  - **Fedora:** `sudo dnf install vulkan-headers`
  - **Arch / SteamOS:** `sudo pacman -S vulkan-headers`
  - **Debian / Ubuntu:** `sudo apt install libvulkan-dev`

### Build & Install

```bash
git clone https://github.com/Santhosh-004/framelock.git
cd framelock

# Native Linux (Steam, Lutris, native Vulkan games):
./install.sh --native

# Heroic Games Launcher (Flatpak):
./install.sh --heroic
```

`install.sh` compiles `libframelock.so`, performs an atomic swap (safe even while a game is running), and writes the Vulkan implicit layer manifest. The layer stays **100% dormant** unless `FRAMELOCK=1` is set.

To remove:

```bash
./uninstall.sh          # removes both native and Heroic Flatpak installs
```

---

## Usage

### Steam Launch Options

```bash
FRAMELOCK=1 FRAMELOCK_FPS=60 %command%
```

### Heroic Games Launcher

Open **Game → Settings → Advanced → Environment Variables** and add:

- `FRAMELOCK` = `1`
- `FRAMELOCK_FPS` = `30` (or match your monitor's exact refresh ÷ N, e.g. `29.9994` for a `119.998 Hz` display)

> **Tip:** Disable the game's own FPS cap (set to Unlimited) and remove any `fps_limit` line from `MangoHud.conf` so two limiters never fight each other. MangoHud can stay enabled as a display-only overlay.

### Environment Variables

| Variable | Default | Description |
|---|---|---|
| `FRAMELOCK` | *(unset)* | Set to `1` to activate the layer (`DISABLE_FRAMELOCK=1` force-disables) |
| `FRAMELOCK_FPS` | `0` (measure only) | Target FPS (`> 0` to `1000`, supports arbitrary decimals like `29.9994` or `59.94`) |
| `FRAMELOCK_MODE` | `auto` | `auto` (sync-thread pacing with automatic fallback), `before`, or `after` (`wait` is an alias for `auto`) |
| `FRAMELOCK_SPIN_US` | `1500` | Final busy-wait window in µs (`0`–`8000`; `0` = pure kernel sleep) |
| `FRAMELOCK_LOG` | `framelock.log` next to `.so` | Custom telemetry log path |

---

## Running Tests

```bash
make test
```

Runs both:
1. **`test_limiter`** — verifies steady-state precision at fractional `29.9994 fps`, hitch recovery with zero short catch-up frames, adaptive oversleep compensation, and compares against relative `nanosleep`.
2. **`test_layer`** — loads `libframelock.so` via `dlopen` against a mock Vulkan ICD and verifies VKD3D-Proton VSync-OFF `vkWaitSemaphores` pacing (asserting concurrent `vkQueuePresentKHR` never stalls), one-shot main-thread drain immunity, dynamic VSync ON↔OFF toggling, semaphore/swapchain recreation, and native-Vulkan fallback.

---

## License

[MIT](LICENSE)
