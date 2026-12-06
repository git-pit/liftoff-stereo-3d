using System;
using System.Diagnostics;
using Unity.Profiling;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>Frame timing for the status log: where the frame time goes.</summary>
    internal static class FrameStats
    {
        private const double FallbackPeriod = 1.0 / 90.0;

        private static readonly Stopwatch eyeWatch = new Stopwatch();
        private static readonly FrameTiming[] timings = new FrameTiming[1];
        private static double eyeMs, gpuMs, mainMs, renderMs, frameMs;
        private static int frames, eyeFrames, gpuFrames, slowFrames;
        private static float slowThreshold = (float)(1.5 * FallbackPeriod);
        private static LayerStats reportedLayer;

        public static void BeginEyes() => eyeWatch.Restart();

        public static void EndEyes()
        {
            eyeWatch.Stop();
            eyeMs += eyeWatch.Elapsed.TotalMilliseconds;
            eyeFrames++;
        }

        /// <summary>Logs once which of Unity's timing sources this build provides.</summary>
        public static void Start()
        {
            RenderCounters.Start();
            Plugin.Log.LogInfo($"Diagnostics: FrameTimingManager {(FrameTimingManager.IsFeatureEnabled() ? "on" : "off (no GPU or render thread times)")}; " +
                               RenderCounters.Availability() + ".");
        }

        /// <summary>Call once per frame.</summary>
        public static void Sample()
        {
            // A frame is slow when the headset has to show a frame twice: more than 1.5 of its periods.
            LayerBridge.RefreshStats();
            double period = LayerBridge.DisplayPeriod;
            slowThreshold = (float)(1.5 * (period > 0.0 ? period : FallbackPeriod));
            float dt = Time.unscaledDeltaTime;
            frameMs += dt * 1000.0;
            frames++;
            if (dt > slowThreshold) slowFrames++;
            RenderCounters.Sample();

            FrameTimingManager.CaptureFrameTimings();
            if (FrameTimingManager.GetLatestTimings(1, timings) == 1 && timings[0].gpuFrameTime > 0)
            {
                gpuMs += timings[0].gpuFrameTime;
                mainMs += timings[0].cpuMainThreadFrameTime;
                renderMs += timings[0].cpuRenderThreadFrameTime;
                gpuFrames++;
            }
        }

        /// <summary>Averages since the last call, then resets.</summary>
        public static string Report()
        {
            if (frames == 0) return "";
            string s = $"frame {frameMs / frames:0.0} ms, {slowFrames} of {frames} frames over {slowThreshold * 1000f:0.0} ms";
            if (eyeFrames > 0) s += $", eye renders {eyeMs / eyeFrames:0.0} ms CPU";
            if (gpuFrames > 0) s += $", GPU {gpuMs / gpuFrames:0.0} ms, main thread {mainMs / gpuFrames:0.0} ms, render thread {renderMs / gpuFrames:0.0} ms";
            s += ", " + RenderCounters.Report(frames);
            eyeMs = gpuMs = mainMs = renderMs = frameMs = 0;
            frames = eyeFrames = gpuFrames = slowFrames = 0;
            return s;
        }

        /// <summary>
        /// Headset pacing and render thread timing from the OpenXR layer since the last call, or ""
        /// if no frames reached OpenXR. All times are averages per frame.
        /// </summary>
        public static string PacingReport()
        {
            LayerStats now = LayerBridge.Stats, was = reportedLayer;
            reportedLayer = now;
            ulong waits = now.waitFrames - was.waitFrames, ends = now.endFrames - was.endFrames;
            if (waits == 0 && ends == 0) return "";
            ulong missed = now.missedFrames - was.missedFrames, submits = now.submits - was.submits;
            double blockedWait = now.blockedWaitImageMs - was.blockedWaitImageMs;
            double blockedEnd = now.blockedEndFrameMs - was.blockedEndFrameMs;
            // Each xrWaitFrame is one new image; each missed frame is a headset refresh that repeated one.
            string s = $"Headset pacing: {Hz(now.displayPeriodMs)} Hz ({SourceName(LayerBridge.RefreshSource)}), the runtime paces the game at " +
                       $"{Hz(now.appPeriodMs)} Hz, missed {missed} of {waits + missed} headset frames, " +
                       $"unsubmitted {now.unsubmitted - was.unsubmitted} of {submits} stereo frames, " +
                       $"blocked in OpenXR {Per(blockedWait + blockedEnd, ends)} ms (wait image {Per(blockedWait, ends)}, end frame {Per(blockedEnd, ends)}), " +
                       $"goggles frame thread in xrWaitFrame {Per(now.blockedWaitFrameMs - was.blockedWaitFrameMs, waits)} ms";
            ulong rtFrames = now.rtFrames - was.rtFrames;
            if (rtFrames == 0 || submits == 0) return s;
            return s + $" | render thread: frame {Per(now.rtFrameMs - was.rtFrameMs, submits)} ms, eyes {Per(now.rtEyesMs - was.rtEyesMs, rtFrames)} ms, " +
                   $"eyes-to-submit {Per(now.rtEyesToSubmitMs - was.rtEyesToSubmitMs, submits)} ms, lag {Per(now.rtLagMs - was.rtLagMs, rtFrames)} ms";
        }

        private static string Per(double total, ulong count) => count > 0 ? (total / count).ToString("0.00") : "n/a";

        private static string Hz(double periodMs) => periodMs > 0.0 ? (1000.0 / periodMs).ToString("0.00") : "n/a";

        /// <summary>Where the headset's refresh rate came from, for the log.</summary>
        public static string SourceName(RefreshSource source)
        {
            switch (source)
            {
                case RefreshSource.Runtime: return "from the runtime";
                case RefreshSource.ShortestPeriod: return "shortest frame period seen; can read low";
                default: return "unknown";
            }
        }
    }

    /// <summary>
    /// Unity's per-frame render and memory counters (both eyes and everything else together), for
    /// the status log. Some read 0 in a release player, and all read 0 while loading; a counter is
    /// shown as n/a until it has read non-zero once this session.
    /// </summary>
    internal static class RenderCounters
    {
        private sealed class Counter
        {
            public readonly string Name;
            public readonly ProfilerCategory Category;
            public ProfilerRecorder Recorder;
            public long Sum;
            public bool SeenNonZero;

            public Counter(string name, ProfilerCategory category)
            {
                Name = name;
                Category = category;
            }
        }

        private static readonly Counter batches = new Counter("Batches Count", ProfilerCategory.Render);
        private static readonly Counter setPass = new Counter("SetPass Calls Count", ProfilerCategory.Render);
        private static readonly Counter casters = new Counter("Shadow Casters Count", ProfilerCategory.Render);
        private static readonly Counter gcAllocated = new Counter("GC Allocated In Frame", ProfilerCategory.Memory);
        private static readonly Counter[] all = { batches, setPass, casters, gcAllocated };
        private static int reportedCollections;

        /// <summary>Starts the recorders once; they run for the whole session.</summary>
        public static void Start()
        {
            foreach (Counter c in all)
            {
                try { c.Recorder = ProfilerRecorder.StartNew(c.Category, c.Name); }
                catch (Exception e) { Plugin.Log.LogWarning($"Unity counter '{c.Name}' unavailable: {e.Message}"); }
            }
            reportedCollections = GC.CollectionCount(0);
        }

        public static string Availability()
        {
            string s = "Unity counters:";
            foreach (Counter c in all) s += $" '{c.Name}' {(c.Recorder.Valid ? "ok" : "missing")}";
            return s;
        }

        public static void Sample()
        {
            foreach (Counter c in all)
            {
                if (!c.Recorder.Valid) continue;
                long value = c.Recorder.LastValue;
                c.Sum += value;
                if (value != 0) c.SeenNonZero = true;
            }
        }

        /// <summary>Per-frame averages since the last call, then resets.</summary>
        public static string Report(int frames)
        {
            int collections = GC.CollectionCount(0);
            string gc = Available(gcAllocated) ? (gcAllocated.Sum / 1024.0 / frames).ToString("0.0") : "n/a";
            string s = $"batches {Average(batches, frames)}, setpass {Average(setPass, frames)}, shadow casters {Average(casters, frames)}, " +
                       $"GC {gc} KB/frame, {collections - reportedCollections} GC collections";
            reportedCollections = collections;
            foreach (Counter c in all) c.Sum = 0;
            return s;
        }

        private static string Average(Counter c, int frames) => Available(c) ? ((double)c.Sum / frames).ToString("0") : "n/a";

        // Judged by the whole session, not one window: a loading screen reads 0 even where the
        // counter works, and once it has worked a 0 is a real reading.
        private static bool Available(Counter c) => c.Recorder.Valid && c.SeenNonZero;
    }
}
