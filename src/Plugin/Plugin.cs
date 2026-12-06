using System.IO;
using BepInEx;
using BepInEx.Configuration;
using BepInEx.Logging;
using HarmonyLib;
using UnityEngine;

namespace LiftoffStereo3D
{
    [BepInPlugin(Guid, "Liftoff Stereo 3D", Version)]
    public class Plugin : BaseUnityPlugin
    {
        public const string Guid = "local.liftoff.stereo3d";
        public const string Version = "1.0.0";

        internal static ManualLogSource Log;
        internal static ConfigEntry<bool> StereoEnabled;
        internal static ConfigEntry<float> EffectStrength;
        internal static ConfigEntry<float> ImmersiveEffectStrength;
        internal static ConfigEntry<bool> AutoIpd;

        /// <summary>Camera separation at 100% effect strength: an average human eye distance.</summary>
        internal const float BaseCameraSeparation = 0.064f;
        internal const float MaxEffectStrength = 300f;

        /// <summary>
        /// Screen mode's distance in metres between the left and right eye cameras in the game world.
        /// Immersive mode places the eyes at the headset's eye positions instead (ImmersiveView); the
        /// virtual screen shown while immersive can't be drawn yet uses the screen mode's strength.
        /// </summary>
        internal static float CameraSeparation => BaseCameraSeparation * EffectStrength.Value / 100f;

        /// <summary>
        /// The 3D effect strength of the chosen mode: immersive has its own (default 100%, life-size
        /// depth), so a strength exaggerated for the virtual screen doesn't shrink the immersive world.
        /// </summary>
        internal static float ActiveEffectStrength => ImmersiveView.Wanted ? ImmersiveEffectStrength.Value : EffectStrength.Value;

        /// <summary>Sets the chosen mode's strength (the 3D Effect Strength slider).</summary>
        internal static void SetActiveEffectStrength(float value)
        {
            if (ImmersiveView.Wanted) ImmersiveEffectStrength.Value = value;
            else EffectStrength.Value = value;
        }
        internal static ConfigEntry<StereoLayerMode> LayerMode;
        internal static ConfigEntry<float> ScreenSeparation;
        internal static ConfigEntry<bool> FlatMenus;
        internal static ConfigEntry<bool> SkipMonitorRender;
        internal static ConfigEntry<float> EyeResolution;
        internal static ConfigEntry<string> EyeEffectsOff;
        internal static ConfigEntry<float> EyeShadowDistance;
        internal static ConfigEntry<int> EyeShadowCascades;
        internal static ConfigEntry<float> EyeLodBias;
        internal static ConfigEntry<float> EyeFoliageDensity;
        internal static ConfigEntry<bool> EyeFoliageShadows;
        internal static ConfigEntry<bool> EyeOcclusionCulling;
        internal static ConfigEntry<float> EyeFarClip;
        internal static ConfigEntry<int> EyePixelLightCount;
        internal static ConfigEntry<float> GcTimeSliceMs;
        internal static ConfigEntry<bool> AutoEnableGraphicsJobs;
        internal static ConfigEntry<bool> ProfileMainThread;
        internal static ConfigEntry<bool> BenchmarkFlight;
        internal static ConfigEntry<string> BenchmarkAB;
        internal static ConfigEntry<bool> MonitorMirror;
        internal static ConfigEntry<bool> DumpMenu;
        internal static ConfigEntry<KeyboardShortcut> SnapshotKey;
        internal static ConfigEntry<int> XrResolutionHeight;
        internal static ConfigEntry<string> XrAspect;
        internal static ConfigEntry<LayerSwapchainMode> LayerSwapchains;
        internal static ConfigEntry<float> MaxScreenSize;
        internal static ConfigEntry<int> ScreenCurve;
        internal static ConfigEntry<string> RestoreResolution;
        internal static ConfigEntry<XrMode> Mode;
        internal static ConfigEntry<int> ImmersiveRenderScale;
        internal static ConfigEntry<float> ImmersiveHudSize;
        internal static ConfigEntry<float> ImmersiveHudDistance;
        internal static ConfigEntry<bool> ImmersiveAmbientOcclusion;

        private float nextStatusPoll;
        private string lastStatus;

