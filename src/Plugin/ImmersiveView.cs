using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>How stereo 3D is shown in the headset ([XR] Mode).</summary>
    internal enum XrMode
    {
        /// <summary>A virtual screen at the game's screen size and distance.</summary>
        Screen,
        /// <summary>The whole view: each eye rendered with the headset's own view for that eye.</summary>
        Immersive,
    }

    /// <summary>
    /// The headset's own eye views for immersive mode, and what the eye renders do with them.
    ///
    /// The OpenXR layer locates the eyes in the game quad's space, the head's view space
    /// (LS3D_GetEyeViews): each eye's position relative to the head and its field of view, which
    /// is off-centre (wider towards the temple than towards the nose). Each eye camera is moved to
    /// that eye's position (scaled by 3D Effect Strength: 100% = your real eye distance, so the
    /// world looks life-size) and renders with exactly that field of view, so the layer can show
    /// the two images as a projection layer with the same views: the image fills the headset's
    /// view, head-locked like real FPV goggles. The eyes' render size is a percentage ([XR]
    /// ImmersiveRenderScale) of the runtime's recommended eye image size
    /// (LS3D_GetRecommendedEyeSize), in both directions.
    ///
    /// The HUD can't be drawn at the eye's size (its canvases lay out at the game window's size),
    /// so it renders at the window's size as in screen mode, and is drawn into each eye on a panel
    /// ImmersiveHudSize degrees across (diagonal), ImmersiveHudDistance metres ahead of the head:
    /// HudCorners gives where that panel's corners are in each eye's image.
    ///
    /// Everything here is plain arithmetic on cached arrays: no allocation per frame.
    /// </summary>
    internal static class ImmersiveView
    {
        private const float PollSeconds = 0.5f;

        // As LayerBridge.GetEyeViews fills them: per eye XrFovf (4 floats) and XrPosef (7 floats).
        private static readonly float[] fov = new float[8], pose = new float[14];
        private static readonly float[] loggedFov = new float[8], loggedPose = new float[14];
        private static bool viewsLogged;

        // Per eye, in Unity's camera axes (x right, y up, z ahead): the eye's position relative to
        // the head and its rotation, and the tangents of its field of view's four edges (left and
        // down negative).
        private static readonly Vector3[] eyePosition = new Vector3[2];
        private static readonly Quaternion[] eyeRotation = new Quaternion[2];
        private static readonly float[] tanLeft = new float[2], tanRight = new float[2], tanUp = new float[2], tanDown = new float[2];

        // Per eye: the HUD panel's corners in the eye's image (0..1, v up from the bottom): bottom
        // left, top left, top right, bottom right.
        private static readonly Vector2[][] hudCorners = { new Vector2[4], new Vector2[4] };

        private static int recommendedWidth, recommendedHeight;
        private static float nextPoll;

        public const string NoViews = "the OpenXR layer has no eye views yet (the headset hasn't shown a frame this session)";
        public const string NoRecommendedSize = "the OpenXR runtime reported no recommended eye image size";
        public const string NoHudCompositing = "HUD compositing is unavailable (a built-in shader is missing)";

        /// <summary>Whether the user chose immersive mode (it is drawn only while Unavailable() is null).</summary>
        public static bool Wanted => Plugin.Mode.Value == XrMode.Immersive;

        /// <summary>The runtime's recommended eye image size, zero while unknown (as of the last poll or refresh).</summary>
        public static Vector2Int RecommendedSize => new Vector2Int(recommendedWidth, recommendedHeight);

        /// <summary>Each eye's render size: ImmersiveRenderScale percent of the recommended size, in both directions.</summary>
        public static Vector2Int EyeSize => EyeSizeAt(Plugin.ImmersiveRenderScale.Value);

        /// <summary>The eye size at a render scale (percent), zero while the recommended size is unknown.</summary>
        public static Vector2Int EyeSizeAt(int scalePercent)
        {
            if (recommendedWidth <= 0 || recommendedHeight <= 0) return Vector2Int.zero;
            return new Vector2Int(Mathf.Max(16, Mathf.RoundToInt(recommendedWidth * scalePercent / 100f)),
                                  Mathf.Max(16, Mathf.RoundToInt(recommendedHeight * scalePercent / 100f)));
        }

        /// <summary>
        /// Call once per frame (Plugin.Update): every half second, reads the recommended size, which
        /// the menu's Render Scale label shows also while stereo isn't drawn; a change is logged.
        /// </summary>
        public static void Poll()
        {
            if (Time.unscaledTime < nextPoll) return;
            nextPoll = Time.unscaledTime + PollSeconds;
            ReadRecommendedSize();
        }

        private static void ReadRecommendedSize()
        {
            LayerBridge.GetRecommendedEyeSize(out int width, out int height);
            if (width == recommendedWidth && height == recommendedHeight) return;
            recommendedWidth = width;
            recommendedHeight = height;
            if (width > 0)
            {
                Vector2Int eye = EyeSize;
                Plugin.Log.LogInfo($"Immersive: the headset's recommended eye image is {width}x{height} (SteamVR's resolution setting included); " +
                                   $"Render Scale {Plugin.ImmersiveRenderScale.Value}% renders {eye.x}x{eye.y} per eye ({eye.x * eye.y / 1e6f:0.0} Mpx).");
            }
            XrMenuToggle.Sync();  // the Render Scale label shows the size
        }

        /// <summary>
        /// Call before each immersive eye pass: reads the layer's eye views and the recommended size
        /// (cheap native calls, no allocation). Returns why immersive mode can't be drawn now, or null.
        /// </summary>
        public static string Unavailable()
        {
            if (!LayerBridge.GetEyeViews(fov, pose)) return NoViews;
            ReadRecommendedSize();
            if (recommendedWidth <= 0) return NoRecommendedSize;
            if (!HudCompositor.Ready) return NoHudCompositing;
            for (int eye = 0; eye < 2; eye++) ConvertView(eye);
            if (ViewsChanged()) LogViews();
            return null;
        }

        // OpenXR's view space is right-handed with -z ahead; Unity's camera space is left-handed with
        // +z ahead: positions flip z, rotations flip the x and y parts. Field of view tangents keep
        // their meaning (x right, y up).
        private static void ConvertView(int eye)
        {
            int f = eye * 4, p = eye * 7;
            tanLeft[eye] = Mathf.Tan(fov[f]);
            tanRight[eye] = Mathf.Tan(fov[f + 1]);
            tanUp[eye] = Mathf.Tan(fov[f + 2]);
            tanDown[eye] = Mathf.Tan(fov[f + 3]);
            var q = new Quaternion(-pose[p], -pose[p + 1], pose[p + 2], pose[p + 3]);
            float length = Mathf.Sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            eyeRotation[eye] = length < 1e-6f ? Quaternion.identity : new Quaternion(q.x / length, q.y / length, q.z / length, q.w / length);
            eyePosition[eye] = new Vector3(pose[p + 4], pose[p + 5], -pose[p + 6]);
        }

        // ---- eye cameras ----

        /// <summary>
        /// Moves and turns a 3D camera to the eye (its transform must be the head's) and gives it the
        /// eye's off-centre field of view. The caller restores localPosition, localRotation,
        /// fieldOfView, aspect (ResetAspect) and the projection (ResetProjectionMatrix) after the render.
        /// </summary>
        public static void Apply(Camera cam, int eye)
        {
            Transform t = cam.transform;
            t.position += t.rotation * (eyePosition[eye] * (Plugin.ImmersiveEffectStrength.Value / 100f));
            t.rotation *= eyeRotation[eye];
            if (cam.orthographic) return;
            // Shadow cascades and LOD use the camera's own field of view and aspect: the smallest
            // centred frustum that holds the eye's, so nothing at the image's edges loses its shadow.
            float up = Mathf.Max(tanUp[eye], -tanDown[eye]), side = Mathf.Max(tanRight[eye], -tanLeft[eye]);
            cam.fieldOfView = 2f * Mathf.Atan(up) * Mathf.Rad2Deg;
            cam.aspect = side / up;
            float near = cam.nearClipPlane;
            cam.projectionMatrix = Matrix4x4.Frustum(near * tanLeft[eye], near * tanRight[eye], near * tanDown[eye], near * tanUp[eye],
                                                     near, cam.farClipPlane);
        }

        // ---- HUD panel ----

        /// <summary>
        /// Where the HUD panel (the game window's aspect, ImmersiveHudSize degrees diagonal, at
        /// ImmersiveHudDistance metres straight ahead of the head) appears in each eye's image. Uses
        /// the real eye positions, as the headset shows the images: the HUD looks that far away
        /// whatever the 3D Effect Strength.
        /// </summary>
        public static void UpdateHud(float windowAspect)
        {
            float distance = Plugin.ImmersiveHudDistance.Value;
            float diagonal = 2f * distance * Mathf.Tan(Plugin.ImmersiveHudSize.Value * 0.5f * Mathf.Deg2Rad);
            float halfHeight = 0.5f * diagonal / Mathf.Sqrt(windowAspect * windowAspect + 1f);
            float halfWidth = windowAspect * halfHeight;
            for (int eye = 0; eye < 2; eye++)
            {
                Vector2[] corners = hudCorners[eye];
                corners[0] = InEyeImage(eye, new Vector3(-halfWidth, -halfHeight, distance));
                corners[1] = InEyeImage(eye, new Vector3(-halfWidth, halfHeight, distance));
                corners[2] = InEyeImage(eye, new Vector3(halfWidth, halfHeight, distance));
                corners[3] = InEyeImage(eye, new Vector3(halfWidth, -halfHeight, distance));
            }
        }

        // A point in the head's space (Unity axes) as a position in the eye's image (0..1, v up).
        private static Vector2 InEyeImage(int eye, Vector3 point)
        {
            Vector3 p = Quaternion.Inverse(eyeRotation[eye]) * (point - eyePosition[eye]);
            float depth = Mathf.Max(p.z, 0.01f);  // the panel is always ahead (at least 0.5 m)
            float x = p.x / depth, y = p.y / depth;
            return new Vector2((x - tanLeft[eye]) / (tanRight[eye] - tanLeft[eye]), (y - tanDown[eye]) / (tanUp[eye] - tanDown[eye]));
        }

        /// <summary>The HUD panel's corners in the eye's image: bottom left, top left, top right, bottom right (0..1, v up).</summary>
        public static Vector2[] HudCorners(int eye) => hudCorners[eye];

        /// <summary>The smallest rectangle of the eye's image (0..1, v up) that holds the HUD panel.</summary>
        public static Rect HudBounds(int eye)
        {
            Vector2[] c = hudCorners[eye];
            float xMin = Mathf.Clamp01(Mathf.Min(Mathf.Min(c[0].x, c[1].x), Mathf.Min(c[2].x, c[3].x)));
            float xMax = Mathf.Clamp01(Mathf.Max(Mathf.Max(c[0].x, c[1].x), Mathf.Max(c[2].x, c[3].x)));
            float yMin = Mathf.Clamp01(Mathf.Min(Mathf.Min(c[0].y, c[1].y), Mathf.Min(c[2].y, c[3].y)));
            float yMax = Mathf.Clamp01(Mathf.Max(Mathf.Max(c[0].y, c[1].y), Mathf.Max(c[2].y, c[3].y)));
            return Rect.MinMaxRect(xMin, yMin, Mathf.Max(xMax, xMin + 1e-4f), Mathf.Max(yMax, yMin + 1e-4f));
        }

        /// <summary>Eye image pixels per game window pixel on the HUD panel (its top edge), for an eye image eyeWidth wide.</summary>
        public static float HudPixelScale(int eye, int eyeWidth, int windowWidth)
        {
            Vector2[] c = hudCorners[eye];
            return windowWidth > 0 ? (c[2].x - c[1].x) * eyeWidth / windowWidth : 1f;
        }

        // ---- log ----

        // Ignores jitter in the reported positions, so a steady headset logs its views once.
        private static bool ViewsChanged()
        {
            bool changed = !viewsLogged;
            for (int i = 0; !changed && i < fov.Length; i++) changed = Mathf.Abs(fov[i] - loggedFov[i]) > 1e-3f;
            for (int i = 0; !changed && i < pose.Length; i++) changed = Mathf.Abs(pose[i] - loggedPose[i]) > (i % 7 < 4 ? 1e-3f : 5e-4f);
            return changed;
        }

        private static void LogViews()
        {
            System.Array.Copy(fov, loggedFov, fov.Length);
            System.Array.Copy(pose, loggedPose, pose.Length);
            viewsLogged = true;
            float ipd = Vector3.Distance(eyePosition[0], eyePosition[1]);
            Plugin.Log.LogInfo($"Immersive: eye views from the headset: left {Fov(0)}, right {Fov(1)}; eye distance {ipd * 1000f:0.0} mm " +
                               $"(the eye cameras are {ipd * Plugin.ImmersiveEffectStrength.Value / 100f * 1000f:0.0} mm apart at {Plugin.ImmersiveEffectStrength.Value:0}% effect).");
        }

        private static string Fov(int eye)
        {
            int i = eye * 4;
            return $"L {fov[i] * Mathf.Rad2Deg:0.0}° R {fov[i + 1] * Mathf.Rad2Deg:0.0}° U {fov[i + 2] * Mathf.Rad2Deg:0.0}° D {fov[i + 3] * Mathf.Rad2Deg:0.0}°";
        }

        /// <summary>For the "XR frame" log line: the render scale, recommended size and HUD panel.</summary>
        public static string Describe() =>
            $"Immersive: Render Scale {Plugin.ImmersiveRenderScale.Value}% of the recommended {recommendedWidth}x{recommendedHeight} per eye; " +
            $"eye views left {Fov(0)}, right {Fov(1)}; HUD panel {Plugin.ImmersiveHudSize.Value:0}° at {Plugin.ImmersiveHudDistance.Value:0.0} m.";
    }
}
