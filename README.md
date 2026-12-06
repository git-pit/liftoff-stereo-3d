# Liftoff Stereo 3D

Adds **Stereoscopic 3D** to Liftoff's built-in XR goggles mode (Options > Graphics > XR Goggles).
Each eye gets its own view of the flight camera, shown on the game's virtual screen in the headset.
Menus stay 2D.

Tested with a PSVR2 on SteamVR (OpenXR), RTX 4080 SUPER, Ryzen 7 5800X3D, game at 3440x1440.

## Install

```powershell
.\build.ps1 -Install
```

This builds both parts, runs the layer tests, and copies BepInEx 5.4.23.5 plus the mod into the
game folder (an existing `BepInEx.cfg` is kept; it needs `HideManagerGameObject = true`).
It also adds `gfx-enable-gfx-jobs=1` to `Liftoff_Data\boot.config`, which turns on Unity graphics
jobs: render work moves off the main thread, and stereo needs that for full frame rate (see Performance).
`.\build.ps1 -Uninstall` removes the mod (with its config and snapshot) and that line from the game
again, and BepInEx too unless other BepInEx mods are installed. If `boot.config` already sets
`gfx-enable-gfx-jobs` to another value, `-Install` leaves it alone and warns.

Game updates and Steam's "verify game files" restore the original `boot.config` (an update on
2026-12-06 did). The mod puts the line back itself at the next game start and logs an error asking
for one restart (`[Performance] AutoEnableGraphicsJobs`, on by default); `-Install` fixes it too.
The log says which mode Unity runs in (`LegacyJobified (graphics jobs on)`).

