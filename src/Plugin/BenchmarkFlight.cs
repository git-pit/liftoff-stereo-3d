using System.Collections.Generic;
using UnityEngine;
using UnityEngine.LowLevel;
using UnityEngine.PlayerLoop;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Diagnostics: flies the flight camera along a fixed loop (a circle around where it was when the
    /// benchmark started, a few metres above the ground, one lap every 10 s) so performance can be
    /// measured the same way every time without anyone flying. A lap lasts as long as a status window,
    /// so each window covers one whole lap, starting wherever the camera happens to be on the loop.
    /// The drone itself stays where it is.
    /// </summary>
    internal static class BenchmarkFlight
    {
        private struct LiftoffStereoBenchmarkPass { }

        public const float LapSeconds = 10f;
        private const float Radius = 60f;
        private const float HeightAboveGround = 4f;

        private static bool running;
        private static Vector3 center;
        private static float startTime;
        private static Camera flightCamera;

        public static bool Running => running;

        public static void Install()
        {
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != typeof(PreLateUpdate)) continue;
                var phase = root.subSystemList[i];
                var systems = new List<PlayerLoopSystem>(phase.subSystemList);
                int index = systems.FindIndex(s => s.type == typeof(PreLateUpdate.ScriptRunBehaviourLateUpdate));
                if (index < 0) return;
                // After the game's LateUpdate has placed the camera behind the drone.
                systems.Insert(index + 1, new PlayerLoopSystem { type = typeof(LiftoffStereoBenchmarkPass), updateDelegate = Step });
                phase.subSystemList = systems.ToArray();
                root.subSystemList[i] = phase;
                PlayerLoop.SetPlayerLoop(root);
                return;
            }
        }

        private static void Step()
        {
            if (!Plugin.BenchmarkFlight.Value || !StereoRenderer.InFlightNow)
            {
                if (running) Plugin.Log.LogInfo("Benchmark flight stopped.");
                running = false;
                return;
            }
            if (flightCamera == null || !flightCamera.isActiveAndEnabled)
            {
                flightCamera = null;
                foreach (Camera cam in Camera.allCameras)
                {
                    if (cam.name == "FlightCamera") { flightCamera = cam; break; }
                }
                if (flightCamera == null) return;
            }
            Transform t = flightCamera.transform;
            if (!running)
            {
                running = true;
                center = t.position;
                startTime = Time.unscaledTime;
                Plugin.Log.LogInfo($"Benchmark flight started: {Radius:0} m circle around {center}, one lap every {LapSeconds:0} s.");
            }

            float angle = (Time.unscaledTime - startTime) / LapSeconds * 2f * Mathf.PI;
            var offset = new Vector3(Mathf.Cos(angle), 0f, Mathf.Sin(angle)) * Radius;
            Vector3 position = center + offset;
            if (Physics.Raycast(position + Vector3.up * 500f, Vector3.down, out RaycastHit hit, 1000f, ~0, QueryTriggerInteraction.Ignore))
            {
                position.y = hit.point.y + HeightAboveGround;
            }
            else
            {
                position.y = center.y + HeightAboveGround;
            }
            // Fly along the circle (counterclockwise seen from above), looking ahead and slightly down.
            var forward = new Vector3(-Mathf.Sin(angle), 0f, Mathf.Cos(angle));
            t.SetPositionAndRotation(position, Quaternion.LookRotation(forward) * Quaternion.Euler(10f, 0f, 0f));
        }
    }
}
