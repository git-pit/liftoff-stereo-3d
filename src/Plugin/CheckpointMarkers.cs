using System;
using System.Collections.Generic;
using HarmonyLib;
using UnityEngine;
using UnityEngine.UI;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Draws the game's checkpoint markers at their gates' depth in stereo. The game draws each
    /// marker as a HUD image at the gate's screen position; the HUD stays at the virtual screen's
    /// depth in both eyes, so the marker floats in front of the gate it points at. While stereo is
    /// drawn the game's marker images are hidden (the game keeps placing them, so nothing about its
    /// HUD is rebuilt), and the same sprites are drawn into each eye's HUD texture, shifted by that
    /// eye's disparity for the gate. Off-screen arrows at the screen's edge stay at HUD depth.
    ///
    /// Per frame: Collect once before the eyes; then for each eye CaptureEye (with the camera the
    /// game projects markers with, as moved for that eye) followed by Draw into that eye's HUD
    /// texture. Not tied to the virtual-screen renderer: any per-eye camera works.
    ///
    /// In immersive mode the HUD is only a panel in the middle of each eye's view, while the gates
    /// can be anywhere in it: there DrawInEye first draws the on-screen markers straight into the
    /// eye's 3D image, where the eye camera sees the gate (at the HUD panel's scale), and Draw then
    /// adds only the edge arrows to the HUD, at the panel's edges.
    /// </summary>
    internal static class CheckpointMarkers
    {
        // What a hidden marker image needs to be drawn like the game would.
        private sealed class Parts
        {
            public Image Image;
            public CanvasGroup[] Groups;  // nearest first
        }

        private struct Marker
        {
            public Texture Texture;
            public Vector2 BottomLeft, TopLeft, TopRight, BottomRight;  // screen pixels, sprite padding applied
            public Vector4 Uv;                                         // min xy, max zw
            public Color Color;
            public bool AtDepth;                                       // on screen: shifted to the gate's depth
            public Vector3 Target;                                     // the gate's marker point, world space
        }

        private const float SearchInterval = 1f;

        private static readonly AccessTools.FieldRef<CheckpointTrackerManager, Dictionary<RaceCheckpoint, CheckpointTracker>> trackersOf = BindTrackers();
        private static readonly Dictionary<CheckpointTracker, Parts> hidden = new Dictionary<CheckpointTracker, Parts>();
        private static readonly Vector3[] corners = new Vector3[4];
        private static Marker[] markers = new Marker[16];
        private static int count, atDepthCount;
        private static CheckpointTrackerManager manager;
        private static TwinCamera twin;
        private static float nextSearch;
        private static Material material;
        private static bool failed, loggedFisheye;
        private static string logContext;

        private static bool eyeCaptured, drawnInEye;
        private static Matrix4x4 eyeView, eyeProjection;
        private static float eyeOffset;

        /// <summary>The camera the game places markers with; CaptureEye wants it as moved for the eye.</summary>
        public static Camera ReferenceCamera => twin != null ? twin.PrimaryCam : null;

        private static AccessTools.FieldRef<CheckpointTrackerManager, Dictionary<RaceCheckpoint, CheckpointTracker>> BindTrackers()
        {
            try
            {
                return AccessTools.FieldRefAccess<CheckpointTrackerManager, Dictionary<RaceCheckpoint, CheckpointTracker>>("checkpointsToTrackers");
            }
            catch (Exception e)
            {
                Plugin.Log.LogWarning("Checkpoint markers stay at HUD depth (game update?): " + e.Message);
                return null;
            }
        }

        /// <summary>
        /// Call once per stereo frame, before the eyes: hides the game's marker images and reads where
        /// they are. immersive: the frame is drawn immersive (the eye renders switch the fisheye off).
        /// </summary>
        public static void Collect(bool immersive)
        {
            count = atDepthCount = 0;
            eyeCaptured = false;
            if (failed || trackersOf == null) return;
            LoopProfiler.Begin("markers");
            try
            {
                if (!FindGameObjects(immersive)) return;
                foreach (KeyValuePair<RaceCheckpoint, CheckpointTracker> pair in trackersOf(manager))
                {
                    if (pair.Key != null && pair.Value != null && pair.Value.gameObject.activeInHierarchy) Add(pair.Key, pair.Value);
                }
                LogTakeover();
            }
            catch (Exception e)
            {
                Fail(e);
            }
            finally
            {
                LoopProfiler.End("markers");
            }
        }

        // The game's marker manager and camera; looked up at most once a second while missing.
        private static bool FindGameObjects(bool immersive)
        {
            if ((manager == null || twin == null) && Time.unscaledTime >= nextSearch)
            {
                nextSearch = Time.unscaledTime + SearchInterval;
                if (manager == null) manager = UnityEngine.Object.FindObjectOfType<CheckpointTrackerManager>();
                if (twin == null) twin = UnityEngine.Object.FindObjectOfType<TwinCamera>();
            }
            if (manager == null || twin == null || twin.PrimaryCam == null)
            {
                Release("the race's markers are gone");
                return false;
            }
            // The fisheye lens moves the markers to where it bends the gates; that isn't a plain camera
            // projection. In immersive mode the eye renders switch the lens off, so it doesn't count.
            bool fisheye = !immersive && twin.Fisheye != null && twin.Fisheye.enabled;
            if (fisheye && !loggedFisheye) Plugin.Log.LogInfo("Checkpoint markers stay at HUD depth while the fisheye lens is on.");
            loggedFisheye = fisheye;
            if (fisheye) Release("fisheye lens on");
            return !fisheye && Material() != null;
        }

        private static void Add(RaceCheckpoint checkpoint, CheckpointTracker tracker)
        {
            Parts parts = Hide(tracker);
            Image image = parts.Image;
            Sprite sprite = image.sprite;
            Canvas canvas = image.canvas;
            if (sprite == null || canvas == null || !canvas.isActiveAndEnabled) return;
            float alpha = image.color.a * image.canvasRenderer.GetAlpha() * GroupAlpha(parts.Groups);
            if (alpha <= 0f) return;

            if (count == markers.Length) Array.Resize(ref markers, count * 2);  // grows a few times at most, then reused
            ref Marker m = ref markers[count++];
            m.Texture = sprite.texture;
            m.Uv = UnityEngine.Sprites.DataUtility.GetOuterUV(sprite);
            m.Color = VertexColor(image.color, alpha, canvas.rootCanvas);
            m.AtDepth = ReferenceEquals(sprite, tracker.defaultIcon);
            m.Target = checkpoint.VisualizerPosition;
            if (m.AtDepth) atDepthCount++;
            ScreenCorners(image, sprite, canvas.rootCanvas, ref m);
        }

        // Hides a marker image the first time it is seen; it stays hidden until Release.
        private static Parts Hide(CheckpointTracker tracker)
        {
            if (hidden.TryGetValue(tracker, out Parts parts)) return parts;
            parts = new Parts { Image = tracker.GetComponent<Image>(), Groups = tracker.GetComponentsInParent<CanvasGroup>(true) };
            if (parts.Image == null) throw new InvalidOperationException("a checkpoint marker has no Image");
            if (hidden.Count == 0) logContext = DescribeCanvas(parts.Image.canvas);
            hidden.Add(tracker, parts);
            parts.Image.enabled = false;
            return parts;
        }

        private static string DescribeCanvas(Canvas canvas)
        {
            if (canvas == null) return "no canvas";
            Canvas root = canvas.rootCanvas;
            return $"canvas '{root.name}', {root.renderMode}" + (root.worldCamera != null ? ", camera " + root.worldCamera.name : "");
        }

        // CanvasGroup alpha as the UI applies it: multiplied up to the first group that ignores its parents.
        private static float GroupAlpha(CanvasGroup[] groups)
        {
            float alpha = 1f;
            foreach (CanvasGroup group in groups)
            {
                if (group == null || !group.isActiveAndEnabled) continue;
                alpha *= group.alpha;
                if (group.ignoreParentGroups) break;
            }
            return alpha;
        }

        // The UI turns vertex colours to linear in a linear-space project unless the canvas says otherwise.
        private static Color VertexColor(Color color, float alpha, Canvas root)
        {
            if (QualitySettings.activeColorSpace == ColorSpace.Linear && !root.vertexColorAlwaysGammaSpace) color = color.linear;
            color.a = alpha;
            return color;
        }

        // The image's corners on screen, with the sprite's transparent padding taken off as a simple Image does.
        private static void ScreenCorners(Image image, Sprite sprite, Canvas root, ref Marker m)
        {
            Camera cam = root.renderMode == RenderMode.ScreenSpaceOverlay ? null : root.worldCamera;
            image.rectTransform.GetWorldCorners(corners);  // bottom left, top left, top right, bottom right
            Vector2 origin = RectTransformUtility.WorldToScreenPoint(cam, corners[0]);
            Vector2 up = RectTransformUtility.WorldToScreenPoint(cam, corners[1]) - origin;
            Vector2 right = RectTransformUtility.WorldToScreenPoint(cam, corners[3]) - origin;
            Vector4 padding = UnityEngine.Sprites.DataUtility.GetPadding(sprite);  // left, bottom, right, top in sprite pixels
            Vector2 size = sprite.rect.size;
            float x0 = padding.x / size.x, y0 = padding.y / size.y;
            float x1 = 1f - padding.z / size.x, y1 = 1f - padding.w / size.y;
            m.BottomLeft = origin + right * x0 + up * y0;
            m.TopLeft = origin + right * x0 + up * y1;
            m.TopRight = origin + right * x1 + up * y1;
            m.BottomRight = origin + right * x1 + up * y0;
        }

        /// <summary>
        /// Call while rendering an eye, with the camera the game projects markers with, already moved
        /// offset metres along its right axis and set to the eye's aspect.
        /// </summary>
        public static void CaptureEye(Camera cam, float offset)
        {
            eyeView = cam.worldToCameraMatrix;
            eyeProjection = cam.projectionMatrix;
            eyeOffset = offset;
            eyeCaptured = true;
        }

        /// <summary>Draws the collected markers into the eye's screen-sized HUD texture, on top of the HUD.</summary>
        public static void Draw(RenderTexture hud)
        {
            if (count == 0) return;
            LoopProfiler.Begin("markers");
            RenderTexture.active = hud;
            GL.PushMatrix();
            try
            {
                GL.LoadPixelMatrix(0f, hud.width, 0f, hud.height);
                DrawQuads(hud.width);
            }
            catch (Exception e)
            {
                Fail(e);
            }
            finally
            {
                GL.PopMatrix();
                eyeCaptured = drawnInEye = false;
                LoopProfiler.End("markers");
            }
        }

        /// <summary>
        /// Immersive mode: draws the on-screen markers into the eye's 3D image (target, before the HUD
        /// goes on), each where the captured eye camera sees its gate, scaled by hudScale (eye pixels
        /// per window pixel on the HUD panel). Draw then skips them.
        /// </summary>
        public static void DrawInEye(RenderTexture target, float hudScale)
        {
            if (atDepthCount == 0 || !eyeCaptured) return;
            LoopProfiler.Begin("markers");
            RenderTexture.active = target;
            GL.PushMatrix();
            try
            {
                GL.LoadPixelMatrix(0f, target.width, 0f, target.height);
                DrawAtGates(target.width, target.height, hudScale);
                drawnInEye = true;
            }
            catch (Exception e)
            {
                Fail(e);
            }
            finally
            {
                GL.PopMatrix();
                LoopProfiler.End("markers");
            }
        }

        // The on-screen markers at their gates in the eye's image. The view and projection are the
        // eye camera's own (immersive: off-centre), so the point is exactly where the gate is drawn.
        private static void DrawAtGates(float width, float height, float scale)
        {
            Texture bound = null;
            bool open = false;
            try
            {
                for (int i = 0; i < count; i++)
                {
                    ref Marker m = ref markers[i];
                    Vector3 v = eyeView.MultiplyPoint3x4(m.Target);
                    if (!m.AtDepth || v.z >= 0f) continue;  // behind the eye: the game shows an arrow by then
                    Vector3 ndc = eyeProjection.MultiplyPoint(v);
                    Vector2 centre = 0.25f * (m.BottomLeft + m.TopLeft + m.TopRight + m.BottomRight);
                    Vector2 half = 0.5f * scale * new Vector2(Mathf.Abs(m.BottomRight.x - m.BottomLeft.x), Mathf.Abs(m.TopLeft.y - m.BottomLeft.y));
                    // Kept inside the image, like the game keeps markers on its screen.
                    var at = new Vector2(Mathf.Clamp((ndc.x * 0.5f + 0.5f) * width, half.x, Mathf.Max(half.x, width - half.x)),
                                         Mathf.Clamp((ndc.y * 0.5f + 0.5f) * height, half.y, Mathf.Max(half.y, height - half.y)));
                    if (!ReferenceEquals(m.Texture, bound))
                    {
                        if (open) GL.End();
                        bound = m.Texture;
                        material.mainTexture = bound;
                        material.SetPass(0);
                        GL.Begin(GL.QUADS);
                        open = true;
                    }
                    GL.Color(m.Color);
                    ScaledVertex(m.BottomLeft, centre, at, scale, m.Uv.x, m.Uv.y);
                    ScaledVertex(m.TopLeft, centre, at, scale, m.Uv.x, m.Uv.w);
                    ScaledVertex(m.TopRight, centre, at, scale, m.Uv.z, m.Uv.w);
                    ScaledVertex(m.BottomRight, centre, at, scale, m.Uv.z, m.Uv.y);
                }
            }
            finally
            {
                if (open) GL.End();
            }
        }

        private static void ScaledVertex(Vector2 p, Vector2 centre, Vector2 at, float scale, float u, float v)
        {
            GL.TexCoord2(u, v);
            Vector2 q = at + (p - centre) * scale;
            GL.Vertex3(q.x, q.y, 0f);
        }

        // One SetPass per texture change; the markers usually share one or two sprites.
        private static void DrawQuads(float width)
        {
            Texture bound = null;
            bool open = false;
            try
            {
                for (int i = 0; i < count; i++)
                {
                    ref Marker m = ref markers[i];
                    if (drawnInEye && m.AtDepth) continue;  // already at its gate in the eye's image
                    if (!ReferenceEquals(m.Texture, bound))
                    {
                        if (open) GL.End();
                        bound = m.Texture;
                        material.mainTexture = bound;
                        material.SetPass(0);
                        GL.Begin(GL.QUADS);
                        open = true;
                    }
                    float shift = m.AtDepth ? Shift(ref m, width) : 0f;
                    GL.Color(m.Color);
                    Vertex(m.BottomLeft, shift, m.Uv.x, m.Uv.y);
                    Vertex(m.TopLeft, shift, m.Uv.x, m.Uv.w);
                    Vertex(m.TopRight, shift, m.Uv.z, m.Uv.w);
                    Vertex(m.BottomRight, shift, m.Uv.z, m.Uv.y);
                }
            }
            finally
            {
                if (open) GL.End();
            }
        }

        private static void Vertex(Vector2 p, float shift, float u, float v)
        {
            GL.TexCoord2(u, v);
            GL.Vertex3(p.x + shift, p.y, 0f);
        }

        // Pixels to move the marker sideways: where this eye sees the gate minus where the screen's
        // (centre) camera does. The centre camera sits offset metres back along the eye camera's x
        // axis, so a point's centre view x is its eye view x plus offset. Kept on screen.
        private static float Shift(ref Marker m, float width)
        {
            if (!eyeCaptured) return 0f;
            Vector3 v = eyeView.MultiplyPoint3x4(m.Target);
            if (v.z >= 0f) return 0f;  // behind the eye (the view looks down -z)
            float eyeX = eyeProjection.MultiplyPoint(v).x;
            v.x += eyeOffset;
            float centreX = eyeProjection.MultiplyPoint(v).x;
            float shift = 0.5f * (eyeX - centreX) * width;
            float centre = 0.25f * (m.BottomLeft.x + m.TopLeft.x + m.TopRight.x + m.BottomRight.x);
            float halfWidth = 0.5f * Mathf.Abs(m.BottomRight.x - m.BottomLeft.x);
            float lo = Mathf.Min(centre, halfWidth), hi = Mathf.Max(centre, width - halfWidth);
            return Mathf.Clamp(centre + shift, lo, hi) - centre;
        }

        // The UI's own material, so markers look as the game draws them; depth is ignored because
        // the HUD texture's depth holds the overlay camera's leftovers.
        private static Material Material()
        {
            if (material != null) return material;
            Material ui = Canvas.GetDefaultCanvasMaterial();
            if (ui == null)
            {
                Fail(new InvalidOperationException("the UI default material is missing"));
                return null;
            }
            material = new Material(ui) { name = "Stereo3D checkpoint markers", hideFlags = HideFlags.HideAndDontSave };
            material.SetVector("_TextureSampleAdd", Vector4.zero);  // only font textures need it
            material.SetInt("unity_GUIZTestMode", (int)UnityEngine.Rendering.CompareFunction.Always);
            return material;
        }

        /// <summary>Gives the marker images back to the game. Cheap when they aren't taken over.</summary>
        public static void Release(string reason)
        {
            count = atDepthCount = 0;
            if (hidden.Count == 0) return;
            foreach (KeyValuePair<CheckpointTracker, Parts> pair in hidden)
            {
                if (pair.Key != null && pair.Value.Image != null) pair.Value.Image.enabled = true;
            }
            hidden.Clear();
            Plugin.Log.LogInfo("Checkpoint markers: handed back to the game (" + reason + ").");
        }

        // Once per takeover, when the first marker image was hidden this frame.
        private static void LogTakeover()
        {
            if (logContext == null) return;
            Plugin.Log.LogInfo($"Checkpoint markers: drawing {count} in each eye, {atDepthCount} at their gates' depth; the game's marker images " +
                               $"are hidden while stereo is drawn ({logContext}).");
            logContext = null;
        }

        // Stereo keeps running; the markers go back to the game for the rest of the session.
        private static void Fail(Exception e)
        {
            failed = true;
            count = 0;
            Plugin.Log.LogError("Checkpoint markers failed; they stay at HUD depth for this session. " + e);
            Release("failed");
        }

        /// <summary>For the status line: the markers drawn last frame, or "" when the game draws them.</summary>
        public static string StatusText() =>
            hidden.Count == 0 ? "" : $", markers {count} ({atDepthCount} at gate depth)";
    }
}