        private void Awake()
        {
            Log = Logger;
            BindSettings();
            BindXrSettings();
            XrResolution.RecoverAtStartup();
            GraphicsJobsRepair.Run(AutoEnableGraphicsJobs.Value);

            StereoEnabled.SettingChanged += (_, __) =>
            {
                Log.LogInfo("Stereoscopic 3D " + (StereoEnabled.Value ? "enabled." : "disabled."));
                if (!StereoEnabled.Value) StereoRenderer.ReleaseTargets();
                XrMenuToggle.Sync();
            };
            EffectStrength.SettingChanged += (_, __) => XrMenuToggle.Sync();
            XrResolutionHeight.SettingChanged += (_, __) => XrMenuToggle.Sync();
            XrAspect.SettingChanged += (_, __) => XrMenuToggle.Sync();
            EyeLodBias.SettingChanged += (_, __) => XrMenuToggle.Sync();
            MaxScreenSize.SettingChanged += (_, __) => ScreenSize.Recompute();
            ScreenCurve.SettingChanged += (_, __) =>
            {
                ScreenSize.ApplyCurve(true);  // the screen size limit follows at its next poll
                XrMenuToggle.Sync();
            };
            Mode.SettingChanged += (_, __) =>
            {
                Log.LogInfo($"XR mode: {Mode.Value}.");
                XrMenuToggle.Sync();
            };
            ImmersiveRenderScale.SettingChanged += (_, __) => XrMenuToggle.Sync();
            ImmersiveEffectStrength.SettingChanged += (_, __) => XrMenuToggle.Sync();

            string pluginDirectory = Path.GetDirectoryName(Info.Location);
            LayerBridge.Initialize(pluginDirectory);
            if (LayerBridge.Loaded) Log.LogInfo("OpenXR layer ready: " + LayerBridge.Status);
            else Log.LogError("Stereo 3D is unavailable: " + LayerBridge.LoadError);
            ScreenSize.ApplyCurve(false);

            var harmony = new Harmony(Guid);
            PatchMenu(harmony);
            if (GogglesHook.Install(harmony))
            {
                ScreenSize.Install(harmony);
                QueuedDrawReplay.Install(harmony);
                StereoRenderer.InstallFramePasses();
                RenderThreadMarks.Install();
            }
            LiftoffStereo3D.BenchmarkFlight.Install();
            if (ProfileMainThread.Value) LoopProfiler.Install();
            FrameStats.Start();
            GcTimeSlice.Install();
            LiftoffStereo3D.BenchmarkAB.Install(Config);
        }

