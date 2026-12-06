using System;
using System.Linq;
using System.Reflection;
using System.Reflection.Emit;
using HarmonyLib;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Finds the game's XR goggles manager and the method that, at the end of every frame,
    /// captures the screen and hands it to LiftoffXRGoggles.dll. Their names are obfuscated and
    /// change between game builds, so they are found by what they contain:
    ///   * the manager declares the constant DefaultScreenDiagonalDegrees;
    ///   * the submit method calls ScreenCapture.CaptureScreenshotIntoRenderTexture and issues the
    ///     plugin's PrepareSource and SubmitFrame render events.
    /// </summary>
    internal static class GogglesHook
    {
        // Render event ids of LiftoffXRGoggles.dll (CreateSession = 0x4C584701, then PrepareSource, SubmitFrame, Destroy).
        public const int EventPrepareSource = 1280853762;
        public const int EventSubmitFrame = 1280853763;

        public static Type ManagerType { get; private set; }
        public static MethodInfo SubmitMethod { get; private set; }

        public static bool Install(Harmony harmony)
        {
            Assembly game = typeof(XRGogglesOptionsMenu).Assembly;
            Type[] types;
            try { types = game.GetTypes(); }
            catch (ReflectionTypeLoadException e) { types = e.Types.Where(t => t != null).ToArray(); }

            ManagerType = types.FirstOrDefault(t =>
                typeof(MonoBehaviour).IsAssignableFrom(t) &&
                t.GetField("DefaultScreenDiagonalDegrees", BindingFlags.Public | BindingFlags.Static) is FieldInfo f &&
                f.IsLiteral);
            if (ManagerType == null)
            {
                Plugin.Log.LogError("Could not find Liftoff's XR goggles manager; stereo 3D is unavailable on this game version.");
                return false;
            }

            MethodInfo capture = AccessTools.Method(typeof(ScreenCapture), nameof(ScreenCapture.CaptureScreenshotIntoRenderTexture));
            foreach (MethodInfo method in ManagerType.GetMethods(BindingFlags.Instance | BindingFlags.NonPublic | BindingFlags.Public | BindingFlags.DeclaredOnly))
            {
                if (method.GetParameters().Length != 0 || method.ReturnType != typeof(void)) continue;
                bool callsCapture = false, prepares = false, submits = false;
                try
                {
                    foreach (var instruction in PatchProcessor.ReadMethodBody(method))
                    {
                        if (instruction.Key == OpCodes.Call && Equals(instruction.Value, capture)) callsCapture = true;
                        if (instruction.Key == OpCodes.Ldc_I4 && instruction.Value is int value)
                        {
                            if (value == EventPrepareSource) prepares = true;
                            if (value == EventSubmitFrame) submits = true;
                        }
                    }
                }
                catch (Exception)
                {
                    continue;
                }
                if (callsCapture && prepares && submits)
                {
                    SubmitMethod = method;
                    break;
                }
            }
            if (SubmitMethod == null)
            {
                Plugin.Log.LogError($"Found the XR goggles manager ({ManagerType.Name}) but not its frame submit method; stereo 3D is unavailable on this game version.");
                return false;
            }

            harmony.Patch(SubmitMethod, prefix: new HarmonyMethod(typeof(GogglesHook), nameof(SubmitPrefix)));
            // The obfuscated names are unreadable; metadata tokens identify the members instead.
            Plugin.Log.LogInfo($"Hooked the XR goggles frame submit (type 0x{ManagerType.MetadataToken:X8}, method 0x{SubmitMethod.MetadataToken:X8}).");
            return true;
        }

        // Runs at the end of every frame while the goggles show the game. Returning false skips
        // the game's mono submit because a stereo frame was submitted instead.
        private static bool SubmitPrefix()
        {
            try
            {
                return !StereoRenderer.TrySubmitStereoFrame();
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Stereo frame failed; switching stereo 3D off for this session. " + e);
                StereoRenderer.DisableForSession();
                return true;
            }
        }
    }
}
