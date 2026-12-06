using System.Diagnostics;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>Frame timing for the status log: where the frame time goes.</summary>
    internal static class FrameStats
    {
        private static readonly Stopwatch eyeWatch = new Stopwatch();
        private static readonly FrameTiming[] timings = new FrameTiming[1];
        private static double eyeMs, gpuMs, mainMs, renderMs, frameMs;
        private static int frames, eyeFrames, gpuFrames, slowFrames;

        public static void BeginEyes() => eyeWatch.Restart();

        public static void EndEyes()
        {
            eyeWatch.Stop();
            eyeMs += eyeWatch.Elapsed.TotalMilliseconds;
            eyeFrames++;
        }

        /// <summary>Call once per frame.</summary>
        public static void Sample()
        {
            float dt = Time.unscaledDeltaTime;
            frameMs += dt * 1000.0;
            frames++;
            if (dt > 1.5f / 90f) slowFrames++;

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
            string s = $"frame {frameMs / frames:0.0} ms, {slowFrames} of {frames} frames over 16.7 ms";
            if (eyeFrames > 0) s += $", eye renders {eyeMs / eyeFrames:0.0} ms CPU";
            if (gpuFrames > 0) s += $", GPU {gpuMs / gpuFrames:0.0} ms, main thread {mainMs / gpuFrames:0.0} ms, render thread {renderMs / gpuFrames:0.0} ms";
            else s += ", GPU time not available";
            eyeMs = gpuMs = mainMs = renderMs = frameMs = 0;
            frames = eyeFrames = gpuFrames = slowFrames = 0;
            return s;
        }
    }
}
