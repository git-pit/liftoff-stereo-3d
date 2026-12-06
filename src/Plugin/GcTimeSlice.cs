using UnityEngine.Scripting;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Applies GcTimeSliceMs: the most time Unity's incremental garbage collector may spend per
    /// frame (boot.config's gc-max-time-slice sets it at launch; Liftoff ships 3 ms). The game
    /// allocates every frame, so collection cycles recur, and a long slice for several frames in
    /// a row looks like a burst of slow frames. Global: it applies to the whole game.
    /// </summary>
    internal static class GcTimeSlice
    {
        private static ulong launchSliceNs;

        public static void Install()
        {
            launchSliceNs = GarbageCollector.incrementalTimeSliceNanoseconds;
            Plugin.Log.LogInfo($"Garbage collector: incremental {GarbageCollector.isIncremental}, time slice {launchSliceNs / 1e6:0.##} ms per frame at launch.");
            Plugin.GcTimeSliceMs.SettingChanged += (_, __) => Apply();
            Apply();
        }

        private static void Apply()
        {
            float ms = Plugin.GcTimeSliceMs.Value;
            ulong slice = ms > 0f ? (ulong)(ms * 1e6) : launchSliceNs;  // 0 = back to boot.config's
            if (slice == GarbageCollector.incrementalTimeSliceNanoseconds) return;
            GarbageCollector.incrementalTimeSliceNanoseconds = slice;
            Plugin.Log.LogInfo($"Garbage collector time slice set to {slice / 1e6:0.##} ms per frame" +
                               (ms > 0f ? " (GcTimeSliceMs, whole game)." : " (boot.config's).") +
                               (GarbageCollector.isIncremental ? "" : " It has no effect: incremental GC is off in this build."));
        }
    }
}
