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
jobs: render work moves off the main thread, and stereo needs that for 90 fps (see Performance).
`.\build.ps1 -Uninstall` removes the mod (with its config and snapshot) and that line from the game
again, and BepInEx too unless other BepInEx mods are installed. If `boot.config` already sets
`gfx-enable-gfx-jobs` to another value, `-Install` leaves it alone and warns.
Game updates and Steam's "verify game files" restore the original `boot.config` (an update on
2026-12-06 did). The mod puts the line back itself at the next game start and logs an error asking
for one restart (`[Performance] AutoEnableGraphicsJobs`, on by default); `-Install` fixes it too.

Build requirements: Visual Studio C++ build tools (for the OpenXR layer) and the .NET SDK
(its C# compiler builds the plugin against the game's own assemblies).

Liftoff notices mods and pauses its competitive features while they are installed.

## Use

In Options > Graphics > XR Goggles, with **Enable XR goggles** on:

- **Stereoscopic 3D**: on or off.
- **3D Effect Strength** (shown while stereo is on): 0–300%. 100% places the eye cameras 6.4 cm
  apart, an average eye distance; higher values exaggerate depth.
- **XR Resolution**: Monitor (the game window's size, each eye squeezed to half of it), or each
  eye's image at 480p, 720p, 1080p, 1440p or 2160p. While the goggles show the game, the game
  window is set to one eye's size (the HUD and menus lay out at it) and put back when they stop,
  when you pick Monitor, and when the game quits (after a crash, at the next start).
- **XR Aspect** (with an XR Resolution): 4:3, 16:9 or 21:9; each eye is rows × aspect wide
  (1280x720 at 720p 16:9).

Each choice is logged as `XR frame: ...` with the actual size of each eye and how it reaches the
headset. Pairs wider than the goggles accept (2160p 21:9) use the OpenXR layer's own swapchain per
eye (Direct3D 11; `[XR] LayerSwapchains`).

Your eye distance (IPD) is read from the headset automatically (logged as `headset IPD`), so far
scenery sits at infinity. There is no IPD slider; `AutoIpd = false` plus `ScreenSeparation` in the
config sets it by hand.

**Ctrl+F9** saves the stereo frame as sent to the headset to `BepInEx\stereo3d-snapshot.png`.
(F9 alone is the game's input overlay toggle, so Ctrl+F9 also toggles that; press F9 again.)

## How it works

- **Plugin** (`src/Plugin`, BepInEx): every frame, just before Unity renders the cameras, it renders
  the flight camera twice, moved half the camera separation left and right, into two equal eye
  targets. The HUD camera stays put, so the HUD sits at the virtual screen's depth in both eyes.
  The HUD is drawn over each eye at the game's screen size, so its text lays out exactly as on
  the monitor.
  The game's own render for the monitor is skipped and the monitor shows the left eye.
  Both eyes are packed side by side, at half width, into a frame the size the game normally submits,
  and handed to the game's own XR goggles plugin in place of its screen capture.
- **OpenXR API layer** (`src/Layer`, C++): sits between the game's goggles plugin and SteamVR.
  For frames the plugin marks as stereo, it splits the game's single screen quad into one quad per
  eye (left half to the left eye, right half to the right), spaced by your IPD. A `Projection`
  mode is also available (`LayerMode`).
- **Foliage**: the game queues grass and straw once per frame for the flight camera, and Unity
  drops queued draws after that camera's first render. The plugin records those calls and queues
  them again for the second eye, so both eyes get the same foliage.

## Performance

Two scene renders per frame cost far more than one, mostly in per-render work (draw calls, LOD
geometry, foliage instances, shadow casters) rather than pixels. With Unity's default
single-threaded rendering, that work lands on the main thread and caps the game below 90 fps
(dips to about 60 in dense scenes). Graphics jobs, which the installer turns on, fix that.

The defaults below hold a steady 90 fps in the headset in a dense field scene. They only apply
while stereo is drawn:

| Setting (`[Performance]`) | Default | Effect |
|---|---|---|
| `EyeLodBias` | 0 (game's) | Simpler models sooner with values below 1. Without graphics jobs, 0 means 0.5 (and the log warns). |
| `EyeFoliageDensity` | 50 | Grass/straw density in %. Biggest GPU saving. |
| `EyeFoliageShadows` | false | Grass/straw shadows. |
| `EyeResolution` | 100 | Per-eye render resolution: 100% = the XR Resolution, or with Monitor half the game resolution each way (1720x720 for 3440x1440). 50–200. |
| `EyeShadowDistance` | 0 (game's) | Shorter shadow distance in metres. |
| `EyeShadowCascades` | 0 (game's) | 1, 2 or 4 shadow cascades. |
| `EyeEffectsOff` | empty | Camera effects to drop in the headset, e.g. `AmplifyOcclusionEffect`. Measured: almost no gain. |
| `SkipMonitorRender` | true | Skip the game's monitor render while stereo is drawn. |

Measured on the test machine with the benchmark flight (below), in the straw field map:

| | fps | main thread, both eyes |
|---|---|---|
| No graphics jobs, game's LOD | 74–78 | ~10 ms |
| No graphics jobs, LOD 0.5 | 90, with dips | ~7.6 ms |
| Graphics jobs, game's LOD (default) | 90 steady, 0–1 frames over 16.7 ms per 900 | 4.5 ms, 5.4 ms of the 11.1 ms frame left idle |

The GPU runs at about 73% in that last case. Full foliage density (`EyeFoliageDensity = 100`)
makes the game GPU bound at 80 fps. 120 Hz was not tried. The main thread has the time for it,
but the GPU would need lower settings, such as `EyeResolution` or foliage.

The config file (`BepInEx\config\local.liftoff.stereo3d.cfg`) is reloaded while the game runs,
so these can be tuned live. Every 10 s the log (`BepInEx\LogOutput.log`) reports fps, slow
frames and the eye render time.

Diagnostics (`[Diagnostics]`):

- `BenchmarkFlight`: while flying, the camera circles 60 m around where it was, 4 m above the
  ground, one lap per 10 s log window, so runs are repeatable with nobody flying. The drone itself
  stays put. Turn it off to fly again.
- `ProfileMainThread` (takes effect at the next game start): times every step of Unity's player
  loop and each eye camera render, and adds a breakdown to every status line in the log.

## Files

- `src/Plugin/Plugin.cs`: settings, status log, live config reload.
- `src/Plugin/StereoRenderer.cs`: eye rendering, packing, submitting to the goggles plugin.
- `src/Plugin/QueuedDrawReplay.cs`: foliage replay for the second eye.
- `src/Plugin/XrMenuToggle.cs`: the toggle and sliders in the XR goggles menu.
- `src/Plugin/XrResolution.cs`: XR Resolution / Aspect, the game window size and its restore.
- `src/Plugin/FrameLayout.cs`: eye and frame sizes, and which path the eyes take to the headset.
- `src/Plugin/HudCompositor.cs`: draws the HUD over full-resolution eyes when the window is smaller.
- `src/Plugin/GogglesHook.cs`: finds and hooks the game's goggles frame submit.
- `src/Plugin/LayerBridge.cs`: loads the OpenXR layer and talks to it.
- `src/Plugin/FrameStats.cs`: frame timing for the log.
- `src/Plugin/LoopProfiler.cs`: the main thread profiler.
- `src/Plugin/BenchmarkFlight.cs`: the benchmark camera loop.
- `src/Layer/stereo_layer.cpp`: the OpenXR API layer; `test_layer.cpp` tests it against a fake runtime.
- `src/Layer/eye_swapchains.cpp`: the layer's own swapchain per eye (Direct3D 11).
- `vendor/BepInEx_5.4.23.5`: the mod loader that `-Install` copies into the game.
