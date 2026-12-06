using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using System.Text;
using UnityEngine.LowLevel;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Main thread profiler for release builds: puts a timestamp marker before every step of Unity's
    /// player loop, so the time between two markers is the time of the step in between (native or
    /// script). The time between the end of one frame and the start of the next is waiting.
    /// Sections inside a step (one camera render, say) can be timed with Begin/End.
    /// </summary>
    internal static class LoopProfiler
    {
        private struct LoopProfilerMarker { }

        private static readonly Stopwatch clock = Stopwatch.StartNew();
        private static string[] labels;
        private static double[] totals;
        private static long lastTick;
        private static int lastIndex = -1;
        private static int frames;
        private static double betweenFrames;
        private static double worstFrame, frameStart;
        private static readonly Dictionary<string, double> sections = new Dictionary<string, double>();
        private static readonly Dictionary<string, long> openSections = new Dictionary<string, long>();

        public static bool Installed { get; private set; }

        public static void Install()
        {
            try
            {
                PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
                var names = new List<string>();
                for (int p = 0; p < root.subSystemList.Length; p++)
                {
                    PlayerLoopSystem phase = root.subSystemList[p];
                    if (phase.subSystemList == null) continue;
                    var systems = new List<PlayerLoopSystem>();
                    foreach (PlayerLoopSystem sys in phase.subSystemList)
                    {
                        systems.Add(Marker(names.Count));
                        names.Add(phase.type.Name + "." + (sys.type != null ? sys.type.Name : "?"));
                        systems.Add(sys);
                    }
                    if (p == root.subSystemList.Length - 1)
                    {
                        systems.Add(Marker(names.Count));  // end of frame
                        names.Add("<end>");
                    }
                    phase.subSystemList = systems.ToArray();
                    root.subSystemList[p] = phase;
                }
                labels = names.ToArray();
                totals = new double[labels.Length];
                PlayerLoop.SetPlayerLoop(root);
                Installed = true;
                Plugin.Log.LogInfo($"Main thread profiler installed ({labels.Length} steps).");
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not install the main thread profiler: " + e);
            }
        }

        private static PlayerLoopSystem Marker(int index) =>
            new PlayerLoopSystem { type = typeof(LoopProfilerMarker), updateDelegate = () => Mark(index) };

        private static void Mark(int index)
        {
            long now = clock.ElapsedTicks;
            if (lastIndex >= 0)
            {
                double ms = (now - lastTick) * 1000.0 / Stopwatch.Frequency;
                if (index == 0 && lastIndex == labels.Length - 1)
                {
                    betweenFrames += ms;  // end of the last frame to start of this one
                }
                else if (index > lastIndex)
                {
                    totals[lastIndex] += ms;
                }
            }
            if (index == 0)
            {
                double t = now * 1000.0 / Stopwatch.Frequency;
                if (frameStart > 0) worstFrame = Math.Max(worstFrame, t - frameStart);
                frameStart = t;
                frames++;
            }
            lastTick = now;
            lastIndex = index;
        }

        public static void Begin(string section)
        {
            if (Installed) openSections[section] = clock.ElapsedTicks;
        }

        public static void End(string section)
        {
            if (!Installed || !openSections.TryGetValue(section, out long start)) return;
            double ms = (clock.ElapsedTicks - start) * 1000.0 / Stopwatch.Frequency;
            sections.TryGetValue(section, out double sum);
            sections[section] = sum + ms;
        }

        /// <summary>Per-frame averages since the last report, then resets.</summary>
        public static string Report()
        {
            if (!Installed || frames < 2) return "";
            int n = frames;
            double busy = totals.Sum() / n;
            var sb = new StringBuilder();
            sb.Append($"Main thread over {n} frames: busy {busy:0.00} ms/frame, between frames {betweenFrames / n:0.00} ms, worst frame {worstFrame:0.0} ms. Top steps:");
            foreach (int i in Enumerable.Range(0, totals.Length).OrderByDescending(i => totals[i]).Take(14))
            {
                if (totals[i] / n < 0.05) break;
                sb.Append($"\n    {totals[i] / n,6:0.00} ms  {labels[i]}");
            }
            if (sections.Count > 0)
            {
                sb.Append("\n  Inside the eye pass:");
                foreach (var kv in sections.OrderByDescending(kv => kv.Value))
                {
                    sb.Append($"\n    {kv.Value / n,6:0.00} ms  {kv.Key}");
                }
            }
            Array.Clear(totals, 0, totals.Length);
            sections.Clear();
            frames = 0;
            betweenFrames = worstFrame = 0;
            return sb.ToString();
        }
    }
}
