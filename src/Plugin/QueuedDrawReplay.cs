using System;
using System.Collections.Generic;
using System.Reflection;
using HarmonyLib;
using UnityEngine;
using UnityEngine.Rendering;

namespace LiftoffStereo3D
{
    /// <summary>
    /// The game draws its terrain foliage (grass, straw, ...) with Graphics.RenderMeshPrimitives,
    /// queued once per frame for the flight camera. Unity hands such queued draws to the first render
    /// of that camera and then drops them, so only the first eye would show foliage. This records
    /// the calls queued for a screen camera during the frame and queues them again before the second
    /// eye renders.
    /// </summary>
    internal static class QueuedDrawReplay
    {
        private struct QueuedDraw
        {
            public RenderParams Params;
            public Mesh Mesh;
            public int Submesh;
            public int Count;
        }

        private static readonly List<QueuedDraw> calls = new List<QueuedDraw>();
        private static int recordedFrame = -1;
        private static bool replaying;
        private static bool installed;
        private static bool failed;

        public static bool Installed => installed;

        public static void Install(Harmony harmony)
        {
            MethodInfo target = null;
            foreach (MethodInfo method in typeof(Graphics).GetMethods(BindingFlags.Public | BindingFlags.Static))
            {
                if (method.Name != "RenderMeshPrimitives" || method.IsGenericMethod) continue;
                ParameterInfo[] p = method.GetParameters();
                if (p.Length >= 4 && p[3].ParameterType == typeof(int) && p[0].ParameterType.GetElementType() == typeof(RenderParams) && p[1].ParameterType == typeof(Mesh))
                {
                    target = method;
                    break;
                }
            }
            if (target == null)
            {
                Plugin.Log.LogWarning("Graphics.RenderMeshPrimitives not found; foliage may show in one eye only.");
                return;
            }
            harmony.Patch(target,
                prefix: new HarmonyMethod(typeof(QueuedDrawReplay), nameof(AdjustPrefix)),
                postfix: new HarmonyMethod(typeof(QueuedDrawReplay), nameof(RestorePostfix)));
            installed = true;
        }

        /// <summary>
        /// While stereo is drawn, foliage is drawn twice per frame; EyeFoliageDensity and
        /// EyeFoliageShadows make each of those draws cheaper. The call is recorded here, after the
        /// changes, so the second eye gets exactly the same foliage as the first.
        /// By-ref index parameters, because HarmonyX neither writes __args changes back to the call
        /// nor shows a postfix the prefix's changes; and no __args, which HarmonyX would allocate on
        /// every call.
        /// </summary>
        private static void AdjustPrefix(ref RenderParams __0, Mesh __1, int __2, ref int __3, out ShadowCastingMode __state)
        {
            __state = __0.shadowCastingMode;
            if (replaying || failed || !StereoRenderer.RecordQueuedDraws) return;
            try
            {
                if (StereoRenderer.StereoActive)
                {
                    if (!Plugin.EyeFoliageShadows.Value) __0.shadowCastingMode = ShadowCastingMode.Off;
                    float density = Plugin.EyeFoliageDensity.Value;
                    if (density < 100f && __3 > 1) __3 = Mathf.Max(1, Mathf.RoundToInt(__3 * density / 100f));
                }
                if (IsUsedUpByFirstEye(__0.camera)) Record(__0, __1, __2, __3);
            }
            catch (Exception e)
            {
                failed = true;
                Plugin.Log.LogError("Recording foliage draws failed; foliage may show in one eye only. " + e);
            }
        }

        // Only draws queued for a screen camera are dropped after its first render. Draws for no
        // camera are drawn by every render anyway (both eyes), and draws for a render-texture camera
        // aren't drawn by the eyes at all: replaying either would draw them twice.
        private static bool IsUsedUpByFirstEye(Camera camera) => camera != null && camera.targetTexture == null;

        private static void Record(in RenderParams rp, Mesh mesh, int submesh, int count)
        {
            int frame = Time.frameCount;
            if (frame != recordedFrame)
            {
                calls.Clear();
                recordedFrame = frame;
            }
            calls.Add(new QueuedDraw { Params = rp, Mesh = mesh, Submesh = submesh, Count = count });
        }

        // __0 is the game's own RenderParams (passed with 'in'): put its shadow setting back.
        private static void RestorePostfix(ref RenderParams __0, ShadowCastingMode __state)
        {
            __0.shadowCastingMode = __state;
        }

        /// <summary>Queues this frame's recorded draws again, for the next camera render.</summary>
        public static void Replay()
        {
            if (recordedFrame != Time.frameCount || calls.Count == 0) return;
            replaying = true;  // the replayed calls pass through AdjustPrefix too; don't record them again
            try
            {
                for (int i = 0; i < calls.Count; i++)
                {
                    QueuedDraw d = calls[i];
                    if (d.Mesh == null || d.Params.material == null) continue;
                    Graphics.RenderMeshPrimitives(in d.Params, d.Mesh, d.Submesh, d.Count);
                }
            }
            catch (Exception e)
            {
                failed = true;
                calls.Clear();
                Plugin.Log.LogError("Replaying foliage draws failed; foliage may show in one eye only. " + e);
            }
            finally
            {
                replaying = false;
            }
        }

        /// <summary>
        /// Drops the frame's recorded draws, so a static list doesn't keep an unloaded level's
        /// meshes and materials alive.
        /// </summary>
        public static void Clear() => calls.Clear();
    }
}
