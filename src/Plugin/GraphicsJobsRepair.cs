using System;
using System.IO;
using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Stereo needs Unity graphics jobs (gfx-enable-gfx-jobs=1 in Liftoff_Data\boot.config) for
    /// full frame rate, and game updates and Steam file checks restore the game's own boot.config
    /// without it. At start-up this puts the line back (Unity reads the file only at launch, so it
    /// takes effect at the next start) and says loudly when this run has graphics jobs off.
    /// </summary>
    internal static class GraphicsJobsRepair
    {
        private const string Key = "gfx-enable-gfx-jobs=";
        private const string Line = Key + "1";

        public static void Run(bool autoEnable)
        {
            string advice = Repair(Path.Combine(Application.dataPath, "boot.config"), autoEnable);
            if (StereoRenderer.GraphicsJobs) return;
            Plugin.Log.LogError("Unity graphics jobs are off (a game update or file check reset Liftoff_Data\\boot.config). " +
                                "Stereo 3D can't reach full frame rate this run. " + advice);
        }

        /// <summary>Makes sure boot.config turns graphics jobs on; returns what the user still has to do.</summary>
        private static string Repair(string path, bool autoEnable)
        {
            try
            {
                if (!File.Exists(path)) return $"{path} is missing; run build.ps1 -Install.";
                string text = File.ReadAllText(path);
                string value = JobsValue(text);
                if (value == "1") return "It is in boot.config now: restart Liftoff for full frame rate.";
                if (value != null)
                {
                    // Same rule as build.ps1: a value someone chose is not overwritten.
                    Plugin.Log.LogWarning($"{path} sets {Key}{value}; left unchanged. Stereo 3D needs {Line} for full frame rate.");
                    return $"Set {Line} in boot.config and restart Liftoff.";
                }
                if (!autoEnable) return $"AutoEnableGraphicsJobs is off: add {Line} to boot.config (or run build.ps1 -Install) and restart Liftoff.";
                Append(path, text);
                Plugin.Log.LogInfo($"Added {Line} to {path} (a game update or file check had removed it); it takes effect at the next start.");
                return $"Added {Line} to it: restart Liftoff for full frame rate.";
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
            {
                return $"Could not update {path} ({e.Message}): close Liftoff and run build.ps1 -Install.";
            }
        }

        /// <summary>The value of the graphics jobs line, or null if there is none.</summary>
        private static string JobsValue(string text)
        {
            foreach (string raw in text.Split('\n'))
            {
                string line = raw.Trim();
                if (line.StartsWith(Key, StringComparison.Ordinal)) return line.Substring(Key.Length).Trim();
            }
            return null;
        }

        // Written to a temporary file first and then copied over, so an interrupted write can't
        // leave the game with half a boot.config. Keeps the file's own line endings.
        private static void Append(string path, string text)
        {
            string newline = text.Contains("\r\n") ? "\r\n" : "\n";
            string separator = text.Length > 0 && !text.EndsWith("\n", StringComparison.Ordinal) ? newline : "";
            string temp = path + ".tmp";
            File.WriteAllText(temp, text + separator + Line + newline);
            File.Copy(temp, path, true);
            File.Delete(temp);
        }
    }
}