        private void BindSettings()
        {
            const string section = "Stereo 3D";
            StereoEnabled = Config.Bind(section, "Enabled", false,
                "Show the XR goggles screen in stereoscopic 3D. Same as the Stereoscopic 3D toggle in Options > XR goggles.");
            EffectStrength = Config.Bind(section, "EffectStrength", 100f,
                new ConfigDescription("Strength of the 3D effect in percent, as set by the 3D Effect Strength slider in Options > XR goggles. " +
                                      "100% places the eye cameras 6.4 cm apart, a human eye distance (screen mode; immersive mode has [XR] ImmersiveEffectStrength); " +
                                      "higher values exaggerate depth.",
                    new AcceptableValueRange<float>(0f, MaxEffectStrength)));
            AutoIpd = Config.Bind(section, "AutoIpd", true,
                "Quad layer only: space the two eye screens by your eye distance (IPD) as the headset reports it, so far scenery appears at infinity.");
            ScreenSeparation = Config.Bind(section, "ScreenSeparation", 0.063f,
                new ConfigDescription("Quad layer only: distance in metres between the two eye screens when AutoIpd is off or the headset reports no eye positions. 0 puts far scenery at the screen.",
                    new AcceptableValueRange<float>(0f, 0.1f)));
            LayerMode = Config.Bind(section, "LayerMode", StereoLayerMode.Quad,
                "How each eye gets its half of the image. Quad: one screen per eye. Projection: a virtual screen per eye using your real eye positions; try it if both eyes see both halves.");
            FlatMenus = Config.Bind(section, "FlatMenus", true,
                "Show the normal 2D screen while the mouse cursor is visible (menus, pause screen), so menus and the cursor stay readable.");
            SkipMonitorRender = Config.Bind("Performance", "SkipMonitorRender", true,
                "While stereo is drawn, skip the game's normal render for the monitor and show the left eye there instead. Saves about a full frame of GPU work.");
            EyeResolution = Config.Bind("Performance", "EyeResolution", 100f,
                new ConfigDescription("Render resolution of both eyes (always the same). 100% renders each eye at the XR Resolution ([XR] Resolution), or, with " +
                                      "Resolution = Monitor, at half the game resolution in both directions (1720x720 for 3440x1440). Lower it if the frame rate drops below the headset's; raise it to supersample.",
                    new AcceptableValueRange<float>(50f, 200f)));
            EyeEffectsOff = Config.Bind("Performance", "EyeEffectsOff", "",
                "Comma-separated camera effects (component type names, as listed in the log) to switch off in the headset only, to save GPU time.");
            EyeShadowDistance = Config.Bind("Performance", "EyeShadowDistance", 0f,
                new ConfigDescription("Shadow distance in metres in the headset only; 0 keeps the game's. Shadows are drawn once per eye, so a shorter distance saves GPU time.",
                    new AcceptableValueRange<float>(0f, 1000f)));
            EyeShadowCascades = Config.Bind("Performance", "EyeShadowCascades", 0,
                new ConfigDescription("Shadow cascades in the headset only (1, 2 or 4); 0 keeps the game's. Fewer cascades draw the shadow casters fewer times per eye.",
                    new AcceptableValueList<int>(0, 1, 2, 4)));
            EyeLodBias = Config.Bind("Performance", "EyeLodBias", 0f,
                new ConfigDescription("Level of detail bias in the headset only; lower values switch to simpler models sooner. 0 keeps the game's, " +
                                      "or uses 0.5 when Unity graphics jobs are off (see the log).",
                    new AcceptableValueRange<float>(0f, 4f)));
            EyeFoliageDensity = Config.Bind("Performance", "EyeFoliageDensity", 50f,
                new ConfigDescription("Grass and straw density in percent while stereo 3D is drawn; foliage is drawn once per eye.",
                    new AcceptableValueRange<float>(10f, 100f)));
            EyeFoliageShadows = Config.Bind("Performance", "EyeFoliageShadows", false,
                "Whether grass and straw cast shadows while stereo 3D is drawn.");
            EyeOcclusionCulling = Config.Bind("Performance", "EyeOcclusionCulling", true,
                "Use the level's occlusion culling for the eye renders (the game's setting). Turning it off can save main thread time in open levels.");
            EyeFarClip = Config.Bind("Performance", "EyeFarClip", 0f,
                new ConfigDescription("View distance in metres for the eye renders; 0 keeps the game's. Fewer distant objects means less main thread work per eye.",
                    new AcceptableValueRange<float>(0f, 100000f)));
            EyePixelLightCount = Config.Bind("Performance", "EyePixelLightCount", 0,
                new ConfigDescription("Per-pixel lights in the headset only; 0 keeps the game's. Every extra light draws the objects it lights again, once per eye.",
                    new AcceptableValueRange<int>(0, 8)));
            GcTimeSliceMs = Config.Bind("Performance", "GcTimeSliceMs", 0f,
                new ConfigDescription("Most time in milliseconds Unity's garbage collector may take per frame; 0 keeps boot.config's (3 ms for Liftoff). " +
                                      "Smaller slices spread a collection over more frames with smaller hitches. Applies to the whole game, not only the headset.",
                    new AcceptableValueRange<float>(0f, 3f)));
            AutoEnableGraphicsJobs = Config.Bind("Performance", "AutoEnableGraphicsJobs", true,
                "Put gfx-enable-gfx-jobs=1 back into Liftoff_Data\\boot.config at start-up when a game update or file check removed it " +
                "(takes effect at the next start). Stereo 3D needs Unity graphics jobs for full frame rate.");
            ProfileMainThread = Config.Bind("Diagnostics", "ProfileMainThread", false,
                "Time every step of the frame on the main thread and write the most expensive ones to the log every 10 s. Takes effect at the next game start.");
            BenchmarkFlight = Config.Bind("Diagnostics", "BenchmarkFlight", false,
                "Fly the flight camera in a fixed 10 s loop over the level (the drone stays put), to measure performance the same way every time.");
            BenchmarkAB = Config.Bind("Diagnostics", "BenchmarkAB", "",
                "While BenchmarkFlight runs, switch one setting between your value (A) and a test value (B) at every 10 s status line, so both fly the same loop. " +
                "Format Section.Key=value, e.g. Performance.EyeShadowDistance=120. Each status line ends with the variant it measured. The test value isn't saved.");
            MonitorMirror = Config.Bind("Diagnostics", "MonitorMirror", true,
                "While stereo is drawn (with SkipMonitorRender), copy the left eye to the monitor. Off leaves the monitor black or frozen; " +
                "it exists to measure what the mirror and the monitor's present cost (e.g. BenchmarkAB = Diagnostics.MonitorMirror=false).");
            DumpMenu = Config.Bind("Diagnostics", "LogMenuHierarchy", false,
                "Write the XR goggles options menu hierarchy to the BepInEx log once per session.");
            SnapshotKey = Config.Bind("Diagnostics", "SnapshotKey", new KeyboardShortcut(KeyCode.F9, KeyCode.LeftControl),
                "Saves the next stereo frame, as sent to the headset, to BepInEx\\stereo3d-snapshot.png.");
        }

