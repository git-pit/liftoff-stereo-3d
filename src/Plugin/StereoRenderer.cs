using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.LowLevel;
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
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != typeof(PostLateUpdate)) continue;
                var phase = root.subSystemList[i];
                var systems = new List<PlayerLoopSystem>(phase.subSystemList);
                int index = systems.FindIndex(sys => sys.type == typeof(PostLateUpdate.FinishFrameRendering));
                if (index < 0) break;
                systems.Insert(index + 1, new PlayerLoopSystem { type = typeof(LiftoffStereoRestorePass), updateDelegate = RestoreSkippedCameras });
                systems.Insert(index, new PlayerLoopSystem { type = typeof(LiftoffStereoEyePass), updateDelegate = EyePass });
                phase.subSystemList = systems.ToArray();
                root.subSystemList[i] = phase;
                PlayerLoop.SetPlayerLoop(root);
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
                    return;
                }
                lastBlockReason = null;

                int width = Screen.width, height = Screen.height;
                if (width <= 0 || height <= 0) return;
                EnsureTargets(width, height);

                CollectEyeCameras();
                CheckpointMarkers.Collect();
                float half = Plugin.CameraSeparation * 0.5f;
                RenderTexture previous = RenderTexture.active;
                FrameStats.BeginEyes();
                MarkRenderThread(LayerBridge.EventEyesBegin);
                try
                {
                    DisableEyeEffects();  // inside the try: RestoreEyeEffects undoes whatever part of it was applied
                    RenderEye(leftTarget, leftHud, -half);
                    LoopProfiler.Begin("foliage replay");
                    QueuedDrawReplay.Replay();  // foliage queued for the flight camera was used up by the first eye
                    LoopProfiler.End("foliage replay");
                    RenderEye(rightTarget, rightHud, half);
                    MarkRenderThread(LayerBridge.EventEyesEnd);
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
                MarkNextFrame(FrameKind.Mono);  // queued before the game's own submit events
                return false;
            }

            bool eyeSwapchains = layout.Kind == FrameKind.EyeSwapchains;
            RenderTexture previous = RenderTexture.active;
            try
            {
                // A camera render is stored upside down relative to what OpenXR shows (the game plugin
                // submits screen captures unflipped), so the eyes are flipped on the way in; the
                // -xrgoggles-flip option leaves that to the game plugin, which the layer's own
                // swapchains don't go through.
                eyesFlipped = eyeSwapchains || !flipVertically;
                ComposeEye(leftTarget, leftHud, leftEye);
                ComposeEye(rightTarget, rightHud, rightEye);
                if (!eyeSwapchains)
                {
                    Graphics.CopyTexture(leftEye, 0, 0, 0, 0, layout.EyeWidth, layout.EyeHeight, stereoFrame, 0, 0, 0, 0);
                    Graphics.CopyTexture(rightEye, 0, 0, 0, 0, layout.EyeWidth, layout.EyeHeight, stereoFrame, 0, 0, layout.EyeWidth, 0);
                }
                if (Plugin.SkipMonitorRender.Value)
                {
                    Graphics.Blit(leftHud, (RenderTexture)null);  // the monitor shows the left eye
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
            Graphics.ExecuteCommandBuffer(cb);
            lastMark = layout.Kind;
            return true;
        }

        // The eye's screen-sized image (3D and HUD) scaled into the eye image; or, when the window
        // isn't one eye's size, the full-resolution 3D image with the window-sized HUD drawn over it.
        private static void ComposeEye(RenderTexture target, RenderTexture hud, RenderTexture eye)
        {
            if (!layout.CompositeHud)
            {
                Graphics.Blit(hud, eye, FlipScale(eyesFlipped), FlipOffset(eyesFlipped));
                return;
            }
            Graphics.Blit(target, eye, FlipScale(eyesFlipped), FlipOffset(eyesFlipped));
            HudCompositor.DrawOver(hud, eye, eyesFlipped);
        }

        private static Vector2 FlipScale(bool flip) => flip ? new Vector2(1f, -1f) : Vector2.one;
        private static Vector2 FlipOffset(bool flip) => flip ? new Vector2(0f, 1f) : Vector2.zero;

        private static CommandBuffer Commands()
        {
            if (commands == null) commands = new CommandBuffer { name = "Liftoff Stereo 3D" };
            commands.Clear();
            return commands;
        }

        /// <summary>
        /// Timestamps a point of the eye pass for the layer, which reads the clock again when the
        /// render thread gets there: that gives the render thread's time for the eyes and its lag.
        /// </summary>
        private static void MarkRenderThread(int eventId)
        {
            CommandBuffer cb = Commands();
            cb.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, eventId, LayerBridge.Timestamp());
            Graphics.ExecuteCommandBuffer(cb);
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
            Plugin.Log.LogInfo(active
                ? $"Stereo 3D on: {layout.Summary()}; {Plugin.LayerMode.Value} layer; " +
                  $"camera separation {Plugin.CameraSeparation * 100f:0.0} cm ({Plugin.EffectStrength.Value:0}% effect)."
                : "Stereo 3D paused; the goggles show the normal 2D screen.");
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

        /// <summary>Switches off, for the eye renders only, the camera effects named in EyeEffectsOff.</summary>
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
            if (effectsOff.Count == 0) return;
            foreach (Camera cam in eyeCameras)
            {
                cam.GetComponents(effectBuffer);  // fills the reused list: no array per camera per frame
                foreach (Behaviour b in effectBuffer)
                {
                    if (b == null || b == cam || !b.enabled || !effectsOff.Contains(b.GetType().Name)) continue;
                    b.enabled = false;
                    disabledEffects.Add(b);
                }
            }
            effectBuffer.Clear();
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
        /// </summary>
        private static void RenderEye(RenderTexture target, RenderTexture hud, float offset)
        {
            RenderTexture.active = target;
            GL.Clear(true, true, Color.black);
            bool onHud = false;
            foreach (Camera cam in eyeCameras)
            {
                bool moves = MovesWithEye(cam);
                if (!onHud && !moves)
                {
                    CopyToHud(target, hud);
                    onHud = true;
                }
                RenderTexture into = onHud ? hud : target;
                Transform t = cam.transform;
                Vector3 localPosition = t.localPosition;
                RenderTexture oldTarget = cam.targetTexture;
                // Read before the target is set, so this is the screen's aspect ratio. It is kept: the
                // eye target matches it only to rounding, and the HUD texture must match the monitor
                // exactly. With an XR Resolution the 3D cameras take the eye's aspect, which differs
                // from the window's only if the window didn't take the size it was asked for.
                float aspect = moves && layout.Kind != FrameKind.Stereo ? layout.EyeWidth / (float)layout.EyeHeight : cam.aspect;
                bool occlusion = cam.useOcclusionCulling;
                float farClip = cam.farClipPlane;
                string section = LoopProfiler.Installed ? (offset < 0f ? "left eye " : "right eye ") + cam.name : null;
                try
                {
                    if (moves)
                    {
                        t.position += t.right * offset;
                        if (!Plugin.EyeOcclusionCulling.Value) cam.useOcclusionCulling = false;
                        float eyeFar = Plugin.EyeFarClip.Value;
                        if (eyeFar > 0f && eyeFar < farClip && eyeFar > cam.nearClipPlane) cam.farClipPlane = eyeFar;
                    }
                    cam.targetTexture = into;
                    cam.aspect = aspect;
                    if (moves && ReferenceEquals(cam, CheckpointMarkers.ReferenceCamera)) CheckpointMarkers.CaptureEye(cam, offset);
                    if (section != null) LoopProfiler.Begin(section);
                    cam.Render();
                    if (section != null) LoopProfiler.End(section);
                }
                finally
                {
                    cam.targetTexture = oldTarget;
                    cam.ResetAspect();  // the game never sets these cameras' aspect itself
                    cam.useOcclusionCulling = occlusion;
                    cam.farClipPlane = farClip;
                    t.localPosition = localPosition;
                }
            }
            if (!onHud) CopyToHud(target, hud);
            CheckpointMarkers.Draw(hud);  // over the HUD, so the composited path carries them too
        }

        // The 3D image into the screen-sized texture the HUD draws on. When the HUD is composited over
        // the full-resolution eye, its alpha is cleared so that only the HUD's own pixels cover the eye.
        private static void CopyToHud(RenderTexture target, RenderTexture hud)
        {
            Graphics.Blit(target, hud);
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
                                   (layout.Kind == FrameKind.EyeSwapchains ? "from the layer's eye swapchains" : "as in the goggles' frame") + $") to {path}.");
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
            FrameLayout wanted = FrameLayout.For(width, height, scalePercent, msaa, MaxImageSize(), chosen, Plugin.LayerSwapchains.Value,
                                                 chosen == Vector2Int.zero ? FrameLayout.Note.None : EyeSwapchainsUnavailable(),
                                                 chosen != Vector2Int.zero && HudCompositor.Ready);
            if (haveTargets && wanted.Equals(layout) && leftTarget.IsCreated() && leftEye.IsCreated() && (stereoFrame == null || stereoFrame.IsCreated()))
            {
                return;
            }
            ReleaseTargets();
            layout = wanted;
            CreateTargets();
            Plugin.Log.LogInfo($"{layout.Describe()} {QualitySettings.activeColorSpace} color space.");
        }

        private static void CreateTargets()
        {
            int msaa = layout.Msaa;
            leftTarget = Create(layout.RenderWidth, layout.RenderHeight, 24, msaa, RenderTextureReadWrite.Default, "Stereo3D left eye target");
            rightTarget = Create(layout.RenderWidth, layout.RenderHeight, 24, msaa, RenderTextureReadWrite.Default, "Stereo3D right eye target");
            leftHud = Create(layout.ScreenWidth, layout.ScreenHeight, 24, 1, RenderTextureReadWrite.Default, "Stereo3D left eye with HUD");
            rightHud = Create(layout.ScreenWidth, layout.ScreenHeight, 24, 1, RenderTextureReadWrite.Default, "Stereo3D right eye with HUD");
            leftEye = Create(layout.EyeWidth, layout.EyeHeight, 0, 1, RenderTextureReadWrite.sRGB, "Stereo3D left eye");
            rightEye = Create(layout.EyeWidth, layout.EyeHeight, 0, 1, RenderTextureReadWrite.sRGB, "Stereo3D right eye");
            leftEyePtr = leftEye.GetNativeTexturePtr();
            rightEyePtr = rightEye.GetNativeTexturePtr();
            if (layout.Kind != FrameKind.EyeSwapchains)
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

        private static RenderTexture Create(int width, int height, int depth, int msaa, RenderTextureReadWrite readWrite, string name)
        {
            var rt = new RenderTexture(width, height, depth, RenderTextureFormat.ARGB32, readWrite)
            {
                name = name,
                antiAliasing = msaa,
            };
            rt.Create();
            return rt;
        }

        public static void ReleaseTargets()
        {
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
