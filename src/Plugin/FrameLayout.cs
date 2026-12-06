using System;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>How eye images reach the headset when an XR Resolution is set ([XR] LayerSwapchains).</summary>
    internal enum LayerSwapchainMode
    {
        /// <summary>Side by side through the game plugin's swapchain; the layer's eye swapchains only for pairs too wide for it.</summary>
        Auto,
        /// <summary>Always the layer's eye swapchains (Direct3D 11): no swapchain change when menus switch to 2D.</summary>
        Always,
        /// <summary>Never; pairs too wide for the game plugin are shrunk (and the log says so).</summary>
        Never,
    }

    /// <summary>
    /// The sizes of everything in a stereo frame and the path it takes to the headset.
    ///
    /// With XR Resolution = Monitor (no eye size), today's layout: a frame the size of the game
    /// window, each eye squeezed into half of it. With an eye size W×H, each eye's image is W×H:
    /// either both side by side in a 2W×H frame for the game plugin's swapchain, or, when that is
    /// wider than the goggles allow (or LayerSwapchains = Always), one OpenXR layer swapchain per
    /// eye. The HUD always renders at the game window's size (the size it lays out at); when the
    /// window isn't one eye's size, it is drawn over the full-resolution eye image instead.
    /// Immersive frames are laid out like an eye size W×H (from the render scale; the eyes render
    /// at exactly that size), and the HUD is always drawn over the eye, on its panel.
    ///
    /// Computed every eye-pass frame from plain numbers (no allocation); the targets are rebuilt
    /// when it changes.
    /// </summary>
    internal readonly struct FrameLayout : IEquatable<FrameLayout>
    {
        /// <summary>Why the eyes are smaller than the XR Resolution, or why the eye swapchains aren't used.</summary>
        public enum Note { None, EyeSwapchainsOff, NotDirect3D11, LayerNotReady, LayerFailed, RuntimeLimit }

        public readonly FrameKind Kind;
        public readonly int ScreenWidth, ScreenHeight;  // the game window: the HUD lays out at this size
        public readonly int ChosenWidth, ChosenHeight;  // per eye, from XR Resolution (0 = Monitor)
        public readonly int EyeWidth, EyeHeight;        // each eye's image in the headset
        public readonly int FrameWidth, FrameHeight;    // the image the game plugin gets
        public readonly int RenderWidth, RenderHeight;  // the eye camera targets
        public readonly int ScalePercent, Msaa;
        public readonly int MaxWidth, MaxHeight;        // largest image the goggles accept (0 = unknown)
        public readonly bool HudCompositorAvailable;
        public readonly Note Why;

        private FrameLayout(FrameKind kind, int screenWidth, int screenHeight, Vector2Int chosen, Vector2Int eye, Vector2Int frame,
                            int scalePercent, int msaa, Vector2Int max, bool hudCompositor, Note why, float renderHeightFactor)
        {
            Kind = kind;
            ScreenWidth = screenWidth;
            ScreenHeight = screenHeight;
            ChosenWidth = chosen.x;
            ChosenHeight = chosen.y;
            EyeWidth = eye.x;
            EyeHeight = eye.y;
            FrameWidth = frame.x;
            FrameHeight = frame.y;
            RenderWidth = Mathf.Max(1, Mathf.RoundToInt(eye.x * scalePercent / 100f));
            RenderHeight = Mathf.Max(1, Mathf.RoundToInt(eye.y * renderHeightFactor * scalePercent / 100f));
            ScalePercent = scalePercent;
            Msaa = msaa;
            MaxWidth = max.x;
            MaxHeight = max.y;
            HudCompositorAvailable = hudCompositor;
            Why = why;
        }

        /// <summary>Each eye rendered with the headset's own view for it (immersive mode).</summary>
        public bool Immersive => Kind == FrameKind.Immersive || Kind == FrameKind.ImmersiveEyeSwapchains;

        /// <summary>The eyes go to the OpenXR layer's own swapchains, not side by side to the game plugin.</summary>
        public bool UsesEyeSwapchains => Kind == FrameKind.EyeSwapchains || Kind == FrameKind.ImmersiveEyeSwapchains;

        /// <summary>The window isn't one eye's size, so the HUD (window-sized) and the eye image differ.</summary>
        public bool HudSizeDiffers => Kind != FrameKind.Stereo && (ScreenWidth != EyeWidth || ScreenHeight != EyeHeight);

        /// <summary>
        /// The HUD is drawn over the full-resolution eye image (HudCompositor) instead of the eye being
        /// scaled from it; in immersive mode always, onto its panel.
        /// </summary>
        public bool CompositeHud => Immersive || (HudSizeDiffers && HudCompositorAvailable);

        private bool Reduced => Kind != FrameKind.Stereo && (EyeWidth != ChosenWidth || EyeHeight != ChosenHeight);

        /// <param name="chosen">Per-eye size from XR Resolution, or zero for Monitor.</param>
        /// <param name="eyeSwapchainsUnavailable">Why the layer's eye swapchains can't be used now, or None.</param>
        public static FrameLayout For(int screenWidth, int screenHeight, int scalePercent, int msaa, Vector2Int max, Vector2Int chosen,
                                      LayerSwapchainMode mode, Note eyeSwapchainsUnavailable, bool hudCompositor)
        {
            if (chosen == Vector2Int.zero) return Squeezed(screenWidth, screenHeight, scalePercent, msaa, max, hudCompositor);
            return FullEyes(false, screenWidth, screenHeight, scalePercent, msaa, max, chosen, mode, eyeSwapchainsUnavailable, hudCompositor);
        }

        /// <summary>
        /// Immersive: each eye is eye (render scale × recommended size) and renders at exactly that
        /// size (EyeResolution doesn't apply); the path to the headset is chosen as for an XR
        /// Resolution. Only used with HUD compositing available.
        /// </summary>
        public static FrameLayout ForImmersive(int screenWidth, int screenHeight, int msaa, Vector2Int max, Vector2Int eye,
                                               LayerSwapchainMode mode, Note eyeSwapchainsUnavailable)
        {
            return FullEyes(true, screenWidth, screenHeight, 100, msaa, max, eye, mode, eyeSwapchainsUnavailable, true);
        }

        private static FrameLayout FullEyes(bool immersive, int screenWidth, int screenHeight, int scalePercent, int msaa, Vector2Int max,
                                            Vector2Int chosen, LayerSwapchainMode mode, Note eyeSwapchainsUnavailable, bool hudCompositor)
        {
            bool pairFits = Fits(2 * chosen.x, chosen.y, max);
            bool wantEyeSwapchains = mode == LayerSwapchainMode.Always || (mode == LayerSwapchainMode.Auto && !pairFits);
            bool eyeSwapchains = wantEyeSwapchains && eyeSwapchainsUnavailable == Note.None;
            Note why = Note.None;
            if (mode == LayerSwapchainMode.Never && !pairFits) why = Note.EyeSwapchainsOff;
            else if (wantEyeSwapchains && !eyeSwapchains) why = eyeSwapchainsUnavailable;

            Vector2Int eye = chosen;
            if (eyeSwapchains && !Fits(eye.x, eye.y, max))
            {
                eye = Shrunk(eye, max.x, max.y);
                why = Note.RuntimeLimit;
            }
            else if (!eyeSwapchains && !pairFits)
            {
                eye = Shrunk(eye, max.x / 2, max.y);
            }
            // With eye swapchains the game plugin gets the left eye: if the layer can't show the eye
            // swapchains for a frame, the headset still shows that eye at the right shape.
            FrameKind kind = immersive ? (eyeSwapchains ? FrameKind.ImmersiveEyeSwapchains : FrameKind.Immersive)
                                       : (eyeSwapchains ? FrameKind.EyeSwapchains : FrameKind.StereoWide);
            Vector2Int frame = eyeSwapchains ? eye : new Vector2Int(2 * eye.x, eye.y);
            return new FrameLayout(kind, screenWidth, screenHeight, chosen, eye, frame, scalePercent, msaa, max, hudCompositor, why, 1f);
        }

        // The frame is the game window, scaled down only if it exceeds the largest image the goggles
        // accept. Each eye's half is stretched to the full screen width in the headset, so at 100% an
        // eye renders with square pixels at that horizontal resolution: half the frame width and half
        // its height. Rendering the full frame height would only add vertical detail the headset
        // can't show at this screen size.
        private static FrameLayout Squeezed(int screenWidth, int screenHeight, int scalePercent, int msaa, Vector2Int max, bool hudCompositor)
        {
            float scale = 1f;
            if (max.x > 0 && max.y > 0) scale = Mathf.Min(1f, Mathf.Min(max.x / (float)screenWidth, max.y / (float)screenHeight));
            var frame = new Vector2Int(Mathf.Max(2, Mathf.FloorToInt(screenWidth * scale)), Mathf.Max(1, Mathf.FloorToInt(screenHeight * scale)));
            var eye = new Vector2Int(frame.x / 2, frame.y);
            return new FrameLayout(FrameKind.Stereo, screenWidth, screenHeight, Vector2Int.zero, eye, frame, scalePercent, msaa, max, hudCompositor, Note.None, 0.5f);
        }

        private static bool Fits(int width, int height, Vector2Int max) => (max.x <= 0 || width <= max.x) && (max.y <= 0 || height <= max.y);

        // The largest size of the same aspect within maxWidth x maxHeight.
        private static Vector2Int Shrunk(Vector2Int size, int maxWidth, int maxHeight)
        {
            float scale = Mathf.Min(maxWidth / (float)size.x, maxHeight / (float)size.y);
            return new Vector2Int(Mathf.Max(1, Mathf.FloorToInt(size.x * scale)), Mathf.Max(1, Mathf.FloorToInt(size.y * scale)));
        }

        public bool Equals(FrameLayout o) =>
            Kind == o.Kind && ScreenWidth == o.ScreenWidth && ScreenHeight == o.ScreenHeight && ChosenWidth == o.ChosenWidth &&
            ChosenHeight == o.ChosenHeight && EyeWidth == o.EyeWidth && EyeHeight == o.EyeHeight && FrameWidth == o.FrameWidth &&
            FrameHeight == o.FrameHeight && ScalePercent == o.ScalePercent && Msaa == o.Msaa && MaxWidth == o.MaxWidth &&
            MaxHeight == o.MaxHeight && HudCompositorAvailable == o.HudCompositorAvailable && Why == o.Why;

        public override bool Equals(object obj) => obj is FrameLayout o && Equals(o);

        public override int GetHashCode() => (EyeWidth * 31 + EyeHeight) * 31 + ScreenWidth;

        /// <summary>The "XR frame" log line: the path in use and the actual size of each eye.</summary>
        public string Describe()
        {
            string render = Immersive ? $"eyes render at {RenderWidth}x{RenderHeight} (MSAA {Msaa})"
                                      : $"eyes render at {RenderWidth}x{RenderHeight} ({ScalePercent}%, MSAA {Msaa})";
            string max = MaxWidth > 0 ? $"{MaxWidth}x{MaxHeight}" : "unknown";
            if (Kind == FrameKind.Stereo)
            {
                return $"XR frame: XR Resolution = Monitor: {EyeWidth}x{EyeHeight} per eye, squeezed side by side into a {FrameWidth}x{FrameHeight} frame " +
                       $"(game window {ScreenWidth}x{ScreenHeight}, goggles max {max}) for the game's swapchain; {render}.";
            }
            string source = Immersive ? "render scale" : "XR Resolution";
            string size = Reduced
                ? $"{EyeWidth}x{EyeHeight} per eye, REDUCED from the {source}'s {ChosenWidth}x{ChosenHeight} because {ReductionReason()}"
                : $"{EyeWidth}x{EyeHeight} per eye (full {source})";
            if (Immersive) size = "immersive (each eye rendered with the headset's own view of it), " + size;
            string path = UsesEyeSwapchains
                ? $"path: the OpenXR layer's own swapchain per eye ({EyeWidth}x{EyeHeight} each; the game's swapchain gets the left eye)"
                : $"path: side by side in a {FrameWidth}x{FrameHeight} frame through the game's swapchain (goggles max {max})";
            if (!Reduced && Why != Note.None) path += $"; eye swapchains not used: {Reason(Why)}";
            return $"XR frame: {size}; {path}; {render}; {WindowText()}.";
        }

        /// <summary>Short form for the "Stereo 3D on" line.</summary>
        public string Summary()
        {
            if (Kind == FrameKind.Stereo)
                return $"eyes render at {RenderWidth}x{RenderHeight}, packed {EyeWidth}x{EyeHeight} per eye into a {FrameWidth}x{FrameHeight} frame";
            string path = UsesEyeSwapchains ? "in the OpenXR layer's eye swapchains" : $"side by side in a {FrameWidth}x{FrameHeight} frame";
            if (Immersive) return $"immersive, eyes render at {RenderWidth}x{RenderHeight} with the headset's own views, {path}";
            return $"eyes render at {RenderWidth}x{RenderHeight}, full {EyeWidth}x{EyeHeight} per eye {path}";
        }

        private string WindowText()
        {
            string window = $"game window {ScreenWidth}x{ScreenHeight}";
            if (Immersive) return window + ": the HUD is drawn at that size and onto a panel in each eye";
            if (!HudSizeDiffers) return window + " = one eye (HUD and menus at the eye's size)";
            if (CompositeHud) return window + ": the HUD is drawn at that size and scaled over each full-resolution eye";
            return window + ": HUD compositing is unavailable (built-in shader missing), so each eye is scaled from the window-sized image, with less detail";
        }

        private string ReductionReason()
        {
            if (Why == Note.RuntimeLimit) return $"one eye is larger than the headset's largest image ({MaxWidth}x{MaxHeight})";
            return $"the side-by-side pair ({2 * ChosenWidth}x{ChosenHeight}) is larger than the goggles' largest image ({MaxWidth}x{MaxHeight}) and {Reason(Why)}";
        }

        private static string Reason(Note why)
        {
            switch (why)
            {
                case Note.EyeSwapchainsOff: return "[XR] LayerSwapchains = Never";
                case Note.NotDirect3D11: return "the OpenXR layer's eye swapchains need Direct3D 11";
                case Note.LayerNotReady: return "the OpenXR layer's eye swapchains aren't available (no OpenXR session through the layer)";
                case Note.LayerFailed: return "the OpenXR layer's eye swapchains failed (see the OpenXR layer status line)";
                default: return "of the headset's image size limit";
            }
        }
    }
}