        private void BindXrSettings()
        {
            const string section = "XR";
            XrResolutionHeight = Config.Bind(section, "Resolution", 0,
                new ConfigDescription("Rows of each eye's image in the XR goggles (480, 720, 1080, 1440 or 2160), at XR Aspect; same as the XR Resolution slider in Options > XR goggles. " +
                                      "While the goggles show the game, the game window is set to one eye's size (the HUD and menus lay out at it) and put back afterwards. " +
                                      "0 = Monitor: the game window's size, each eye squeezed to half of it.",
                    new AcceptableValueList<int>(XrResolution.Heights)));
            XrAspect = Config.Bind(section, "Aspect", "16:9",
                new ConfigDescription("Shape of each eye's image with an XR Resolution: 4:3, 16:9 or 21:9 (width = rows x aspect, e.g. 1280x720 at 16:9). " +
                                      "Same as the XR Aspect slider in Options > XR goggles.",
                    new AcceptableValueList<string>(XrResolution.Aspects)));
            LayerSwapchains = Config.Bind(section, "LayerSwapchains", LayerSwapchainMode.Auto,
                "How the eye images reach the headset with an XR Resolution. Auto: side by side through the game's swapchain, and the OpenXR layer's own " +
                "swapchain per eye (Direct3D 11) when the pair is wider than the goggles allow (2160p 21:9). Always: the layer's swapchains for every XR Resolution " +
                "(no swapchain change when menus switch to 2D). Never: pairs that are too wide are shrunk (the log says so).");
            MaxScreenSize = Config.Bind(section, "MaxScreenSize", 120f,
                new ConfigDescription("Largest screen size (diagonal field of view in degrees) the Screen Size slider in Options > XR goggles goes up to; the game's own limit is 60. " +
                                      "It never goes past what your headset shows, whatever this says: the limit follows the headset's field of view, the screen's aspect and its vertical offset.",
                    new AcceptableValueRange<float>(60f, 150f)));
            ScreenCurve = Config.Bind(section, "ScreenCurve", 0,
                new ConfigDescription("How much the virtual screen curves around you, in percent; same as the Screen Curve slider in Options > XR goggles. " +
                                      "0 = flat (the game's own screen). 100 = a cylinder centred on your head (radius = the screen's distance, 2 m); in between the " +
                                      "radius is the distance divided by the fraction (50% = 4 m). The screen keeps its horizontal field of view (its edges stay where " +
                                      "the flat screen's are) and its aspect, so a strongly curved screen is a little shorter. Applies to the 2D screen too, not to " +
                                      "immersive mode. Needs cylinder layers in the OpenXR runtime (SteamVR has them); without them the screen stays flat and the log says so.",
                    new AcceptableValueRange<int>(0, 100)));
            RestoreResolution = Config.Bind(section, "RestoreResolution", "",
                "Internal: the game window size (WxH:Mode) to put back at the next start if the game closed while an XR Resolution was applied. Leave empty.");
            Mode = Config.Bind(section, "Mode", XrMode.Screen,
                "How stereo 3D is shown in the headset; same as the Immersive toggle in Options > XR goggles. Screen: a virtual screen (the game's screen size and distance). " +
                "Immersive: the image fills the headset's whole view, each eye rendered with its own field of view from its real position (life-size depth at 100% effect " +
                "strength), and the HUD on a panel ahead of you. Head-locked like real FPV goggles. Menus and the pause screen stay on the 2D screen.");
            ImmersiveRenderScale = Config.Bind(section, "ImmersiveRenderScale", 50,
                new ConfigDescription("Immersive mode: each eye's render size in percent of the headset's recommended eye image size (SteamVR's, which already includes " +
                                      "SteamVR's own resolution setting), in both directions; same as the Render Scale slider. 50% is about 1000x1000 per eye for a PSVR2 at " +
                                      "SteamVR 100%. Larger is sharper and costs more GPU time. [XR] Resolution and Aspect don't apply to immersive eyes.",
                    new AcceptableValueRange<int>(XrMenuToggle.RenderScaleMin, XrMenuToggle.RenderScaleMax)));
            ImmersiveEffectStrength = Config.Bind(section, "ImmersiveEffectStrength", 100f,
                new ConfigDescription("Immersive mode's own 3D effect strength in percent, set by the 3D Effect Strength slider while Immersive is on. " +
                                      "100% places the eye cameras at your own eye distance as the headset reports it: life-size depth. " +
                                      "Higher values make the world look smaller, lower values larger. [Stereo 3D] EffectStrength is the screen mode's.",
                    new AcceptableValueRange<float>(0f, MaxEffectStrength)));
            ImmersiveHudSize = Config.Bind(section, "ImmersiveHudSize", 50f,
                new ConfigDescription("Immersive mode: size of the HUD panel as its diagonal field of view in degrees, centred ahead of you; it has the game window's aspect.",
                    new AcceptableValueRange<float>(20f, 90f)));
            ImmersiveHudDistance = Config.Bind(section, "ImmersiveHudDistance", 2f,
                new ConfigDescription("Immersive mode: distance of the HUD panel in metres (how far away it appears in 3D).",
                    new AcceptableValueRange<float>(0.5f, 10f)));
            ImmersiveAmbientOcclusion = Config.Bind(section, "ImmersiveAmbientOcclusion", false,
                "Immersive mode: keep the game's ambient occlusion (AmplifyOcclusionEffect) in the eye renders. It assumes a centred field of view, so with the " +
                "headset's off-centre eye views its shading may sit beside the objects; off by default.");
        }

