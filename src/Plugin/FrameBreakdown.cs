using System.Collections.Generic;

namespace LiftoffStereo3D
{
    /// <summary>
    /// The status log's frame breakdown: where each stereo frame's time goes on Unity's render
    /// thread and on the GPU, between the timing marks the plugin places (RenderThreadMarks). The
    /// OpenXR layer splits each frame (one stereo submit to the next) into segments, each from one
    /// mark to the next, so the segments add up to the frame on both clocks. Frames over 1.5 headset
    /// periods (the ones that miss a headset frame) also get their own breakdown, so a bimodal frame
    /// time shows where the slow frames' extra time goes instead of being averaged away.
    /// </summary>
    internal static class FrameBreakdown
    {
        // Segment i starts at mark i, as the layer's TimingPoint (frame_timing.h).
        private const int GogglesSubmit = 0, EndOfFrame = 1, Present = 2, UntilNextFrame = 3, Update = 4, LeftEye = 5,
            RightEye = 6, AfterEyes = 7, Submit = 8, Mirror = 9, ToSubmitEvent = 10, Count = 11;

        private static readonly double[] rtNow = new double[Count], rtWas = new double[Count];
        private static readonly double[] gpuNow = new double[Count], gpuWas = new double[Count];
        private static readonly double[] rtSlowNow = new double[Count], rtSlowWas = new double[Count];
        private static readonly double[] gpuSlowNow = new double[Count], gpuSlowWas = new double[Count];
        private static readonly double[] perFrame = new double[Count];
        private static readonly List<string> lines = new List<string>(4);
        private static LayerStats reported;

        /// <summary>The breakdown lines since the last call (none while no stereo frames were timed).</summary>
        public static List<string> Report()
        {
            LayerStats now = LayerBridge.Stats, was = reported;
            reported = now;
            lines.Clear();
            LayerBridge.ReadFrameSegments(FrameClock.RenderThread, rtNow);
            LayerBridge.ReadFrameSegments(FrameClock.Gpu, gpuNow);
            LayerBridge.ReadFrameSegments(FrameClock.RenderThreadSlow, rtSlowNow);
            LayerBridge.ReadFrameSegments(FrameClock.GpuSlow, gpuSlowNow);
            ulong rtFrames = now.rtTimedFrames - was.rtTimedFrames, rtLeftOut = now.rtIrregularFrames - was.rtIrregularFrames;
            if (rtFrames + rtLeftOut > 0)
            {
                lines.Add($"Render thread per frame ({rtFrames} frames{LeftOut(rtLeftOut)}): {Breakdown(rtNow, rtWas, rtFrames)}");
                AddSlowLine(now.rtSlowFrames - was.rtSlowFrames, now.displayPeriodMs, rtSlowNow, rtSlowWas);
                AddGpuLines(now, was);
            }
            Remember(rtNow, rtWas);
            Remember(gpuNow, gpuWas);
            Remember(rtSlowNow, rtSlowWas);
            Remember(gpuSlowNow, gpuSlowWas);
            return lines;
        }

        private static void AddGpuLines(LayerStats now, LayerStats was)
        {
            string unavailable = GpuUnavailable((GpuTimingState)now.gpuTimingState);
            if (unavailable != null)
            {
                lines.Add(unavailable);
                return;
            }
            ulong frames = now.gpuTimedFrames - was.gpuTimedFrames, leftOut = now.gpuIrregularFrames - was.gpuIrregularFrames;
            ulong late = now.gpuLateFrames - was.gpuLateFrames, disjoint = now.gpuDisjointFrames - was.gpuDisjointFrames;
            lines.Add($"GPU per frame (Direct3D 11 timestamps, {frames} frames{LeftOut(leftOut)}, {late} late, {disjoint} disjoint): " +
                      Breakdown(gpuNow, gpuWas, frames));
            AddSlowLine(now.gpuSlowFrames - was.gpuSlowFrames, now.displayPeriodMs, gpuSlowNow, gpuSlowWas);
        }

        // Only when there were slow frames: a line of n/a every 10 s would just be noise.
        private static void AddSlowLine(ulong frames, double periodMs, double[] now, double[] was)
        {
            if (frames > 0) lines.Add($"  slow frames ({frames}, over {periodMs * 1.5:0.00} ms): {Breakdown(now, was, frames)}");
        }

        private static string GpuUnavailable(GpuTimingState state)
        {
            switch (state)
            {
                case GpuTimingState.NoSession: return "GPU per frame: n/a (no OpenXR session through the layer)";
                case GpuTimingState.NotDirect3D11: return "GPU per frame: n/a (the session isn't Direct3D 11)";
                case GpuTimingState.Failed: return "GPU per frame: n/a (failed; see the OpenXR layer status)";
                default: return null;
            }
        }

        private static string LeftOut(ulong count) => count > 0 ? $", {count} left out (marks out of order)" : "";

        // In the order of the main thread's frame: from the end of its wait for the last present to that present.
        private static string Breakdown(double[] now, double[] was, ulong frames)
        {
            if (frames == 0) return "n/a";
            double total = 0.0;
            for (int i = 0; i < Count; i++)
            {
                perFrame[i] = (now[i] - was[i]) / frames;
                total += perFrame[i];
            }
            double[] s = perFrame;
            return $"{total:0.00} ms = update {s[Update]:0.00} + eyes {s[LeftEye] + s[RightEye]:0.00} (L {s[LeftEye]:0.00}, R {s[RightEye]:0.00}) " +
                   $"+ after eyes {s[AfterEyes]:0.00} + submit {s[Submit] + s[ToSubmitEvent]:0.00} + mirror {s[Mirror]:0.00} " +
                   $"+ goggles {s[GogglesSubmit]:0.00} + end of frame {s[EndOfFrame]:0.00} + present {s[Present]:0.00} " +
                   $"+ until next frame {s[UntilNextFrame]:0.00} ms";
        }

        private static void Remember(double[] now, double[] was) => System.Array.Copy(now, was, Count);
    }
}
