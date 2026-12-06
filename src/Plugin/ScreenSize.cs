using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using System.Reflection.Emit;
using HarmonyLib;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Screens larger than 60°: the game's XR screen size setting (the diagonal field of view of the
    /// virtual screen) may go up to [XR] MaxScreenSize, but never past what the headset shows.
    ///
    /// The game clamps the setting to 30..60 in its goggles manager, in the getter and the setter
    /// of the screen size property (found by that content: the names are obfuscated); a transpiler
    /// replaces the 60 with MaxDiagonal. The goggles plugin itself accepts 10..150°. MaxDiagonal is
    /// MaxScreenSize, lowered to the largest whole-degree diagonal whose screen fits inside both
    /// eyes' views, from the eye views the OpenXR layer located (LS3D_GetEyeViews), the screen's
    /// aspect and the game's vertical offset. The menu's slider follows it (XrMenuToggle). Before
    /// the headset has shown a frame its views are unknown; a screen too large for them is shrunk by
    /// the layer meanwhile (LS3D_Stats.screenClamps), and the setting is clamped once they are known.
    ///
    /// It also hands [XR] ScreenCurve to the layer (ApplyCurve). A curved screen has other extents
    /// than a flat one, so the limit is computed for the shape the layer shows (CurveScreen in
    /// stereo_layer.cpp, mirrored here).
    /// </summary>
    internal static class ScreenSize
    {
        public const string Tooltip = "Diagonal field of view; limited to what your headset shows";

        private const float GameMin = 30f;      // the game's own minimum, kept
        private const float GameMax = 60f;      // the game's own maximum, replaced
        private const float PluginMax = 150f;   // the largest diagonal the goggles plugin accepts (Goggles::SetScreen)
        private const float MaxOffset = 20f;    // the game's vertical offset range is -20..20°
        private const float Distance = 2f;      // the game's screen distance in metres (its manager's constant)
        private const float PollSeconds = 0.5f;
        private const float MinCurve = 0.001f;  // the layer's kMinCurve: below it the screen stays flat
        private const float ManagerLookupSeconds = 5f;

        private static readonly MethodInfo Clamp = AccessTools.Method(typeof(Mathf), nameof(Mathf.Clamp), new[] { typeof(float), typeof(float), typeof(float) });
        private static readonly MethodInfo MaxDiagonalGetter = AccessTools.PropertyGetter(typeof(ScreenSize), nameof(MaxDiagonal));

        private static float maxDiagonal = GameMax;
        private static MethodInfo diagonalGetterMethod, diagonalSetterMethod, offsetGetterMethod;

        // The game's goggles manager and its screen properties, as delegates (no allocation per call).
        private static UnityEngine.Object manager;
        private static Func<float> getDiagonal, getOffset;
        private static Action<float> setDiagonal;
        private static float nextManagerLookup;

        // The inputs of the last limit: eye views (left, right) as LayerBridge.GetEyeViews fills them,
        // the screen's aspect and the vertical offset's size.
        private static readonly float[] fov = new float[8], pose = new float[14];
        private static readonly float[] usedFov = new float[8], usedPose = new float[14];
        private static bool viewsKnown;
        private static float usedAspect, usedOffset, usedCurve;
        private static int reportedCurveSupport = -1;  // what the log last said: 1 curved, 0 flat for want of cylinder layers
        private static float headsetLimit = float.NaN;  // degrees, NaN while the views are unknown
        private static float nextPoll;
        private static ulong reportedClamps;

        /// <summary>Whether the game's 60° clamps were replaced (otherwise the game's limits stay).</summary>
        public static bool Patched { get; private set; }

        /// <summary>The largest screen size (diagonal degrees) the game may use now.</summary>
        public static float MaxDiagonal => maxDiagonal;

        public static void Install(Harmony harmony)
        {
            var methods = new List<MethodInfo>();
            int clamps = 0;
            foreach (MethodInfo method in GogglesHook.ManagerType.GetMethods(BindingFlags.Instance | BindingFlags.NonPublic | BindingFlags.Public | BindingFlags.DeclaredOnly))
            {
                int count = CountClamps(method, GameMin, GameMax);
                if (count > 0) methods.Add(method);
                clamps += count;
                if (offsetGetterMethod == null && CountClamps(method, -MaxOffset, MaxOffset) == 1 && IsGetter(method)) offsetGetterMethod = method;
            }
            foreach (MethodInfo method in methods)
            {
                if (IsGetter(method)) diagonalGetterMethod = method;
                else if (method.ReturnType == typeof(void) && method.GetParameters().Length == 1 && method.GetParameters()[0].ParameterType == typeof(float)) diagonalSetterMethod = method;
            }
            if (clamps != 2 || methods.Count != 2 || diagonalGetterMethod == null || diagonalSetterMethod == null)
            {
                Plugin.Log.LogError($"Could not find the XR goggles screen size limit (expected 2 clamps to {GameMax:0}° in a getter and a setter, found {clamps} in {methods.Count} methods); " +
                                    $"the screen size stays limited to {GameMax:0}° (game update?).");
                return;
            }
            maxDiagonal = Mathf.Clamp(Plugin.MaxScreenSize.Value, GameMax, PluginMax);
            foreach (MethodInfo method in methods) harmony.Patch(method, transpiler: new HarmonyMethod(typeof(ScreenSize), nameof(RaiseLimit)));
            Patched = true;
            Plugin.Log.LogInfo($"Screen size limit raised: the game's {GameMax:0}° clamps patched (methods 0x{diagonalGetterMethod.MetadataToken:X8}, 0x{diagonalSetterMethod.MetadataToken:X8}); " +
                               $"up to [XR] MaxScreenSize = {maxDiagonal:0}°, lowered to what the headset shows once it has shown a frame." +
                               (offsetGetterMethod == null ? $" The vertical offset getter wasn't found; the limit assumes the largest offset (±{MaxOffset:0}°)." : ""));
        }

        private static bool IsGetter(MethodInfo method) => method.ReturnType == typeof(float) && method.GetParameters().Length == 0;

        // How often the method clamps to min..max: ldc.r4 min, ldc.r4 max, call Mathf.Clamp(float, float, float).
        private static int CountClamps(MethodInfo method, float min, float max)
        {
            List<KeyValuePair<OpCode, object>> body;
            try { body = PatchProcessor.ReadMethodBody(method).ToList(); }
            catch (Exception) { return 0; }
            int count = 0;
            for (int i = 0; i + 2 < body.Count; i++)
            {
                if (IsLoad(body[i], min) && IsLoad(body[i + 1], max) && body[i + 2].Key == OpCodes.Call && Equals(body[i + 2].Value, Clamp)) count++;
            }
            return count;
        }

        private static bool IsLoad(KeyValuePair<OpCode, object> instruction, float value) =>
            instruction.Key == OpCodes.Ldc_R4 && instruction.Value is float f && f == value;

        private static bool IsLoad(CodeInstruction instruction, float value) =>
            instruction.opcode == OpCodes.Ldc_R4 && instruction.operand is float f && f == value;

        // Harmony transpiler for the two clamping methods: Mathf.Clamp(x, 30, 60) becomes
        // Mathf.Clamp(x, 30, ScreenSize.MaxDiagonal).
        private static IEnumerable<CodeInstruction> RaiseLimit(IEnumerable<CodeInstruction> instructions)
        {
            var list = new List<CodeInstruction>(instructions);
            for (int i = 0; i + 2 < list.Count; i++)
            {
                if (IsLoad(list[i], GameMin) && IsLoad(list[i + 1], GameMax) && list[i + 2].opcode == OpCodes.Call && Equals(list[i + 2].operand, Clamp))
                {
                    list[i + 1].opcode = OpCodes.Call;
                    list[i + 1].operand = MaxDiagonalGetter;
                }
            }
            return list;
        }

        // ---- the limit ----

        /// <summary>Call once per frame (Plugin.Update): every half second, recomputes the limit if its inputs changed.</summary>
        public static void Update()
        {
            if (Time.unscaledTime < nextPoll) return;
            nextPoll = Time.unscaledTime + PollSeconds;
            ReportCurveSupport();
            if (!Patched) return;
            FindManager();
            viewsKnown |= LayerBridge.GetEyeViews(fov, pose);  // keeps the last views when there are none now
            float aspect = Aspect();
            float offset = getOffset != null ? Mathf.Abs(getOffset()) : MaxOffset;
            float curve = ShownCurve();
            if (!viewsKnown || (!ViewsChanged() && Mathf.Abs(aspect - usedAspect) < 1e-4f && Mathf.Abs(offset - usedOffset) < 0.01f &&
                                Mathf.Abs(curve - usedCurve) < 1e-4f)) return;
            Array.Copy(fov, usedFov, fov.Length);
            Array.Copy(pose, usedPose, pose.Length);
            usedAspect = aspect;
            usedOffset = offset;
            usedCurve = curve;
            float limit = HeadsetLimit(aspect, offset, curve);
            bool logged = Mathf.Abs(limit - headsetLimit) >= 0.05f || float.IsNaN(headsetLimit);
            headsetLimit = limit;
            if (logged) LogLimit();
            Recompute();
        }

        /// <summary>Sets MaxDiagonal from MaxScreenSize and the headset's limit; on a change, updates the menu and the goggles.</summary>
        public static void Recompute()
        {
            if (!Patched) return;
            float limit = Plugin.MaxScreenSize.Value;
            if (!float.IsNaN(headsetLimit)) limit = Mathf.Min(limit, Mathf.Floor(headsetLimit - 0.01f));
            limit = Mathf.Clamp(limit, GameMin, PluginMax);
            if (limit == maxDiagonal) return;
            float previous = maxDiagonal;
            float before = getDiagonal != null ? getDiagonal() : 0f;  // the game reads the size clamped to MaxDiagonal
            maxDiagonal = limit;
            Plugin.Log.LogInfo($"Screen size limit is now {limit:0}° (was {previous:0}°).");
            XrMenuToggle.Sync();  // the slider's maximum; lowering it moves a larger value down through the game's own handler
            if (limit < previous) ApplyToGoggles(before);
        }

        // A saved size above the new limit: the game reads it clamped from now on, but the goggles
        // still show the screen at the size they were given. Setting the setting to what it reads
        // stores the clamped value and hands it to the goggles (the game's setter does that while
        // they run). Only when the size really dropped (before: what the game read under the old
        // limit): a size already within the new limit is left alone, so nothing is re-sent or
        // logged at every start.
        private static void ApplyToGoggles(float before)
        {
            if (getDiagonal == null || setDiagonal == null) return;
            float size = getDiagonal();
            if (size >= before - 0.01f) return;
            setDiagonal(size);
            Plugin.Log.LogInfo($"Screen size applied at {size:0}°.");
        }

        // ---- the screen curve ----

        /// <summary>Hands [XR] ScreenCurve to the layer (at start-up, and on a change, which is logged).</summary>
        public static void ApplyCurve(bool changed)
        {
            int percent = Plugin.ScreenCurve.Value;
            LayerBridge.SetScreenCurve(percent / 100f);
            if (!changed) return;
            Plugin.Log.LogInfo(percent == 0
                ? "Screen Curve: flat."
                : $"Screen Curve: {percent}%, a cylinder of radius {Distance * 100f / percent:0.0} m around the screen {Distance:0} m away" +
                  (LayerBridge.Active && !LayerBridge.CylinderLayers ? " (not shown: the OpenXR runtime has no cylinder layers)." : "."));
        }

        // The curve the layer shows: the setting's, or 0 (flat) when the runtime has no cylinder layers.
        private static float ShownCurve() => LayerBridge.CylinderLayers ? Plugin.ScreenCurve.Value / 100f : 0f;

        // Says once whether a chosen curve can be shown; the layer knows once the game's OpenXR instance exists.
        private static void ReportCurveSupport()
        {
            if (Plugin.ScreenCurve.Value <= 0 || !LayerBridge.Active) return;
            int support = LayerBridge.CylinderLayers ? 1 : 0;
            if (support == reportedCurveSupport) return;
            reportedCurveSupport = support;
            Plugin.Log.LogInfo(support == 1
                ? $"Screen Curve {Plugin.ScreenCurve.Value}%: the OpenXR runtime has cylinder layers (XR_KHR_composition_layer_cylinder); the screen is shown curved."
                : "Screen Curve: the OpenXR runtime has no cylinder layers (XR_KHR_composition_layer_cylinder); the screen stays flat.");
        }

        private static void FindManager()
        {
            if (manager != null || Time.unscaledTime < nextManagerLookup) return;
            nextManagerLookup = Time.unscaledTime + ManagerLookupSeconds;
            manager = UnityEngine.Object.FindObjectOfType(GogglesHook.ManagerType);
            if (manager == null) return;
            getDiagonal = (Func<float>)Delegate.CreateDelegate(typeof(Func<float>), manager, diagonalGetterMethod);
            setDiagonal = (Action<float>)Delegate.CreateDelegate(typeof(Action<float>), manager, diagonalSetterMethod);
            getOffset = offsetGetterMethod != null ? (Func<float>)Delegate.CreateDelegate(typeof(Func<float>), manager, offsetGetterMethod) : null;
        }

        // The screen's shape in the headset: one eye's image with an XR Resolution, else the game window's.
        private static float Aspect()
        {
            Vector2Int eye = XrResolution.Eye;
            if (eye != Vector2Int.zero) return eye.x / (float)eye.y;
            return Screen.height > 0 ? Screen.width / (float)Screen.height : 16f / 9f;
        }

        // Ignores changes too small to move the limit, so jitter in the reported eye positions can't
        // make it recompute (and log) every poll.
        private static bool ViewsChanged()
        {
            for (int i = 0; i < fov.Length; i++)
            {
                if (Mathf.Abs(fov[i] - usedFov[i]) > 1e-4f) return true;
            }
            for (int i = 0; i < pose.Length; i++)
            {
                if (Mathf.Abs(pose[i] - usedPose[i]) > (i % 7 < 4 ? 1e-4f : 5e-4f)) return true;
            }
            return false;
        }

        // The largest diagonal (degrees) whose screen, at the game's distance and tilted by the
        // vertical offset, fits both eyes' views, by the layer's rule (ViewScale in stereo_layer.cpp):
        // each eye sees the screen where the game puts it (mono frames) and centred in front of
        // itself (split frames). Both tilt directions count, so the sign of the offset doesn't matter.
        // A curved screen is checked as the cylinder the layer shows for it (CurvedViewScale).
        private static float HeadsetLimit(float aspect, float offsetDegrees, float curve)
        {
            float diagonal = 2f * Distance * Mathf.Tan(PluginMax * 0.5f * Mathf.Deg2Rad);  // a screen at the goggles' largest size
            float height = diagonal / Mathf.Sqrt(aspect * aspect + 1f);
            float scale = 1f;
            for (int sign = -1; sign <= 1; sign += 2)
            {
                float pitch = sign * offsetDegrees * Mathf.Deg2Rad;
                // OpenXR view space: x right, y up, the screen ahead along -z, turned about x towards the head.
                var centre = new Vector3(0f, Distance * Mathf.Sin(pitch), -Distance * Mathf.Cos(pitch));
                var halfWidth = new Vector3(aspect * height * 0.5f, 0f, 0f);
                var halfHeight = new Vector3(0f, Mathf.Cos(pitch), Mathf.Sin(pitch)) * (height * 0.5f);
                scale = Mathf.Min(scale, curve < MinCurve
                    ? ViewScale(centre, halfWidth, halfHeight)
                    : CurvedViewScale(centre, pitch, aspect * height, height, curve));
            }
            return 2f * Mathf.Atan(scale * diagonal / (2f * Distance)) * Mathf.Rad2Deg;
        }

        private static float ViewScale(Vector3 centre, Vector3 halfWidth, Vector3 halfHeight)
        {
            Vector3 headCenter = (EyePosition(0) + EyePosition(1)) * 0.5f;
            float scale = 1f;
            for (int eye = 0; eye < 2; eye++)
            {
                scale = Mathf.Min(scale, FitScale(centre, halfWidth, halfHeight, eye));
                scale = Mathf.Min(scale, FitScale(centre + EyePosition(eye) - headCenter, halfWidth, halfHeight, eye));
            }
            return scale;
        }

        // The largest factor, at most 1, by which the screen can be scaled about its centre and stay
        // behind the four planes through the eye that bound its view (FitScale in stereo_layer.cpp).
        private static float FitScale(Vector3 centre, Vector3 halfWidth, Vector3 halfHeight, int eye)
        {
            Quaternion toEye = Quaternion.Inverse(EyeRotation(eye));
            Vector3 c = toEye * (centre - EyePosition(eye)), u = toEye * halfWidth, v = toEye * halfHeight;
            float scale = 1f;
            for (int side = 0; side < 4; side++)
            {
                Vector3 n = PlaneNormal(eye, side);
                float atCentre = Vector3.Dot(n, c);
                float perScale = Mathf.Abs(Vector3.Dot(n, u)) + Mathf.Abs(Vector3.Dot(n, v));
                if (atCentre >= 0f) return 1f;
                if (atCentre + perScale > 0f) scale = Mathf.Min(scale, -atCentre / perScale);
            }
            return scale;
        }

        // ---- the curved screen's fit (CurveScreen, CurvedFits and CurvedViewScale in stereo_layer.cpp) ----

        // The cylinder section that replaces a flat screen (see CurveScreen in stereo_layer.cpp):
        // its axis point, its axes (y along the cylinder's axis, z the screen's normal towards the
        // head), its radius = distance / curve, its half angle alpha = phi + asin((curve - 1) sin phi)
        // with phi = atan(width / 2 distance), so its edges are seen from the head where the flat
        // screen's are, and its half height, keeping the image's aspect.
        private struct Cylinder
        {
            public Vector3 Axis, X, Y, Z;
            public float Radius, HalfAngle, HalfHeight;
        }

        private static Cylinder Curve(Vector3 centre, float pitch, float width, float height, float curve)
        {
            var front = new Vector3(0f, -Mathf.Sin(pitch), Mathf.Cos(pitch));
            float distance = -Vector3.Dot(centre, front);
            double phi = Math.Atan(0.5 * width / distance);
            double alpha = phi + Math.Asin((curve - 1.0) * Math.Sin(phi));
            float radius = distance / curve;
            return new Cylinder
            {
                Axis = centre + front * radius,
                X = Vector3.right,
                Y = new Vector3(0f, Mathf.Cos(pitch), Mathf.Sin(pitch)),
                Z = front,
                Radius = radius,
                HalfAngle = (float)alpha,
                HalfHeight = (float)(radius * alpha * height / width),
            };
        }

        // The largest scale, at most 1, of a flat width x height screen whose cylinder fits. The fit
        // only grows with the scale, so bisection finds it.
        private static float CurvedViewScale(Vector3 centre, float pitch, float width, float height, float curve)
        {
            if (CurvedScreenFits(centre, pitch, width, height, curve)) return 1f;
            float fits = 0f, fails = 1f;
            for (int i = 0; i < 24; i++)
            {
                float mid = 0.5f * (fits + fails);
                if (CurvedScreenFits(centre, pitch, width * mid, height * mid, curve)) fits = mid;
                else fails = mid;
            }
            return fits;
        }

        private static bool CurvedScreenFits(Vector3 centre, float pitch, float width, float height, float curve)
        {
            Cylinder cylinder = Curve(centre, pitch, width, height, curve);
            Vector3 headCenter = (EyePosition(0) + EyePosition(1)) * 0.5f;
            for (int eye = 0; eye < 2; eye++)
            {
                if (!CurvedFits(cylinder, Vector3.zero, eye) || !CurvedFits(cylinder, EyePosition(eye) - headCenter, eye)) return false;
            }
            return true;
        }

        // Whether the cylinder, moved by offset, lies behind the four planes of the eye's view: a
        // plane's distance is largest at the section's top or bottom and, around the arc, at ArcMax.
        // A section whose middle is outside the view is let through, like FitScale.
        private static bool CurvedFits(Cylinder c, Vector3 offset, int eye)
        {
            Quaternion toEye = Quaternion.Inverse(EyeRotation(eye));
            Vector3 axis = toEye * (c.Axis + offset - EyePosition(eye));
            Vector3 x = toEye * c.X, y = toEye * c.Y, z = toEye * c.Z;
            Vector3 middle = axis - z * c.Radius;
            for (int side = 0; side < 4; side++)
            {
                if (Vector3.Dot(PlaneNormal(eye, side), middle) >= 0f) return true;
            }
            for (int side = 0; side < 4; side++)
            {
                Vector3 n = PlaneNormal(eye, side);
                float furthest = Vector3.Dot(n, axis) + Mathf.Abs(Vector3.Dot(n, y)) * c.HalfHeight +
                                 c.Radius * ArcMax(Vector3.Dot(n, x), Vector3.Dot(n, z), c.HalfAngle);
                if (furthest > 0f) return false;
            }
            return true;
        }

        // The largest a sin(b) - c cos(b) over |b| <= halfAngle: R sin(b - psi), psi = atan2(c, a).
        private static float ArcMax(float a, float c, float halfAngle)
        {
            float peak = Mathf.Atan2(c, a) + 0.5f * Mathf.PI;
            if (peak > Mathf.PI) peak -= 2f * Mathf.PI;
            if (Mathf.Abs(peak) <= halfAngle) return Mathf.Sqrt(a * a + c * c);
            float s = Mathf.Sin(halfAngle), k = Mathf.Cos(halfAngle);
            return Mathf.Max(a * s - c * k, -a * s - c * k);
        }

        // Outward normal of one side of an eye's view (0 right, 1 left, 2 up, 3 down) in eye space,
        // looking down -z: a point p is inside when Dot(n, p) <= 0. XrFovf angles are radians,
        // left and down negative.
        private static Vector3 PlaneNormal(int eye, int side)
        {
            float left = usedFov[eye * 4], right = usedFov[eye * 4 + 1], up = usedFov[eye * 4 + 2], down = usedFov[eye * 4 + 3];
            switch (side)
            {
                case 0: return new Vector3(1f, 0f, Mathf.Tan(right));
                case 1: return new Vector3(-1f, 0f, -Mathf.Tan(left));
                case 2: return new Vector3(0f, 1f, Mathf.Tan(up));
                default: return new Vector3(0f, -1f, -Mathf.Tan(down));
            }
        }

        // XrPosef: orientation x, y, z, w, then position x, y, z. Quaternion maths is the same in
        // OpenXR's right-handed axes as in Unity's, so the values are used as they are.
        private static Quaternion EyeRotation(int eye)
        {
            int i = eye * 7;
            var q = new Quaternion(usedPose[i], usedPose[i + 1], usedPose[i + 2], usedPose[i + 3]);
            float length = Mathf.Sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            return length < 1e-6f ? Quaternion.identity : new Quaternion(q.x / length, q.y / length, q.z / length, q.w / length);
        }

        private static Vector3 EyePosition(int eye) => new Vector3(usedPose[eye * 7 + 4], usedPose[eye * 7 + 5], usedPose[eye * 7 + 6]);

        private static void LogLimit()
        {
            float ipd = Vector3.Distance(EyePosition(0), EyePosition(1));
            Plugin.Log.LogInfo($"Screen size: the headset fits a screen of {headsetLimit:0.0}° diagonal (aspect {usedAspect:0.00}, vertical offset ±{usedOffset:0}°, " +
                               (usedCurve < MinCurve ? "flat; " : $"curved {usedCurve * 100f:0}%; ") +
                               $"[XR] MaxScreenSize {Plugin.MaxScreenSize.Value:0}°). Eye views: left {Fov(0)}, right {Fov(1)}, IPD {ipd * 1000f:0.0} mm.");
        }

        private static string Fov(int eye)
        {
            int i = eye * 4;
            return $"L {usedFov[i] * Mathf.Rad2Deg:0.0}° R {usedFov[i + 1] * Mathf.Rad2Deg:0.0}° U {usedFov[i + 2] * Mathf.Rad2Deg:0.0}° D {usedFov[i + 3] * Mathf.Rad2Deg:0.0}°";
        }

        /// <summary>For the status line: the limit, and screens the layer had to shrink since the last line.</summary>
        public static string StatusText()
        {
            if (!Patched) return "";
            ulong clamps = LayerBridge.Stats.screenClamps;
            string text = $", screen limit {maxDiagonal:0}°" + (clamps > 0 ? $" (shrunk to fit the headset in {clamps} frames, +{clamps - reportedClamps})" : "");
            reportedClamps = clamps;
            return text;
        }
    }
}