        // The menu methods are found by name; if a game update renames them, stereo still works
        // from the config file, so the rest of the plugin must still load.
        private static void PatchMenu(Harmony harmony)
        {
            try
            {
                harmony.PatchAll(typeof(XrMenuToggle));
            }
            catch (System.Exception e)
            {
                Log.LogError("Could not add the Stereoscopic 3D toggle to the XR goggles menu (game update?); use Enabled in the config file. " + e);
            }
        }

        private void Update()
        {
            if (SnapshotKey.Value.IsDown()) StereoRenderer.RequestSnapshot();
            ReloadConfigIfEdited();
            FrameStats.Sample();
            XrResolution.Update();
            ScreenSize.Update();
            ImmersiveView.Poll();
            LiftoffStereo3D.BenchmarkAB.Update();

            if (!LayerBridge.Loaded || Time.unscaledTime < nextStatusPoll) return;
            nextStatusPoll = Time.unscaledTime + 10f;
            PacingWarnings.Check();
            string status = LayerBridge.Status;
            LayerBridge.GetCounters(out ulong seen, out ulong split, out ulong fallbacks, out ulong empty);
            // Log when the submitted layers change, and every 10 s while stereo is drawn.
            bool report = status != lastStatus || seen != lastSeen;
            if (StereoRenderer.StereoActive && seen == lastSeen && !reportedStall)
            {
                reportedStall = report = true;  // say once that no frames reach the headset
                Log.LogInfo("No frames are being shown in the headset" + (empty > lastEmpty
                    ? ": SteamVR asks the game not to render, usually because the headset isn't being worn."
                    : "."));
            }
            if (seen != lastSeen) reportedStall = false;
            if (!report) return;
            float ipd = LayerBridge.MeasuredIpd;
            float now = Time.unscaledTime;
            int frame = Time.frameCount;
            float fps = now > lastLogTime ? (frame - lastLogFrame) / (now - lastLogTime) : 0f;
            lastLogTime = now;
            lastLogFrame = frame;
            Log.LogInfo($"OpenXR layer: {status} | goggles {StereoRenderer.GogglesState()}, frames {seen} (+{seen - lastSeen}), " +
                        $"split {split} (+{split - lastSplit}), projection fallbacks {fallbacks}" +
                        (ipd > 0f ? $", headset IPD {ipd * 1000f:0.0} mm" : "") + EyeSwapchainCounts() + CheckpointMarkers.StatusText() + ScreenSize.StatusText() +
                        $", game {fps:0} fps" + (StereoRenderer.StereoActive ? " (stereo)" : " (2D)") + " | " + FrameStats.Report() +
                        LiftoffStereo3D.BenchmarkAB.WindowLabel());
            string pacing = FrameStats.PacingReport();
            if (pacing.Length > 0) Log.LogInfo(pacing);
            foreach (string line in FrameBreakdown.Report()) Log.LogInfo(line);
            string profile = LoopProfiler.Report();
            if (profile.Length > 0) Log.LogInfo(profile);
            LiftoffStereo3D.BenchmarkAB.NextWindow();  // after the status line, so each window measures one variant
            lastStatus = status;
            lastSeen = seen;
            lastSplit = split;
            lastEmpty = empty;
        }

