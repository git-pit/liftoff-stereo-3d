using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.PlayerLoop;
using UnityEngine.Rendering;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Builds the stereo frame for the XR goggles.
    ///
    /// With XR Resolution = Monitor, the game plugin's swapchain stays the size of the game screen,
    /// so both eyes are packed into a frame of that size, each squeezed to half width; the OpenXR
    /// layer stretches each half back over the screen for its eye. With an XR Resolution, each eye
    /// is a full W×H image: side by side in a 2W×H frame, or in the layer's own swapchain per eye
    /// when that frame is too wide for the goggles (FrameLayout decides). Both eyes are rendered
    /// the same way: the game's own 3D cameras (flight camera with its lens effect), moved half the
    /// camera separation to the left or right, into an eye target; that image is copied into a
    /// screen-sized texture and the fixed HUD camera drawn on top, so the HUD lays out as on the
    /// monitor. At submit, each eye's screen-sized image is scaled into its eye image (or, when the
    /// window isn't one eye's size, the HUD is drawn over the full-resolution eye: HudCompositor).
    ///
    /// The eyes are rendered inside the frame, in a player loop pass just before Unity renders the
    /// cameras, because foliage and other meshes queued with Graphics.RenderMesh* during the frame
    /// are only drawn by renders in that frame. While stereo is drawn, the game's normal render
    /// for the monitor can be skipped by switching its cameras off for that frame; the monitor
    /// then shows the left eye instead.
    ///
    /// Every frame submitted to the goggles is marked with its FrameKind by a render event queued
    /// right before the game plugin's events, so the layer splits exactly the stereo frames.
    ///
    /// Immersive mode ([XR] Mode, ImmersiveView) uses the same passes with full eye images sized by
    /// the render scale: each 3D camera is moved and turned to the eye and given the headset's
    /// off-centre field of view for it, effects that assume a centred one are switched off for the
    /// eye renders, and the window-sized HUD texture (holding the part of the eye under the HUD
    /// panel) is drawn onto that panel in each eye at submit. The layer shows the eyes as a
    /// projection layer with the same views.
    /// </summary>
    internal static class StereoRenderer
    {
        [DllImport("LiftoffXRGoggles", EntryPoint = "LXG_GetRenderEventFunc")]
        private static extern IntPtr GetGogglesRenderEventFunc();

        [DllImport("LiftoffXRGoggles", EntryPoint = "LXG_GetMaxImageSize")]
        private static extern void GetMaxImageSize(out int width, out int height);

        [DllImport("LiftoffXRGoggles", EntryPoint = "LXG_GetState")]
        private static extern int GetGogglesState();

        private const int GogglesRunning = 3;
        private static readonly string[] gogglesStates = { "Idle", "InstanceReady", "SessionStarting", "Running", "Lost", "Failed" };
        private static readonly bool flipVertically = Array.IndexOf(System.Environment.GetCommandLineArgs(), "-xrgoggles-flip") >= 0;

        private static bool disabledForSession;
        private static string lastBlockReason;
        private static bool stereoWasActive;
        private static FrameKind lastMark = FrameKind.Mono;  // what the layer was last told, in render thread order

        private static IntPtr gogglesRenderEventFunc = IntPtr.Zero;
        private static CommandBuffer commands;
        private static bool gogglesMissing;
        private static int maxImageWidth, maxImageHeight;  // largest image the goggles accept, once known

        private static FrameLayout layout;                       // sizes and path of the current targets
        private static bool haveTargets;
        private static RenderTexture leftTarget, rightTarget;    // eye camera renders, with depth and MSAA
        private static RenderTexture leftHud, rightHud;          // screen-sized: eye image, HUD drawn on top
        private static RenderTexture leftEye, rightEye;          // each eye's image: resolved, scaled, oriented
        private static RenderTexture stereoFrame;                // side by side for the goggles plugin (not with eye swapchains)
        private static IntPtr leftEyePtr, rightEyePtr, stereoFramePtr;
        private static bool eyesFlipped;                         // the eye images were flipped vertically at the last submit

        private static Camera[] cameraBuffer = new Camera[16];
        private static readonly List<Camera> eyeCameras = new List<Camera>();
        private static readonly List<Camera> skippedCameras = new List<Camera>();
        private static readonly List<int> loggedCameraIds = new List<int>();
        private static readonly ByDepth byDepth = new ByDepth();

        private static FlightCameraController flightCameraController;
        private static float nextFlightLookup;
        private static bool snapshotRequested;
        private static int eyesFrame = -1;  // Time.frameCount of the frame whose eyes were rendered

        public static bool StereoActive => stereoWasActive;

        /// <summary>Whether foliage draws should be recorded for replay in the second eye.</summary>
        public static bool RecordQueuedDraws => !disabledForSession && Plugin.StereoEnabled.Value;

        /// <summary>The game plugin's OpenXR state, for diagnostics.</summary>
        public static string GogglesState()
        {
            try
            {
                int state = GetGogglesState();
                return state >= 0 && state < gogglesStates.Length ? gogglesStates[state] : state.ToString();
            }
            catch (Exception)
            {
                return "unknown";
            }
        }

        /// <summary>Whether the goggles show the game; false (asked once) when the game's goggles plugin is missing.</summary>
        public static bool GogglesRunningNow
        {
            get
            {
                if (gogglesMissing) return false;
                try
                {
                    return GetGogglesState() == GogglesRunning;
                }
                catch (Exception)
                {
                    gogglesMissing = true;
                    return false;
                }
            }
        }

        public static void DisableForSession()
        {
            disabledForSession = true;
            RestoreSkippedCameras();
            CheckpointMarkers.Release("stereo 3D is off for this session");
            MarkNextFrame(FrameKind.Mono);
            ReleaseTargets();
        }

        private const string GogglesNotShowing = "the XR goggles aren't showing the game";

        /// <summary>Why stereo can't be drawn at all right now, or null when it can.</summary>
        public static string BlockReason()
        {
            if (disabledForSession) return "it failed earlier this session";
            if (!Plugin.StereoEnabled.Value) return "the toggle is off";
            if (!LayerBridge.Loaded) return "the OpenXR layer didn't load: " + LayerBridge.LoadError;
            // The layer becomes active with the game's first OpenXR instance; with none yet (Idle,
            // e.g. at game start) nothing was started too early.
            if (!LayerBridge.Active)
            {
                return GogglesState() == "Idle" ? GogglesNotShowing
                    : "the XR goggles were started before the OpenXR layer was set up; switch XR goggles off and on";
            }
            if (SystemInfo.copyTextureSupport == CopyTextureSupport.None) return "this GPU can't copy between textures";
            return null;
        }

        /// <summary>True while a drone is being flown (or watched) through the flight camera.</summary>
        public static bool InFlightNow => InFlight();

        private static bool InFlight()
        {
            if (flightCameraController == null && Time.unscaledTime >= nextFlightLookup)
            {
                nextFlightLookup = Time.unscaledTime + 1f;
                flightCameraController = UnityEngine.Object.FindObjectOfType<FlightCameraController>();
            }
            if (flightCameraController == null || !flightCameraController.isActiveAndEnabled) return false;
            var tracked = flightCameraController.TrackingDroneData;
            return tracked != null && tracked.drone != null;
        }

        /// <summary>Why this frame is shown in 2D (menus), or null.</summary>
        private static string FlatReason()
        {
            if (!Plugin.FlatMenus.Value) return null;
            if (!InFlight()) return "menus are shown in 2D";
            if (Cursor.visible && Cursor.lockState != CursorLockMode.Locked) return "the pause menu is shown in 2D while the mouse cursor is visible";
            return null;
        }

        // ---- player loop passes ----

        private struct LiftoffStereoEyePass { }
        private struct LiftoffStereoRestorePass { }

        /// <summary>
        /// Adds the eye pass right before PostLateUpdate.FinishFrameRendering (where Unity renders
        /// the cameras; after all scripts and canvas updates, with the frame's queued mesh draws still
        /// pending) and a restore pass right after it.
        /// </summary>
        public static void InstallFramePasses()
        {
            Type phase = typeof(PostLateUpdate), rendering = typeof(PostLateUpdate.FinishFrameRendering);
            if (PlayerLoopPasses.Insert<LiftoffStereoRestorePass>(phase, rendering, true, RestoreSkippedCameras) &&
                PlayerLoopPasses.Insert<LiftoffStereoEyePass>(phase, rendering, false, EyePass))
            {
                Plugin.Log.LogInfo("Eyes render inside the frame, before Unity renders the cameras. Unity rendering threads: " +
                                   SystemInfo.renderingThreadingMode + (GraphicsJobs ? " (graphics jobs on)." : " (graphics jobs off)."));
                return;
            }
            Plugin.Log.LogError("Could not find Unity's frame rendering step; stereo 3D is unavailable.");
            disabledForSession = true;
        }

        private static void EyePass()
        {
            try
            {
                string blocked = BlockReason() ?? FlatReason();
                if (blocked == null && GetGogglesState() != GogglesRunning) blocked = GogglesNotShowing;
                if (blocked != null)
                {
                    if (Plugin.StereoEnabled.Value && blocked != lastBlockReason)
                    {
                        Plugin.Log.LogInfo("Stereo 3D is on but not drawn: " + blocked + ".");
                    }
                    lastBlockReason = blocked;
                    // Clear it here, not only at submit: the game stops calling its submit when the
                    // goggles stop, and foliage would stay cut down in the 2D game.
                    SetStereoActive(false);
                    CheckpointMarkers.Release("stereo isn't drawn");
                    RestoreHeldEffects();  // the game's own render (2D, paused, goggles off) needs them
                    return;
                }
                lastBlockReason = null;

                int width = Screen.width, height = Screen.height;
                if (width <= 0 || height <= 0) return;
                EnsureTargets(width, height);

                CollectEyeCameras();
                CheckpointMarkers.Collect(layout.Immersive);
                if (layout.Immersive) ImmersiveView.UpdateHud(width / (float)height);
                float half = Plugin.CameraSeparation * 0.5f;
                RenderTexture previous = RenderTexture.active;
                FrameStats.BeginEyes();
                RenderThreadMarks.Mark(LayerBridge.EventEyesBegin);
                try
                {
                    DisableEyeEffects();  // inside the try: RestoreEyeEffects undoes whatever part of it was applied
                    RenderEye(leftTarget, leftHud, -half, 0);
                    RenderThreadMarks.Mark(LayerBridge.EventEyesMid);
                    LoopProfiler.Begin("foliage replay");
                    QueuedDrawReplay.Replay();  // foliage queued for the flight camera was used up by the first eye
                    LoopProfiler.End("foliage replay");
                    RenderEye(rightTarget, rightHud, half, 1);
                    RenderThreadMarks.Mark(LayerBridge.EventEyesEnd);
                }
                finally
                {
                    RestoreEyeEffects();
                    RenderTexture.active = previous;
                    FrameStats.EndEyes();
                }
                eyesFrame = Time.frameCount;

                if (Plugin.SkipMonitorRender.Value) SkipMonitorRenderThisFrame();
                else QueuedDrawReplay.Replay();
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Rendering the eyes failed; switching stereo 3D off for this session. " + e);
                DisableForSession();
            }
            finally
            {
                QueuedDrawReplay.Clear();  // everything recorded this frame has been replayed or isn't needed
            }
        }

        // The game's own render for the monitor is skipped: its cameras are switched off while Unity
        // renders the cameras, and switched back on right after. The monitor shows the left eye.
        private static void SkipMonitorRenderThisFrame()
        {
            foreach (Camera cam in eyeCameras)
            {
                skippedCameras.Add(cam);
                cam.enabled = false;
            }
        }

        private static void RestoreSkippedCameras()
        {
            foreach (Camera cam in skippedCameras)
            {
                if (cam != null) cam.enabled = true;
            }
            skippedCameras.Clear();
        }

        // ---- end of frame: submit to the goggles ----

        /// <summary>Called instead of the game's submit. Returns false to let the game submit its mono frame.</summary>
        public static bool TrySubmitStereoFrame()
        {
            if (eyesFrame != Time.frameCount || !haveTargets)
            {
                SetStereoActive(false);
                CheckpointMarkers.Release("stereo stopped");
                RestoreHeldEffects();
                MarkNextFrame(FrameKind.Mono);  // queued before the game's own submit events
                return false;
            }

            bool eyeSwapchains = layout.UsesEyeSwapchains;
            RenderTexture previous = RenderTexture.active;
            RenderThreadMarks.Mark(LayerBridge.EventSubmitBegin);
            try
            {
                // A camera render is stored upside down relative to what OpenXR shows (the game plugin
                // submits screen captures unflipped), so the eyes are flipped on the way in; the
                // -xrgoggles-flip option leaves that to the game plugin, which the layer's own
                // swapchains don't go through.
                eyesFlipped = eyeSwapchains || !flipVertically;
                ComposeEye(leftTarget, leftHud, leftEye, 0);
                ComposeEye(rightTarget, rightHud, rightEye, 1);
                if (!eyeSwapchains)
                {
                    Graphics.CopyTexture(leftEye, 0, 0, 0, 0, layout.EyeWidth, layout.EyeHeight, stereoFrame, 0, 0, 0, 0);
                    Graphics.CopyTexture(rightEye, 0, 0, 0, 0, layout.EyeWidth, layout.EyeHeight, stereoFrame, 0, 0, layout.EyeWidth, 0);
                }
                if (Plugin.SkipMonitorRender.Value && Plugin.MonitorMirror.Value)
                {
                    RenderThreadMarks.Mark(LayerBridge.EventMirrorBegin);
                    // The monitor shows the left eye (immersive: the part under the HUD panel, with the HUD).
                    Graphics.Blit(leftHud, (RenderTexture)null);
                    RenderThreadMarks.Mark(LayerBridge.EventMirrorEnd);
                }
                if (snapshotRequested)
                {
                    snapshotRequested = false;
                    SaveSnapshot();
                }
            }
            finally
            {
                RenderTexture.active = previous;
            }

            SetStereoActive(true);
            LayerBridge.SetOptions(Plugin.LayerMode.Value, Plugin.ScreenSeparation.Value, Plugin.AutoIpd.Value);

            if (gogglesRenderEventFunc == IntPtr.Zero) gogglesRenderEventFunc = GetGogglesRenderEventFunc();
            CommandBuffer cb = Commands();
            cb.IssuePluginEvent(LayerBridge.RenderEventFunc, LayerBridge.EventFor(layout.Kind));
            cb.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, LayerBridge.EventSubmit, LayerBridge.Timestamp());
            if (eyeSwapchains)
            {
                cb.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, LayerBridge.EventCopyLeftEye, leftEyePtr);
                cb.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, LayerBridge.EventCopyRightEye, rightEyePtr);
            }
            // With eye swapchains the game plugin gets the left eye: one eye's size, like its 2D
            // frames, so it keeps its swapchain; the layer shows the eye swapchains instead.
            IntPtr source = eyeSwapchains ? leftEyePtr : stereoFramePtr;
            cb.IssuePluginEventAndData(gogglesRenderEventFunc, GogglesHook.EventPrepareSource, source);
            cb.IssuePluginEventAndData(gogglesRenderEventFunc, GogglesHook.EventSubmitFrame, source);
            cb.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, LayerBridge.EventGogglesEnd, LayerBridge.Timestamp());
            Graphics.ExecuteCommandBuffer(cb);
            lastMark = layout.Kind;
            return true;
        }

        // The eye's screen-sized image (3D and HUD) scaled into the eye image; or, when the window
        // isn't one eye's size, the full-resolution 3D image with the window-sized HUD drawn over it;
        // or, immersive, the 3D image with the HUD drawn onto its panel.
        private static void ComposeEye(RenderTexture target, RenderTexture hud, RenderTexture eye, int eyeIndex)
        {
            if (!layout.CompositeHud)
            {
                Graphics.Blit(hud, eye, FlipScale(eyesFlipped), FlipOffset(eyesFlipped));
                return;
            }
            Graphics.Blit(target, eye, FlipScale(eyesFlipped), FlipOffset(eyesFlipped));
            if (layout.Immersive) HudCompositor.DrawOnto(hud, eye, ImmersiveView.HudCorners(eyeIndex), eyesFlipped);
            else HudCompositor.DrawOver(hud, eye, eyesFlipped);
        }

        private static Vector2 FlipScale(bool flip) => flip ? new Vector2(1f, -1f) : Vector2.one;
        private static Vector2 FlipOffset(bool flip) => flip ? new Vector2(0f, 1f) : Vector2.zero;

        private static CommandBuffer Commands()
        {
            if (commands == null) commands = new CommandBuffer { name = "Liftoff Stereo 3D" };
            commands.Clear();
            return commands;
        }

        /// <summary>Tells the layer, in render thread order, how to treat the next submitted frame.</summary>
        private static void MarkNextFrame(FrameKind kind)
        {
            if (kind == lastMark || !LayerBridge.Loaded) return;
            CommandBuffer cb = Commands();
            cb.IssuePluginEvent(LayerBridge.RenderEventFunc, LayerBridge.EventFor(kind));
            Graphics.ExecuteCommandBuffer(cb);
            lastMark = kind;
        }

        private static void SetStereoActive(bool active)
        {
            if (active == stereoWasActive) return;
            stereoWasActive = active;
            if (!active)
            {
                Plugin.Log.LogInfo("Stereo 3D paused; the goggles show the normal 2D screen.");
                return;
            }
            // Immersive places the eyes at the headset's eye positions (the distance is in the
            // "Immersive: eye views" line); the screen mode uses CameraSeparation.
            string eyes = layout.Immersive
                ? $"eye cameras at the headset's eye positions ({Plugin.ImmersiveEffectStrength.Value:0}% effect)"
                : $"camera separation {Plugin.CameraSeparation * 100f:0.0} cm ({Plugin.EffectStrength.Value:0}% effect)";
            Plugin.Log.LogInfo($"Stereo 3D on: {layout.Summary()}; {Plugin.LayerMode.Value} layer; {eyes}.");
        }

        // ---- eye rendering ----

        private static void CollectEyeCameras()
        {
            int count = Camera.allCamerasCount;
            if (cameraBuffer.Length < count) cameraBuffer = new Camera[count * 2];
            count = Camera.GetAllCameras(cameraBuffer);
            eyeCameras.Clear();
            for (int i = 0; i < count; i++)
            {
                Camera cam = cameraBuffer[i];
                cameraBuffer[i] = null;
                if (cam == null || cam.targetTexture != null || cam.cameraType != CameraType.Game || !cam.isActiveAndEnabled) continue;
                eyeCameras.Add(cam);
            }
            eyeCameras.Sort(byDepth);
            LogCamerasIfChanged();
        }

        // A cached comparer: List.Sort(Comparison) wraps the delegate in a new object on every call.
        private sealed class ByDepth : IComparer<Camera>
        {
            public int Compare(Camera a, Camera b) => a.depth.CompareTo(b.depth);
        }

        private static readonly List<Behaviour> disabledEffects = new List<Behaviour>();
        private static readonly List<Behaviour> effectBuffer = new List<Behaviour>();
        private static string effectsOffSetting;
        private static readonly HashSet<string> effectsOff = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        // Type.Name builds a new string on every call in Unity's Mono; the names are looked up per frame.
        private static readonly Dictionary<Type, string> effectTypeNames = new Dictionary<Type, string>();
        // Immersive-only effects kept off between frames (see DisableEffectBehaviours), and the
        // ImmersiveAmbientOcclusion value they were held with.
        private static readonly List<Behaviour> heldEffects = new List<Behaviour>();
        private static bool heldWithAo;

        /// <summary>
        /// Switches off, for the eye renders only, the camera effects named in EyeEffectsOff (and in
        /// immersive mode those that assume a centred view), then applies the eye-only quality trims.
        /// The effects go first: the fisheye lens's OnDisable resets the LOD bias, which would
        /// otherwise overwrite the Headset Detail (LOD) one.
        /// </summary>
        private static void DisableEyeEffects()
        {
            string setting = Plugin.EyeEffectsOff.Value ?? "";
            if (setting != effectsOffSetting)
            {
                effectsOffSetting = setting;
                effectsOff.Clear();
                foreach (string name in setting.Split(','))
                {
                    if (name.Trim().Length > 0) effectsOff.Add(name.Trim());
                }
            }
            DisableEffectBehaviours();
            savedCascades = savedLodBias = savedPixelLights = -1f;
            int pixelLights = Plugin.EyePixelLightCount.Value;
            if (pixelLights > 0 && pixelLights < QualitySettings.pixelLightCount)
            {
                savedPixelLights = QualitySettings.pixelLightCount;
                QualitySettings.pixelLightCount = pixelLights;
            }
            int cascades = Plugin.EyeShadowCascades.Value;
            if (cascades > 0 && cascades < QualitySettings.shadowCascades)
            {
                savedCascades = QualitySettings.shadowCascades;
                QualitySettings.shadowCascades = cascades;
            }
            float lodBias = EffectiveLodBias();
            if (lodBias > 0f && lodBias < QualitySettings.lodBias)
            {
                savedLodBias = QualitySettings.lodBias;
                QualitySettings.lodBias = lodBias;
            }
            float shadowDistance = Plugin.EyeShadowDistance.Value;
            savedShadowDistance = -1f;
            if (shadowDistance > 0f && shadowDistance < QualitySettings.shadowDistance)
            {
                savedShadowDistance = QualitySettings.shadowDistance;
                QualitySettings.shadowDistance = shadowDistance;
            }
        }

        // The ambient occlusion and the fisheye lens rebuild their materials, meshes and maps in
        // OnEnable and destroy them in OnDisable, so switching them off and on around every frame's
        // eye renders churns resources each frame. While immersive is drawn with SkipMonitorRender
        // nothing else renders these cameras (the monitor gets the left eye), so those effects are
        // held off between frames instead, and switched back on whenever that stops
        // (RestoreHeldEffects). EyeEffectsOff effects are still switched per frame.
        private static void DisableEffectBehaviours()
        {
            bool immersive = layout.Immersive;
            bool hold = immersive && Plugin.SkipMonitorRender.Value;
            bool ambientOcclusion = Plugin.ImmersiveAmbientOcclusion.Value;
            if (!hold || heldWithAo != ambientOcclusion) RestoreHeldEffects();
            heldWithAo = ambientOcclusion;
            if (effectsOff.Count == 0 && !immersive) return;
            foreach (Camera cam in eyeCameras)
            {
                cam.GetComponents(effectBuffer);  // fills the reused list: no array per camera per frame
                foreach (Behaviour b in effectBuffer)
                {
                    if (b == null || b == cam || !b.enabled) continue;  // held effects are off, so skipped
                    Type type = b.GetType();
                    if (!effectTypeNames.TryGetValue(type, out string name)) effectTypeNames[type] = name = type.Name;
                    if (immersive && b is UnityEngine.PostProcessing.PostProcessingBehaviour post) DisableTemporalAntialiasing(post);
                    bool immersiveOff = immersive && OffWhenImmersive(name);
                    if (!immersiveOff && !effectsOff.Contains(name)) continue;
                    b.enabled = false;
                    if (!immersiveOff || !hold) disabledEffects.Add(b);
                    else if (!heldEffects.Contains(b)) heldEffects.Add(b);  // the game may have switched it back on
                }
            }
            effectBuffer.Clear();
        }

        /// <summary>Switches the effects held off for immersive mode back on.</summary>
        private static void RestoreHeldEffects()
        {
            foreach (Behaviour b in heldEffects)
            {
                if (b != null) b.enabled = true;
            }
            heldEffects.Clear();
        }

        private static bool warnedFisheye, warnedTaa;
        private static readonly List<UnityEngine.PostProcessing.PostProcessingProfile> taaOff = new List<UnityEngine.PostProcessing.PostProcessingProfile>();

        // Effects that assume a centred field of view, which the headset's eye views aren't: the
        // ambient occlusion rebuilds view rays from fieldOfView and aspect alone (its shading would
        // sit beside the objects), and the fisheye lens replaces the projection.
        private static bool OffWhenImmersive(string effect)
        {
            if (effect == "AmplifyOcclusionEffect") return !Plugin.ImmersiveAmbientOcclusion.Value;
            if (effect != "LiftoffFisheye") return false;
            if (!warnedFisheye)
            {
                warnedFisheye = true;
                Plugin.Log.LogWarning("Immersive: the fisheye lens (LiftoffFisheye) is on; it is switched off for the eye renders, which use the headset's own field of view.");
            }
            return true;
        }

        // Post Processing's temporal anti-aliasing replaces the camera's projection with a jittered
        // centred one from fieldOfView and aspect, which would undo the eye's off-centre view: it is
        // switched off in the profile for the eye renders (restored with the effects).
        private static void DisableTemporalAntialiasing(UnityEngine.PostProcessing.PostProcessingBehaviour post)
        {
            var profile = post.profile;
            if (profile == null || !profile.antialiasing.enabled || profile.antialiasing.settings.method != UnityEngine.PostProcessing.AntialiasingModel.Method.Taa) return;
            profile.antialiasing.enabled = false;
            taaOff.Add(profile);
            if (warnedTaa) return;
            warnedTaa = true;
            Plugin.Log.LogWarning("Immersive: Post Processing's temporal anti-aliasing is on; it is switched off for the eye renders (it would replace the eye's off-centre view).");
        }

        private static float savedShadowDistance = -1f, savedCascades = -1f, savedLodBias = -1f, savedPixelLights = -1f;
        private static bool warnedNoGraphicsJobs;

        /// <summary>
        /// Graphics jobs (enabled in boot.config by the installer and GraphicsJobsRepair) take most
        /// of the eye renders' work off the main thread. Without them two eye renders don't fit in a
        /// 90 Hz frame, so unless EyeLodBias is set, simpler models are used sooner (LOD bias 0.5).
        /// </summary>
        public static bool GraphicsJobs
        {
            get
            {
                RenderingThreadingMode mode = SystemInfo.renderingThreadingMode;
                return mode == RenderingThreadingMode.LegacyJobified || mode == RenderingThreadingMode.NativeGraphicsJobs ||
                       mode == RenderingThreadingMode.NativeGraphicsJobsWithoutRenderThread;
            }
        }

        private static float EffectiveLodBias()
        {
            float lodBias = Plugin.EyeLodBias.Value;
            if (lodBias > 0f || GraphicsJobs) return lodBias;
            if (!warnedNoGraphicsJobs)
            {
                warnedNoGraphicsJobs = true;
                Plugin.Log.LogWarning("Unity graphics jobs are off (Liftoff_Data\\boot.config lacks gfx-enable-gfx-jobs=1; a game update or " +
                                      "file check may have reset it). Using LOD bias 0.5 in the headset to keep the frame rate until they are back (see the error at start-up).");
            }
            return 0.5f;
        }

        private static void RestoreEyeEffects()
        {
            if (savedCascades >= 0f) QualitySettings.shadowCascades = (int)savedCascades;
            if (savedLodBias >= 0f) QualitySettings.lodBias = savedLodBias;
            if (savedPixelLights >= 0f) QualitySettings.pixelLightCount = (int)savedPixelLights;
            savedCascades = savedLodBias = savedPixelLights = -1f;
            if (savedShadowDistance >= 0f) QualitySettings.shadowDistance = savedShadowDistance;
            savedShadowDistance = -1f;
            foreach (Behaviour b in disabledEffects)
            {
                if (b != null) b.enabled = true;
            }
            disabledEffects.Clear();
            foreach (var profile in taaOff)
            {
                if (profile != null) profile.antialiasing.enabled = true;
            }
            taaOff.Clear();
        }

        /// <summary>
        /// Overlay cameras (they only clear depth, like the HUD camera) stay put: the HUD then sits at
        /// the virtual screen's depth in both eyes, and its canvas isn't rebuilt for each eye.
        /// </summary>
        private static bool MovesWithEye(Camera cam) =>
            cam.clearFlags != CameraClearFlags.Depth && cam.clearFlags != CameraClearFlags.Nothing;

        /// <summary>
        /// Renders the screen's camera stack for one eye: the 3D cameras, moved sideways by offset
        /// metres, into target (eye resolution); then that image upscaled into hud (screen size) with
        /// the overlay cameras drawn on top. The HUD canvases size themselves from their camera's
        /// pixel size, so drawing them at any other size than the screen's would re-layout them
        /// mid-frame (doubled text, wasted time).
        ///
        /// Immersive: the 3D cameras are moved and turned to the headset's eye (index eye, 0 left)
        /// and given its off-centre field of view instead of the sideways offset.
        /// </summary>
        private static void RenderEye(RenderTexture target, RenderTexture hud, float offset, int eye)
        {
            bool immersive = layout.Immersive;
            RenderTexture.active = target;
            GL.Clear(true, true, Color.black);
            bool onHud = false;
            foreach (Camera cam in eyeCameras)
            {
                bool moves = MovesWithEye(cam);
                if (!onHud && !moves)
                {
                    CopyToHud(target, hud, eye);
                    onHud = true;
                }
                RenderTexture into = onHud ? hud : target;
                Transform t = cam.transform;
                Vector3 localPosition = t.localPosition;
                Quaternion localRotation = t.localRotation;
                float fieldOfView = cam.fieldOfView;
                RenderTexture oldTarget = cam.targetTexture;
                // Read before the target is set, so this is the screen's aspect ratio. It is kept: the
                // eye target matches it only to rounding, and the HUD texture must match the monitor
                // exactly. With an XR Resolution the 3D cameras take the eye's aspect, which differs
                // from the window's only if the window didn't take the size it was asked for.
                float aspect = moves && layout.Kind != FrameKind.Stereo ? layout.EyeWidth / (float)layout.EyeHeight : cam.aspect;
                bool occlusion = cam.useOcclusionCulling;
                float farClip = cam.farClipPlane;
                string section = LoopProfiler.Installed ? (eye == 0 ? "left eye " : "right eye ") + cam.name : null;
                try
                {
                    if (moves)
                    {
                        if (!immersive) t.position += t.right * offset;
                        if (!Plugin.EyeOcclusionCulling.Value) cam.useOcclusionCulling = false;
                        float eyeFar = Plugin.EyeFarClip.Value;
                        if (eyeFar > 0f && eyeFar < farClip && eyeFar > cam.nearClipPlane) cam.farClipPlane = eyeFar;
                    }
                    cam.targetTexture = into;
                    // Immersive: after the far clip and the target, which the eye's projection uses.
                    if (moves && immersive) ImmersiveView.Apply(cam, eye);
                    else cam.aspect = aspect;
                    if (moves && ReferenceEquals(cam, CheckpointMarkers.ReferenceCamera)) CheckpointMarkers.CaptureEye(cam, offset);
                    if (section != null) LoopProfiler.Begin(section);
                    cam.Render();
                    if (section != null) LoopProfiler.End(section);
                }
                finally
                {
                    cam.targetTexture = oldTarget;
                    if (moves && immersive)
                    {
                        // The game never gives these cameras a projection of their own (it sets
                        // fieldOfView), so the reset brings back exactly what they had.
                        cam.ResetProjectionMatrix();
                        cam.fieldOfView = fieldOfView;
                        t.localRotation = localRotation;
                    }
                    cam.ResetAspect();  // the game never sets these cameras' aspect itself
                    cam.useOcclusionCulling = occlusion;
                    cam.farClipPlane = farClip;
                    t.localPosition = localPosition;
                }
            }
            if (!onHud) CopyToHud(target, hud, eye);
            CheckpointMarkers.Draw(hud);  // over the HUD, so the composited path carries them too
        }

        // The 3D image into the screen-sized texture the HUD draws on. When the HUD is composited over
        // the full-resolution eye, its alpha is cleared so that only the HUD's own pixels cover the eye.
        // Immersive: the markers go into the eye image at their gates first, and the HUD texture gets
        // the part of the eye image under the HUD panel (what the monitor mirror shows behind the HUD).
        private static void CopyToHud(RenderTexture target, RenderTexture hud, int eye)
        {
            if (!layout.Immersive)
            {
                Graphics.Blit(target, hud);
            }
            else
            {
                CheckpointMarkers.DrawInEye(target, ImmersiveView.HudPixelScale(eye, target.width, layout.ScreenWidth));
                Rect bounds = ImmersiveView.HudBounds(eye);
                Graphics.Blit(target, hud, bounds.size, bounds.position);
            }
            if (layout.CompositeHud) HudCompositor.ClearAlpha(hud);
        }

        // Compares instance ids in place: runs every eye-pass frame, so it must not allocate.
        private static bool CamerasChanged()
        {
            bool same = loggedCameraIds.Count == eyeCameras.Count;
            for (int i = 0; same && i < eyeCameras.Count; i++) same = loggedCameraIds[i] == eyeCameras[i].GetInstanceID();
            if (same) return false;
            loggedCameraIds.Clear();
            foreach (Camera cam in eyeCameras) loggedCameraIds.Add(cam.GetInstanceID());
            return true;
        }

        private static void LogCamerasIfChanged()
        {
            if (!CamerasChanged()) return;
            var sb = new StringBuilder();
            sb.Append("Eyes render ").Append(eyeCameras.Count).Append(" camera(s):");
            foreach (Camera cam in eyeCameras)
            {
                sb.Append($"\n  '{cam.name}' {(MovesWithEye(cam) ? "3D" : "overlay, fixed")} depth={cam.depth} clear={cam.clearFlags} rect={cam.rect} mask=0x{cam.cullingMask:X8} ortho={cam.orthographic} near={cam.nearClipPlane:0.###} far={cam.farClipPlane:0} occlusion={cam.useOcclusionCulling} depthTexture={cam.depthTextureMode}");
                sb.Append("\n    effects:");
                foreach (Behaviour b in cam.GetComponents<Behaviour>())
                {
                    if (b != null && b != cam) sb.Append(' ').Append(b.GetType().Name).Append(b.enabled ? "" : "(off)");
                }
            }
            sb.Append($"\n  quality '{QualitySettings.names[QualitySettings.GetQualityLevel()]}': shadows {QualitySettings.shadows} {QualitySettings.shadowResolution}, " +
                      $"{QualitySettings.shadowCascades} cascades, distance {QualitySettings.shadowDistance:0} m, LOD bias {QualitySettings.lodBias:0.##}, pixel lights {QualitySettings.pixelLightCount}");
            // With the monitor render skipped, the left eye is blitted to the monitor after the overlay
            // canvases have drawn, so they show nowhere.
            string overlayNote = Plugin.SkipMonitorRender.Value ? "(not shown while stereo is drawn)" : "(monitor only, not in the headset)";
            foreach (Canvas canvas in UnityEngine.Object.FindObjectsOfType<Canvas>())
            {
                if (canvas.isRootCanvas && canvas.renderMode == RenderMode.ScreenSpaceOverlay && canvas.isActiveAndEnabled)
                {
                    sb.Append($"\n  overlay canvas '{canvas.name}' {overlayNote}");
                }
            }
            Plugin.Log.LogInfo(sb.ToString());
        }

        // ---- snapshot ----

        /// <summary>Saves the next stereo frame (as sent to the goggles) to BepInEx\stereo3d-snapshot.png.</summary>
        public static void RequestSnapshot()
        {
            if (stereoWasActive) snapshotRequested = true;
            else Plugin.Log.LogInfo("No stereo frame to save: stereo 3D isn't being drawn right now.");
        }

        // A diagnostics key: a failure (e.g. the old PNG locked by an image viewer) only logs a
        // warning, instead of reaching the submit hook, which would switch stereo off.
        private static void SaveSnapshot()
        {
            Texture2D tex = null;
            try
            {
                // From the eye images, so it works the same whether they go side by side or to the
                // layer's eye swapchains.
                int w = leftEye.width, h = leftEye.height;
                tex = new Texture2D(2 * w, h, TextureFormat.RGBA32, false, false);
                RenderTexture.active = leftEye;
                tex.ReadPixels(new Rect(0, 0, w, h), 0, 0, false);
                RenderTexture.active = rightEye;
                tex.ReadPixels(new Rect(0, 0, w, h), w, 0, false);
                // ReadPixels shows flipped eyes upside down compared with the headset; flip them back
                // so the snapshot looks like what the headset shows.
                if (eyesFlipped) FlipRows(tex);
                tex.Apply(false);
                string path = System.IO.Path.Combine(BepInEx.Paths.BepInExRootPath, "stereo3d-snapshot.png");
                System.IO.File.WriteAllBytes(path, ImageConversion.EncodeToPNG(tex));
                Plugin.Log.LogInfo($"Saved the stereo frame ({2 * w}x{h}: left eye | right eye, {w}x{h} each, " +
                                   (layout.UsesEyeSwapchains ? "from the layer's eye swapchains" : "as in the goggles' frame") + $") to {path}.");
            }
            catch (Exception e)
            {
                Plugin.Log.LogWarning("Could not save the stereo snapshot: " + e.Message);
            }
            finally
            {
                if (tex != null) UnityEngine.Object.Destroy(tex);
            }
        }

        private static void FlipRows(Texture2D tex)
        {
            int w = tex.width, h = tex.height;
            Color32[] pixels = tex.GetPixels32();
            var row = new Color32[w];
            for (int y = 0; y < h / 2; y++)
            {
                int top = y * w, bottom = (h - 1 - y) * w;
                Array.Copy(pixels, top, row, 0, w);
                Array.Copy(pixels, bottom, pixels, top, w);
                Array.Copy(row, 0, pixels, bottom, w);
            }
            tex.SetPixels32(pixels);
        }

        // ---- render targets ----

        // Recomputed every eye-pass frame from plain numbers; the targets are rebuilt only when it changes.
        private static void EnsureTargets(int width, int height)
        {
            int scalePercent = Mathf.RoundToInt(Plugin.EyeResolution.Value);
            // The game's anti-aliasing option can change from the pause menu while the targets are kept.
            int msaa = Mathf.Max(1, QualitySettings.antiAliasing);
            Vector2Int chosen = XrResolution.Eye;
            FrameLayout wanted = ImmersiveNow()
                ? FrameLayout.ForImmersive(width, height, msaa, MaxImageSize(), ImmersiveView.EyeSize, Plugin.LayerSwapchains.Value, EyeSwapchainsUnavailable())
                : FrameLayout.For(width, height, scalePercent, msaa, MaxImageSize(), chosen, Plugin.LayerSwapchains.Value,
                                  chosen == Vector2Int.zero ? FrameLayout.Note.None : EyeSwapchainsUnavailable(),
                                  chosen != Vector2Int.zero && HudCompositor.Ready);
            if (haveTargets && wanted.Equals(layout) && leftTarget.IsCreated() && leftEye.IsCreated() && (stereoFrame == null || stereoFrame.IsCreated()))
            {
                return;
            }
            ReleaseTargets();
            layout = wanted;
            CreateTargets();
            Plugin.Log.LogInfo($"{layout.Describe()} {QualitySettings.activeColorSpace} color space." + (layout.Immersive ? " " + ImmersiveView.Describe() : ""));
        }

        private static string lastImmersiveReason;

        // Whether this frame is drawn immersive: chosen, and the layer has the eye views and the
        // recommended size. Reads them every frame (no allocation); a reason not to is logged once.
        private static bool ImmersiveNow()
        {
            if (!ImmersiveView.Wanted)
            {
                lastImmersiveReason = null;
                return false;
            }
            string why = ImmersiveView.Unavailable();
            if (why != null && why != lastImmersiveReason)
            {
                Plugin.Log.LogInfo("Immersive mode is on but not drawn: " + why + "; showing the virtual screen meanwhile.");
            }
            lastImmersiveReason = why;
            return why == null;
        }

        private static void CreateTargets()
        {
            int msaa = layout.Msaa;
            leftTarget = Create(layout.RenderWidth, layout.RenderHeight, 24, msaa, RenderTextureReadWrite.Default, "Stereo3D left eye target");
            rightTarget = Create(layout.RenderWidth, layout.RenderHeight, 24, msaa, RenderTextureReadWrite.Default, "Stereo3D right eye target");
            leftHud = Create(layout.ScreenWidth, layout.ScreenHeight, 24, 1, RenderTextureReadWrite.Default, "Stereo3D left eye with HUD", layout.Immersive);
            rightHud = Create(layout.ScreenWidth, layout.ScreenHeight, 24, 1, RenderTextureReadWrite.Default, "Stereo3D right eye with HUD", layout.Immersive);
            leftEye = Create(layout.EyeWidth, layout.EyeHeight, 0, 1, RenderTextureReadWrite.sRGB, "Stereo3D left eye");
            rightEye = Create(layout.EyeWidth, layout.EyeHeight, 0, 1, RenderTextureReadWrite.sRGB, "Stereo3D right eye");
            leftEyePtr = leftEye.GetNativeTexturePtr();
            rightEyePtr = rightEye.GetNativeTexturePtr();
            if (!layout.UsesEyeSwapchains)
            {
                stereoFrame = Create(layout.FrameWidth, layout.FrameHeight, 0, 1, RenderTextureReadWrite.sRGB, "Stereo3D frame");
                stereoFramePtr = stereoFrame.GetNativeTexturePtr();
            }
            haveTargets = true;
        }

        // Cached once the goggles report it (they do once their OpenXR session exists).
        private static Vector2Int MaxImageSize()
        {
            if (maxImageWidth <= 0 || maxImageHeight <= 0)
            {
                try { GetMaxImageSize(out maxImageWidth, out maxImageHeight); } catch (Exception) { }
            }
            return new Vector2Int(maxImageWidth, maxImageHeight);
        }

        // Why the layer's eye swapchains can't take the eye images right now, or None.
        private static FrameLayout.Note EyeSwapchainsUnavailable()
        {
            if (SystemInfo.graphicsDeviceType != GraphicsDeviceType.Direct3D11) return FrameLayout.Note.NotDirect3D11;
            switch (LayerBridge.EyeSwapchains)
            {
                case EyeSwapchainState.Ready: return FrameLayout.Note.None;
                case EyeSwapchainState.NotDirect3D11: return FrameLayout.Note.NotDirect3D11;
                case EyeSwapchainState.Failed: return FrameLayout.Note.LayerFailed;
                default: return FrameLayout.Note.LayerNotReady;
            }
        }

        // mipmapped: for the immersive HUD, drawn smaller than its size onto the panel (HudCompositor
        // generates the mips when it draws).
        private static RenderTexture Create(int width, int height, int depth, int msaa, RenderTextureReadWrite readWrite, string name,
                                            bool mipmapped = false)
        {
            var rt = new RenderTexture(width, height, depth, RenderTextureFormat.ARGB32, readWrite)
            {
                name = name,
                antiAliasing = msaa,
                useMipMap = mipmapped,
                autoGenerateMips = false,
            };
            if (mipmapped) rt.filterMode = FilterMode.Trilinear;
            rt.Create();
            return rt;
        }

        // Also the exit for every stop of the current layout (Screen <-> Immersive, stereo toggled
        // off, DisableForSession, plugin unloaded): the held immersive effects come back on.
        public static void ReleaseTargets()
        {
            RestoreHeldEffects();
            Release(ref leftTarget);
            Release(ref rightTarget);
            Release(ref leftHud);
            Release(ref rightHud);
            Release(ref leftEye);
            Release(ref rightEye);
            Release(ref stereoFrame);
            leftEyePtr = rightEyePtr = stereoFramePtr = IntPtr.Zero;
            haveTargets = false;
            maxImageWidth = maxImageHeight = 0;  // another runtime may allow another size
        }

        private static void Release(ref RenderTexture rt)
        {
            if (rt == null) return;
            rt.Release();
            UnityEngine.Object.Destroy(rt);
            rt = null;
        }
    }
}
