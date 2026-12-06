using System;
using System.Collections.Generic;
using System.Reflection;
using HarmonyLib;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// The game draws its terrain foliage (grass, straw, ...) with Graphics.RenderMeshPrimitives,
    /// queued once per frame for the flight camera. Unity hands such queued draws to the first render
    /// of that camera and then drops them, so only the first eye would show foliage. This records
    /// the calls made during the frame and queues them again before the second eye renders.
    /// </summary>
    internal static class QueuedDrawReplay
    {
        private static MethodInfo target;
        private static readonly List<object[]> calls = new List<object[]>();
        private static int recordedFrame = -1;
        private static bool replaying;
        private static bool installed;
        private static bool failed;

        public static bool Installed => installed;

        public static void Install(Harmony harmony)
        {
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
        /// nor shows a postfix the prefix's changes.
        /// </summary>
        private static void AdjustPrefix(ref RenderParams __0, ref int __3, object[] __args, out UnityEngine.Rendering.ShadowCastingMode __state)
        {
            __state = __0.shadowCastingMode;
            if (replaying || failed || !StereoRenderer.RecordQueuedDraws) return;
            try
            {
                if (StereoRenderer.StereoActive)
                {
                    if (!Plugin.EyeFoliageShadows.Value) __0.shadowCastingMode = UnityEngine.Rendering.ShadowCastingMode.Off;
                    float density = Plugin.EyeFoliageDensity.Value;
                    if (density < 100f && __3 > 1) __3 = Mathf.Max(1, Mathf.RoundToInt(__3 * density / 100f));
                }

                int frame = Time.frameCount;
                if (frame != recordedFrame)
                {
                    calls.Clear();
                    recordedFrame = frame;
                }
                var args = (object[])__args.Clone();
                args[0] = __0;  // RenderParams is a struct: boxed by value
                args[3] = __3;
                calls.Add(args);
            }
            catch (Exception e)
            {
                failed = true;
                Plugin.Log.LogError("Recording foliage draws failed; foliage may show in one eye only. " + e);
            }
        }

        // __0 is the game's own RenderParams (passed with 'in'): put its shadow setting back.
        private static void RestorePostfix(ref RenderParams __0, UnityEngine.Rendering.ShadowCastingMode __state)
        {
            __0.shadowCastingMode = __state;
        }

        /// <summary>Queues this frame's recorded draws again, for the next camera render.</summary>
        public static void Replay()
        {
            if (recordedFrame != Time.frameCount || calls.Count == 0) return;
            replaying = true;
            try
            {
                foreach (object[] args in calls)
                {
                    var rp = (RenderParams)args[0];
                    if ((Mesh)args[1] == null || rp.material == null) continue;
                    target.Invoke(null, args);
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
    }
}