        private float nextConfigCheck;
        private System.DateTime configWriteTime;
        private System.DateTime? failedWriteTime;

        // Picks up edits to the config file made while the game runs (e.g. EyeResolution). A failed
        // load (the editor still writing, or a delete-and-rename save) is retried at the next check,
        // with one warning per failing write time.
        private void ReloadConfigIfEdited()
        {
            if (Time.unscaledTime < nextConfigCheck) return;
            nextConfigCheck = Time.unscaledTime + 2f;
            System.DateTime written = default(System.DateTime);
            try
            {
                written = File.GetLastWriteTimeUtc(Config.ConfigFilePath);
                if (configWriteTime == default(System.DateTime)) { configWriteTime = written; return; }
                if (written == configWriteTime) return;
                bool saveOnSet = Config.SaveOnConfigSet;
                Config.SaveOnConfigSet = false;  // keep the reload from rewriting the file entry by entry
                try { Config.Reload(); }
                finally { Config.SaveOnConfigSet = saveOnSet; }  // or in-game changes would never be saved again
                configWriteTime = File.GetLastWriteTimeUtc(Config.ConfigFilePath);
                Log.LogInfo($"Reloaded the config file: effect {EffectStrength.Value:0}%, eye resolution {EyeResolution.Value:0}%, skip monitor render {SkipMonitorRender.Value}.");
            }
            catch (System.Exception e)
            {
                if (written != failedWriteTime) Log.LogWarning("Could not reload the config file: " + e.Message);
                failedWriteTime = written;
            }
        }

        private ulong lastSeen, lastSplit, lastEmpty;
        private float lastLogTime;
        private int lastLogFrame;
        private bool reportedStall;

        private static string EyeSwapchainCounts()
        {
            LayerStats stats = LayerBridge.Stats;
            string immersive = stats.immersiveFrames > 0 ? $", immersive frames {stats.immersiveFrames}" : "";
            if (stats.eyeSwapchainFrames == 0 && stats.eyeSwapchainFallbacks == 0) return immersive;
            return $", eye swapchain frames {stats.eyeSwapchainFrames} ({stats.eyeSwapchainWidth}x{stats.eyeSwapchainHeight}), fallbacks {stats.eyeSwapchainFallbacks}" + immersive;
        }

        private void OnApplicationQuit()
        {
            XrResolution.RestoreForExit();
        }

        private void OnDestroy()
        {
            XrResolution.RestoreForExit();
            LiftoffStereo3D.BenchmarkAB.Restore();
            CheckpointMarkers.Release("plugin unloaded");
            StereoRenderer.ReleaseTargets();
        }
    }
}
