using System;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Logs the headset's refresh rate once it is known, and warns once per value when something
    /// on the game's side caps it below that rate: the game's frame rate limit, or VSync to the
    /// monitor. The game's own pacing is left alone; the warnings say what to change.
    /// </summary>
    internal static class PacingWarnings
    {
        private static double loggedRate;
        private static int warnedLimit;
        private static double warnedLimitRate, warnedVsyncCap;

        /// <summary>Call every few seconds; cheap, and only logs when a value changes.</summary>
        public static void Check()
        {
            double period = LayerBridge.DisplayPeriod;
            if (period <= 0.0) return;
            double rate = Math.Round(1.0 / period, 2);
            if (rate != loggedRate)
            {
                loggedRate = rate;
                Plugin.Log.LogInfo($"Headset refresh {rate:0.00} Hz ({FrameStats.SourceName(LayerBridge.RefreshSource)}); " +
                                   $"game frame rate limit {Application.targetFrameRate} (-1 = none), " +
                                   $"VSync count {QualitySettings.vSyncCount}, monitor {MonitorRate():0.##} Hz.");
            }
            CheckFrameLimit(rate);
            CheckVsync(rate);
        }

        private static double MonitorRate() => Screen.currentResolution.refreshRateRatio.value;

        private static void CheckFrameLimit(double rate)
        {
            int limit = Application.targetFrameRate;
            if (limit <= 0 || limit >= rate - 1.0 || (limit == warnedLimit && rate == warnedLimitRate)) return;
            warnedLimit = limit;
            warnedLimitRate = rate;
            Plugin.Log.LogWarning($"The game's frame rate limit ({limit}) is below the headset's refresh rate ({rate:0.##} Hz): raise it in Options > Graphics.");
        }

        // With VSync on, Unity ignores the frame rate limit and paces to the monitor instead.
        private static void CheckVsync(double rate)
        {
            int vsync = QualitySettings.vSyncCount;
            if (vsync <= 0) return;
            double cap = Math.Round(MonitorRate() / vsync, 2);
            if (cap <= 0.0 || cap >= rate - 1.0 || cap == warnedVsyncCap) return;
            warnedVsyncCap = cap;
            Plugin.Log.LogWarning($"VSync caps the game at {cap:0.##} fps (monitor {MonitorRate():0.##} Hz, VSync count {vsync}), below the headset's " +
                                  $"{rate:0.##} Hz: turn VSync off in Options > Graphics.");
        }
    }
}