Build requirements: Visual Studio C++ build tools (for the OpenXR layer) and the .NET SDK
(its C# compiler builds the plugin against the game's own assemblies).

Liftoff notices mods and pauses its competitive features while they are installed.

## Use

In Options > Graphics > XR Goggles, with **Enable XR goggles** on:

- **Stereoscopic 3D**: on or off.
- **3D Effect Strength** (shown while stereo is on): 0–300%. 100% places the eye cameras 6.4 cm
  apart, an average eye distance; higher values exaggerate depth.
- **Headset Detail (LOD)** (shown while stereo is on): 0.25, 0.35, 0.5, 0.75 or Game (the quality
  preset's own LOD bias). Lower values switch to simpler models sooner in the headset only, which
  cuts the CPU's draw-call work; 0.5 holds 120 fps in busy areas. It sets `EyeLodBias`.
- **XR Resolution**: Monitor (the game window's size, each eye squeezed to half of it), or each
  eye's image at 480p, 720p, 1080p, 1440p or 2160p. While the goggles show the game, the game
  window is set to one eye's size (the HUD and menus lay out at it) and put back when they stop,
  when you pick Monitor, and when the game quits.
- **XR Aspect** (with an XR Resolution): 4:3, 16:9 or 21:9; each eye is rows × aspect wide
  (1280x720 at 720p 16:9).
- **Screen size** (the game's own slider): up to `[XR] MaxScreenSize` (default 120°, the game
  stops at 60°), but never larger than fits inside your headset's view.
- **Screen Curve** (hidden while Immersive is on): Flat to 100% in 5% steps, `[XR] ScreenCurve`
  (default 0 = flat). 100% bends the screen into a cylinder centred on your head; in between the
  radius is the screen distance divided by the fraction (50% = 4 m). The edges stay where the flat
  screen's are; the 2D screen curves too. Needs cylinder layers in the OpenXR runtime (SteamVR has
  them); otherwise the screen stays flat and the log says so.
- **Immersive** (shown while stereo is on): see below.

### Immersive mode

With **Immersive** on (`[XR] Mode = Immersive`), the game fills the headset's whole view instead of
a virtual screen:

- **View**: each eye is rendered with that eye's own field of view and from its real position, as
  the headset reports them (off-centre per eye, like any VR game). It stays **head-locked**, like
  real FPV goggles: the image moves with your head.
- **Depth**: 100% 3D Effect Strength puts the eye cameras at your own eye distance, so the world is
  life-size. Immersive has its own strength (`[XR] ImmersiveEffectStrength`, default 100%), and
  the slider adjusts whichever mode is on. That way a strength exaggerated for the screen mode
  doesn't shrink the immersive world.
- **Render Scale** replaces XR Resolution and XR Aspect while Immersive is on
  (`[XR] ImmersiveRenderScale`, default 50%). Each eye renders at that percentage of SteamVR's
  recommended eye image, which already includes SteamVR's own resolution setting. The log shows
  the size, e.g. `3400x3468 ... Render Scale 50% renders 1700x1734 per eye`.
- **HUD**: drawn on a panel ahead of you, `[XR] ImmersiveHudSize` (default 50° diagonal) at
  `[XR] ImmersiveHudDistance` (default 2 m). Checkpoint markers sit on their gates. The HUD panel
  assumes parallel eye views; on headsets with canted displays (e.g. Pimax), turn on parallel
  projections in the headset's software.
- **Effects**: effects that assume a centred view are off for the eyes: ambient occlusion
  (`[XR] ImmersiveAmbientOcclusion = true` keeps it), temporal anti-aliasing and the fisheye lens.
- **Menus and the pause screen** stay on the 2D screen.

Measured on Marina Bay at 120 Hz, the game's LOD: screen 720p 94 fps; immersive 25–50% 106–107 fps
(limited by draw calls, not resolution); 75% 88 fps (GPU-bound).

### Screen size and the headset's view

The screen can never be larger than the headset shows. From the headset's real per-eye field of
view, the screen's aspect, its vertical offset and its curve, the plugin works out the largest
screen that fits in both eyes. The game's Screen Size slider stops there; on a PSVR2 that is 93° at
16:9, 80° at ±20° offset. It is logged as `Screen size: the headset fits a screen of X° ...`. The
OpenXR layer also shrinks any screen that would still reach past the view; the status line counts
those frames (`shrunk to fit the headset`).

The same settings are `[XR] Resolution` and `[XR] Aspect` in the config. Each choice is logged as
`XR frame: ...` with the actual size of each eye and how it reaches the headset:

- **Side by side** through the game's own swapchain, when the pair fits (up to 2160p 16:9).
- **The OpenXR layer's own swapchain per eye** (Direct3D 11) when the pair is wider than the
  goggles accept (2160p 21:9). `[XR] LayerSwapchains`: `Auto` (default), `Always` (every XR
  Resolution; no swapchain change when menus switch to 2D) or `Never` (too-wide pairs are shrunk).
- **Window capped**: a window can't be larger than the display. The eyes keep the XR Resolution,
  and the window-sized HUD is drawn over each full-resolution eye (`HudCompositor`).

**Crash-safe restore:** the window size to put back is saved in the config
(`[XR] RestoreResolution`) before the mod changes it. If the game quits or crashes with an XR
Resolution applied, the next start puts the window back (logged as `the game last closed with the
XR window size ...; putting back ...`).

Your eye distance (IPD) is read from the headset automatically (logged as `headset IPD`), so far
scenery sits at infinity. There is no IPD slider; `AutoIpd = false` plus `ScreenSeparation` in the
config sets it by hand.

**Checkpoint markers** (the race's gate icons) sit at their gate's depth: while stereo is drawn the
game's marker images are hidden and the same sprites are drawn into each eye where that eye sees
the gate. Arrows at the screen's edge stay at HUD depth, as does the locator with the distance
text. With the fisheye lens on, markers stay as the game draws them. The in-game marker option
still works. If `SkipMonitorRender` is off, the monitor's own render has no markers while stereo
is drawn.

**Ctrl+F9** saves the stereo frame as sent to the headset to `BepInEx\stereo3d-snapshot.png`.
(F9 alone is the game's input overlay toggle, so Ctrl+F9 also toggles that; press F9 again.)

## How it works

- **Plugin** (`src/Plugin`, BepInEx): every frame, just before Unity renders the cameras, it renders
  the flight camera twice, moved half the camera separation left and right, into two eye targets.
  The HUD camera stays put, so the HUD sits at the virtual screen's depth in both eyes. The HUD is
  drawn over each eye at the game's screen size, so its text lays out exactly as on the monitor.
  The game's own render for the monitor is skipped and the monitor shows the left eye.
  The eyes are handed to the game's own XR goggles plugin in place of its screen capture: side by
  side in one frame, or to the layer's eye swapchains.
- **OpenXR API layer** (`src/Layer`, C++): sits between the game's goggles plugin and SteamVR.
  For frames the plugin marks as stereo, it splits the game's single screen quad into one quad per
  eye, spaced by your IPD, with the game's screen diagonal at one eye's aspect. A `Projection`
  mode is also available (`LayerMode`). It also times OpenXR for the log (below).
- **Foliage**: the game queues grass and straw once per frame for the flight camera, and Unity
  drops queued draws after that camera's first render. The plugin records those calls and queues
  them again for the second eye, so both eyes get the same foliage.
- **Markers**: the game keeps placing its (hidden) marker images; the plugin reads their screen
  rectangles and sprites and draws them into each eye's HUD texture with the UI's own material,
  shifted by the difference between where that eye and the centre camera see the gate.

## Performance

Two scene renders per frame cost far more than one, mostly in per-render work (draw calls, LOD
geometry, foliage instances, shadow casters). Without graphics jobs that work lands on the main
thread and caps the game below 90 fps. **With graphics jobs on, the game is GPU-bound**: at the
Fantastic preset on a 120 Hz headset, fps follows pixels and foliage, not draw-call work.

The GPU levers, in order of effect:

1. **XR Resolution.** 720p 16:9 (1280x720 per eye) holds **120 fps at Fantastic**. Larger
   presets drop below 120 (table below).
2. **SteamVR supersampling** (SteamVR > Video > Render Resolution). SteamVR's compositor shares
   the GPU; the test ran at 196% (3400x3468 per eye on PSVR2). Lower it if fps stays short.
3. `EyeResolution` and `EyeFoliageDensity` (below), which each gained ~4 fps at Fantastic.

For 120 Hz: set the headset to 120 Hz in SteamVR (SteamVR restarts to apply it), raise the game's
frame rate limit to at least the headset's rate and turn VSync off (Options > Graphics). The log
warns when the limit or VSync caps the game below the headset's refresh rate.

### Measured (2026-12-06)

PSVR2 at 120 Hz with SteamVR supersampling 196%, Fantastic, benchmark flight in the straw field,
graphics jobs on. The game ran on a 2880x1800 virtual display (remote session).

Per-eye XR Resolution:

| XR Resolution | Path | fps | frames over 12.5 ms | render thread frame |
|---|---|---|---|---|
| 480p 4:3 (640x480) | side by side 1280x480 | 120 | 0–1 of 1200 | 8.34 ms |
| 720p 16:9 (1280x720) | side by side 2560x720 | **120** | 0–2 of 1200 | 8.35 ms |
| 1440p 21:9 (3360x1440) | side by side, window capped 2880x1234 | 85 | ~10% | 11.8 ms |
| 2160p 16:9 (3840x2160) | side by side, window capped 2193x1234 (too small: that run hit the window-shrinking bug fixed on 2026-12-06) | 60 | ~7% | 16.8 ms |
| 2160p 21:9 (5040x2160) | layer eye swapchains | 50 | ~0.2% | 20.0 ms |

Monitor mode (1440x1440 per eye on that display):

| Preset | fps | eye pass (main) | render thread frame / eyes | batches | shadow casters |
|---|---|---|---|---|---|
| Good | 120 | 3.6 ms | 8.35 / 4.83 ms | ~1980 | 178 |
| Fantastic | 115–116 | 4.2 ms | 8.6 / 6.1 ms | ~2545 | ~706 |

At Fantastic each eye's flight camera takes ~1.8 ms on the main thread, the HUD camera 0.27 ms,
the foliage replay 0.03 ms.

Eye-only levers at Fantastic, Monitor mode, 10 windows each with `BenchmarkAB` (A = default,
B = lever):

| Lever | fps A → B | Verdict |
|---|---|---|
| `EyeResolution = 50` | 113.6 → 118.3 | GPU lever |
| `EyeFoliageDensity = 20` | 114.2 → 118.0 | GPU lever |
| `EyeShadowDistance = 80` | 116.6 → 116.7 | render thread eyes 6.10 → 5.83 ms, no fps gain |
| `EyeShadowCascades = 2` | 116.8 → 116.8 | no gain |
| `EyeOcclusionCulling = false` | 115.4 → 115.7 | no gain; keep on |
| `EyePixelLightCount = 1` | 115.6 → 114.5 | no effect (no extra lights in the scene) |
| `EyeEffectsOff = AmplifyOcclusionEffect` | 114.8 → 114.8 | no effect |

Earlier, at 90 Hz on the 3440x1440 monitor (1720x720 per eye): without graphics jobs 74–78 fps
(~10 ms main thread for both eyes); with them a steady 90 (4.5 ms).

**Vulkan** (`-force-vulkan` with native graphics jobs) does not work: the game's goggles plugin
refuses to start (`MissingVulkanExtensions: ... VK_NV_external_memory_capabilities
VK_KHR_timeline_semaphore`), and it has no Direct3D 12 backend. Stay on Direct3D 11.

### Settings

They only apply while stereo is drawn. The defaults keep the game's own quality, except foliage:

| Setting (`[Performance]`) | Default | Effect |
|---|---|---|
| `EyeResolution` | 100 | Per-eye render resolution: 100% = the XR Resolution, or with Monitor half the game resolution each way. 50–200. |
| `EyeFoliageDensity` | 50 | Grass/straw density in %. |
| `EyeFoliageShadows` | false | Grass/straw shadows. |
| `EyeLodBias` | 0 (game's) | Simpler models sooner with values below 1. Without graphics jobs, 0 means 0.5 (and the log warns). In heavy areas at 120 Hz the limit is Unity's render thread submitting draw calls, and 0.5 is the setting that holds 120 there (Marina Bay at 720p: 95 → 116 fps). |
| `EyeShadowDistance` | 0 (game's) | Shadow distance in metres. |
| `EyeShadowCascades` | 0 (game's) | 1, 2 or 4 shadow cascades. |
| `EyePixelLightCount` | 0 (game's) | Per-pixel lights. |
| `EyeOcclusionCulling` | true | The level's occlusion culling. |
| `EyeFarClip` | 0 (game's) | View distance in metres. |
| `EyeEffectsOff` | empty | Camera effects to drop in the headset, e.g. `AmplifyOcclusionEffect`. |
| `SkipMonitorRender` | true | Skip the game's monitor render while stereo is drawn. |
| `GcTimeSliceMs` | 0 (boot.config's) | Most time per frame for the garbage collector (whole game). |
| `AutoEnableGraphicsJobs` | true | Put the graphics jobs line back into `boot.config` (see Install). |

The config file (`BepInEx\config\local.liftoff.stereo3d.cfg`) is reloaded while the game runs,
so these can be tuned live.

### Diagnostics

Every 10 s the log (`BepInEx\LogOutput.log`) writes:

- A status line: frames reaching the headset, game fps (stereo or 2D), frames over 1.5 headset
  periods, eye render CPU time, GPU / main / render thread times, batches, SetPass calls, shadow
  casters, GC (Unity counters read n/a until they have read non-zero once), and the markers drawn
  (`markers N (M at gate depth)`).
- A pacing line from the OpenXR layer: `Headset pacing: 120.00 Hz (from the runtime), the runtime
  paces the game at ... Hz, missed M of N headset frames`, then unsubmitted frames, time blocked in
  OpenXR (`goggles frame thread in xrWaitFrame` is how long the goggles plugin's own frame thread
  waits for the runtime's frame pacing, per frame), and render thread timing. The headset's refresh rate comes from SteamVR through
  `XR_FB_display_refresh_rate`, which the layer adds to the game's OpenXR instance; the period
  SteamVR reports to the app is the rate it paces the game at, not the headset's. A missed frame is
  a headset refresh that repeated the game's previous image.
- While stereo is drawn, a frame breakdown on two lines, averaged per frame. A frame runs from one
  stereo submit to the next, and the parts add up to it (made-up numbers):
  `Render thread per frame (N frames): 8.47 ms = update 1.50 + eyes 6.45 (L 3.30, R 3.15) + after eyes
  0.02 + submit 0.02 + mirror 0.01 + goggles 0.45 + end of frame 0.01 + present 0.20 + until next frame
  0.10 ms`, then the same parts as `GPU per frame (Direct3D 11 timestamps, ...)`. The parts:
  - `update`: from the moment the main thread stops waiting for the last present to the eye pass;
  - `eyes`, `L`, `R`: the eye pass, each eye with its HUD;
  - `after eyes`: the rest of Unity's camera and UI rendering;
  - `submit`: the plugin builds the eye images and the side-by-side frame;
  - `mirror`: the left eye copied to the monitor;
  - `goggles`: the game's goggles plugin copies the frame and calls `xrEndFrame`; its time inside
    OpenXR is the pacing line's `blocked`;
  - `end of frame`: up to Unity's present;
  - `present`: Unity's present of the game window;
  - `until next frame`: until the main thread is done waiting for that present.

  Render-thread parts are wall time, including waits for the main thread or the GPU. GPU parts
  are the time between the GPU reaching two marks, including any idle time in between and time
  SteamVR's compositor holds the GPU. GPU results arrive a few frames late and are never waited
  for: `late` counts frames given up because they arrived too late, `disjoint` frames with
  unreliable timestamps, and `left out` frames whose marks came in an unexpected order.

  When some frames took over 1.5 headset periods (those miss a headset frame), each line is followed
  by `  slow frames (N, over X ms): ...` with the same parts for those frames only, so the parts that
  grow in the slow frames stand out.

`[Diagnostics]`:

- `BenchmarkFlight`: while flying, the camera circles 60 m around where it was, 4 m above the
  ground, one lap per 10 s log window, so runs are repeatable with nobody flying. Turn it off to fly.
- `BenchmarkAB`: during the benchmark flight, switches one setting between your value (A) and a test
  value (B) at every status line, e.g. `Performance.EyeShadowDistance=120`; each line names its variant.
- `ProfileMainThread` (takes effect at the next game start): times every step of Unity's player
  loop, each eye camera render and the markers, and adds a breakdown to every status line.
- `MonitorMirror` (default on): copy the left eye to the monitor while stereo is drawn. Off leaves
  the monitor black or frozen; it is there to measure the mirror and the monitor's present, e.g.
  `BenchmarkAB = Diagnostics.MonitorMirror=false`.

## Files

- `src/Plugin/Plugin.cs`: settings, status log, live config reload.
- `src/Plugin/StereoRenderer.cs`: eye rendering, packing, submitting to the goggles plugin.
- `src/Plugin/CheckpointMarkers.cs`: checkpoint markers at their gates' depth.
- `src/Plugin/QueuedDrawReplay.cs`: foliage replay for the second eye.
- `src/Plugin/XrMenuToggle.cs`: the toggle and sliders in the XR goggles menu.
- `src/Plugin/XrResolution.cs`: XR Resolution / Aspect, the game window size and its restore.
- `src/Plugin/FrameLayout.cs`: eye and frame sizes, and which path the eyes take to the headset.
- `src/Plugin/HudCompositor.cs`: draws the HUD over full-resolution eyes when the window is smaller.
- `src/Plugin/GogglesHook.cs`: finds and hooks the game's goggles frame submit.
- `src/Plugin/LayerBridge.cs`: loads the OpenXR layer and talks to it.
- `src/Plugin/GraphicsJobsRepair.cs`: puts the graphics jobs line back into `boot.config`.
- `src/Plugin/GcTimeSlice.cs`: the garbage collector's time slice.
- `src/Plugin/FrameStats.cs`, `PacingWarnings.cs`: frame timing and pacing for the log.
- `src/Plugin/RenderThreadMarks.cs`, `FrameBreakdown.cs`: the timing marks of the frame breakdown
  and its log lines; `PlayerLoopPasses.cs` adds the plugin's steps to Unity's player loop.
- `src/Plugin/LoopProfiler.cs`: the main thread profiler.
- `src/Plugin/BenchmarkFlight.cs`, `BenchmarkAB.cs`: the benchmark camera loop and A/B switching.
- `src/Layer/stereo_layer.cpp`: the OpenXR API layer; `test_layer.cpp` tests it against a fake runtime.
- `src/Layer/eye_swapchains.cpp`: the layer's own swapchain per eye (Direct3D 11).
- `src/Layer/frame_timing.h`, `gpu_timing.cpp`: the frame breakdown on the render thread and the GPU
  (Direct3D 11 timestamp queries).
- `vendor/BepInEx_5.4.23.5`: the mod loader that `-Install` copies into the game.

## License

The plugin and the OpenXR layer are under the [MIT License](LICENSE). `vendor/BepInEx_5.4.23.5` is
[BepInEx](https://github.com/BepInEx/BepInEx) (LGPL-2.1) with HarmonyX, MonoMod and Mono.Cecil (MIT),
included unchanged under their own licenses.
