using System;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// The XR Resolution and XR Aspect settings: the size of each eye's image in the headset, and
    /// the game window that goes with it.
    ///
    /// While the goggles show the game, the window is set to one eye's size, so the HUD and the 2D
    /// menus lay out at the eye's size and aspect. If the window doesn't take a size larger than the
    /// display, it gets the largest size of the same aspect that fits, and the eyes still render at
    /// the full XR Resolution (StereoRenderer draws the window-sized HUD over them). The user's own
    /// size comes back when the goggles stop, when XR Resolution goes back to Monitor, and when the
    /// game quits; it is also kept in the config ([XR] RestoreResolution) until then, so a crash
    /// can't leave the game at the XR size: the next start puts it back.
    /// </summary>
    internal static class XrResolution
    {
        /// <summary>The XR Resolution choices (rows per eye); 0 is Monitor (today's squeezed frame).</summary>
        public static readonly int[] Heights = { 0, 480, 720, 1080, 1440, 2160 };
        public static readonly string[] Aspects = { "4:3", "16:9", "21:9" };

        private const int PendingFrames = 60;    // SetResolution applies at the end of a frame, or not at all
        private const float StoppedSeconds = 1f;  // goggles not Running this long: the user's size comes back

        private static string parsedAspect;
        private static float aspectRatio = 16f / 9f;

        private static bool managing;              // the window is ours; original* hold the user's size
        private static int originalWidth, originalHeight;
        private static FullScreenMode originalMode;
        private static Vector2Int appliedEye;      // the eye size the window was set for
        private static Vector2Int windowSize;      // the window size we treat as ours
        private static Vector2Int requested;       // the size of the pending request
        private static int pendingFrames;
        private static bool restoring;
        private static bool capped;                // the window refused a size larger than the display (remembered for the session)
        private static float lastRunning = -10f;
        private static int lastScreenWidth, lastScreenHeight;

        /// <summary>Each eye's size for a height and aspect ("W:H"): round(height × aspect) × height; zero for 0 (Monitor).</summary>
        public static Vector2Int EyeSize(int height, string aspect) =>
            height <= 0 ? Vector2Int.zero : new Vector2Int(Mathf.RoundToInt(height * Ratio(aspect)), height);

        /// <summary>The configured eye size, or zero for Monitor. Allocation-free: the aspect is parsed only when it changes.</summary>
        public static Vector2Int Eye
        {
            get
            {
                int height = Plugin.XrResolutionHeight.Value;
                if (height <= 0) return Vector2Int.zero;
                string aspect = Plugin.XrAspect.Value;
                if (!ReferenceEquals(aspect, parsedAspect))
                {
                    parsedAspect = aspect;
                    aspectRatio = Ratio(aspect);
                }
                return new Vector2Int(Mathf.RoundToInt(height * aspectRatio), height);
            }
        }

        private static float Ratio(string aspect)
        {
            string[] parts = (aspect ?? "").Split(':');
            if (parts.Length == 2 && float.TryParse(parts[0], out float w) && float.TryParse(parts[1], out float h) && w > 0f && h > 0f) return w / h;
            return 16f / 9f;
        }

        /// <summary>Menu label of a height: "Monitor" or "1280 x 720" at the current aspect.</summary>
        public static string Label(int height)
        {
            Vector2Int eye = EyeSize(height, Plugin.XrAspect.Value);
            return eye == Vector2Int.zero ? "Monitor" : $"{eye.x} x {eye.y}";
        }

        // ---- window management ----

        /// <summary>Call once per frame (Plugin.Update). Does nothing unless something changed.</summary>
        public static void Update()
        {
            ResetFovOnResize();
            if (pendingFrames > 0)
            {
                CheckPending();
                return;
            }

            Vector2Int eye = Eye;
            if (StereoRenderer.GogglesRunningNow) lastRunning = Time.unscaledTime;
            if (eye == Vector2Int.zero || Time.unscaledTime - lastRunning > StoppedSeconds)
            {
                if (managing) Restore(eye == Vector2Int.zero ? "XR Resolution is Monitor" : "the XR goggles stopped");
                return;
            }

            var screen = new Vector2Int(Screen.width, Screen.height);
            if (managing && eye == appliedEye && screen == windowSize) return;
            if (managing && eye == appliedEye && screen != new Vector2Int(originalWidth, originalHeight))
            {
                // Not our size and not the old one: the user picked a new size in the game's options.
                // It is what comes back afterwards.
                Plugin.Log.LogInfo($"XR Resolution: the game window was changed to {screen.x}x{screen.y}; that size comes back when the XR goggles stop.");
                RememberOriginal();
            }
            Apply(eye);
        }

        private static void Apply(Vector2Int eye)
        {
            if (!managing) RememberOriginal();
            Vector2Int size = WindowFor(eye);
            // Exclusive full screen would switch the monitor's mode; a borderless window just scales.
            FullScreenMode mode = originalMode == FullScreenMode.ExclusiveFullScreen ? FullScreenMode.FullScreenWindow : originalMode;
            appliedEye = eye;
            Request(size, mode);
            Plugin.Log.LogInfo($"XR Resolution {eye.x}x{eye.y} per eye: asking for a {size.x}x{size.y} game window ({mode})" +
                               (size != eye ? ", the largest of that aspect that fits the display (it refused a larger one earlier)." : "."));
        }

        // The eye's size, or, once the window has refused a size larger than the display, the
        // largest size of the eye's aspect that fits it.
        private static Vector2Int WindowFor(Vector2Int eye)
        {
            Vector2Int display = DisplaySize();
            if (!capped || display.x <= 0 || display.y <= 0 || (eye.x <= display.x && eye.y <= display.y)) return eye;
            float scale = Mathf.Min(display.x / (float)eye.x, display.y / (float)eye.y);
            return new Vector2Int(Mathf.Max(1, Mathf.FloorToInt(eye.x * scale)), Mathf.Max(1, Mathf.FloorToInt(eye.y * scale)));
        }

        // The monitor's own size. Not Screen.currentResolution: in a borderless full-screen window that
        // is the game window's current size, so a cap computed from it shrank the window a little more
        // at every XR Resolution or Aspect change (down to 32x18).
        private static Vector2Int DisplaySize()
        {
            Display main = Display.main;
            if (main != null && main.systemWidth > 0 && main.systemHeight > 0) return new Vector2Int(main.systemWidth, main.systemHeight);
            Resolution current = Screen.currentResolution;
            return new Vector2Int(current.width, current.height);
        }

        private static void RememberOriginal()
        {
            originalWidth = Screen.width;
            originalHeight = Screen.height;
            originalMode = Screen.fullScreenMode;
            managing = true;
            Plugin.RestoreResolution.Value = $"{originalWidth}x{originalHeight}:{originalMode}";
        }

        private static void Request(Vector2Int size, FullScreenMode mode)
        {
            requested = size;
            pendingFrames = PendingFrames;
            Screen.SetResolution(size.x, size.y, mode);
        }

        private static void CheckPending()
        {
            var screen = new Vector2Int(Screen.width, Screen.height);
            if (screen == requested)
            {
                pendingFrames = 0;
                Settle(screen);
                Plugin.Log.LogInfo($"XR Resolution: the game window is now {screen.x}x{screen.y}.");
                return;
            }
            if (--pendingFrames > 0) return;

            if (restoring)
            {
                restoring = false;
                Plugin.Log.LogWarning($"XR Resolution: the game window stayed at {screen.x}x{screen.y} instead of going back to {requested.x}x{requested.y}; set it in the game's options.");
                return;
            }
            Vector2Int display = DisplaySize();
            if (!capped && (requested.x > display.x || requested.y > display.y))
            {
                capped = true;
                Plugin.Log.LogWarning($"XR Resolution: the game window didn't take {requested.x}x{requested.y}, larger than the display ({display.x}x{display.y}); " +
                                      "using the largest window of that aspect that fits. The eyes still render at the full XR Resolution, with the HUD drawn at the window's size.");
                Apply(appliedEye);
                return;
            }
            Settle(screen);
            bool aspectDiffers = Mathf.Abs(screen.x / (float)screen.y - appliedEye.x / (float)appliedEye.y) > 0.01f;
            Plugin.Log.LogWarning($"XR Resolution: the game window stayed at {screen.x}x{screen.y} instead of {requested.x}x{requested.y}; the eyes still render at {appliedEye.x}x{appliedEye.y}" +
                                  (aspectDiffers ? ", but the HUD and the field of view follow the window's different aspect." : ", with the HUD drawn at the window's size."));
        }

        private static void Settle(Vector2Int screen)
        {
            if (restoring)
            {
                restoring = false;
                return;
            }
            windowSize = screen;
        }

        private static void Restore(string reason)
        {
            managing = false;
            appliedEye = windowSize = Vector2Int.zero;
            restoring = true;
            Request(new Vector2Int(originalWidth, originalHeight), originalMode);
            Plugin.RestoreResolution.Value = "";
            Plugin.Log.LogInfo($"XR Resolution: {reason}; putting the game window back to {originalWidth}x{originalHeight} ({originalMode}).");
        }

        /// <summary>
        /// At quit: asks for the user's size back. Unity may save the window size before the request
        /// applies, so RestoreResolution stays set and the next start puts it back if needed.
        /// </summary>
        public static void RestoreForExit()
        {
            if (!managing) return;
            managing = false;
            Screen.SetResolution(originalWidth, originalHeight, originalMode);
            Plugin.Log.LogInfo($"XR Resolution: the game is closing; asked for the game window's {originalWidth}x{originalHeight} ({originalMode}) back.");
        }

        /// <summary>At start-up: the game closed (or crashed) at the XR size last time; put the user's size back.</summary>
        public static void RecoverAtStartup()
        {
            string saved = Plugin.RestoreResolution.Value;
            if (string.IsNullOrEmpty(saved)) return;
            Plugin.RestoreResolution.Value = "";
            if (!TryParseWindow(saved, out int width, out int height, out FullScreenMode mode))
            {
                Plugin.Log.LogWarning($"XR Resolution: ignoring RestoreResolution = '{saved}' (expected WxH:Mode).");
                return;
            }
            if (Screen.width == width && Screen.height == height && Screen.fullScreenMode == mode) return;
            Screen.SetResolution(width, height, mode);
            Plugin.Log.LogInfo($"XR Resolution: the game last closed with the XR window size ({Screen.width}x{Screen.height}); putting back {width}x{height} ({mode}).");
        }

        private static bool TryParseWindow(string text, out int width, out int height, out FullScreenMode mode)
        {
            width = height = 0;
            mode = FullScreenMode.FullScreenWindow;
            string[] sizeAndMode = text.Split(':');
            if (sizeAndMode.Length != 2) return false;
            string[] size = sizeAndMode[0].Split('x');
            return size.Length == 2 && int.TryParse(size[0], out width) && int.TryParse(size[1], out height) && width > 0 && height > 0 &&
                   Enum.TryParse(sizeAndMode[1], out mode) && Enum.IsDefined(typeof(FullScreenMode), mode);
        }

        // ---- field of view ----

        // The game derives each camera's vertical field of view from its horizontal FOV setting and
        // the window's aspect, but only when it sets the FOV itself. On the first frame the window has
        // a size we caused, recompute it, and store it as the camera's saved FOV too: several game
        // modes (e.g. a freeze-frame finish) put the saved value back, which would still be the old aspect's.
        private static void ResetFovOnResize()
        {
            if (Screen.width == lastScreenWidth && Screen.height == lastScreenHeight) return;
            lastScreenWidth = Screen.width;
            lastScreenHeight = Screen.height;
            if (!managing && pendingFrames == 0) return;
            int count = 0;
            foreach (TwinCamera twin in UnityEngine.Object.FindObjectsOfType<TwinCamera>())
            {
                if (twin.PrimaryCam == null || (twin.Fisheye != null && twin.Fisheye.enabled)) continue;
                twin.ResetFOV();
                twin.FieldOfView = twin.PrimaryCam.fieldOfView;
                count++;
            }
            Plugin.Log.LogInfo($"XR Resolution: game window {Screen.width}x{Screen.height}: field of view recomputed for {count} camera(s) (the horizontal FOV setting is kept).");
        }
    }
}
