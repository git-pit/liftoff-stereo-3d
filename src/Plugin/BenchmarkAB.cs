using System;
using BepInEx.Configuration;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Diagnostics: while the benchmark flight runs, switches one config setting (BenchmarkAB =
    /// "Section.Key=value") between the user's value (A) and the test value (B) at every status
    /// line, so each 10 s status window measures one variant and both variants fly the same loop
    /// within the same minute. The first window is partial (the benchmark started inside it) and
    /// is labelled warm-up. The test value is never meant to reach the config file: it is set
    /// with saving off, and if an in-game change saved the file while B was set, the file is
    /// saved again with A when the comparison ends.
    /// </summary>
    internal static class BenchmarkAB
    {
        private enum Phase { Off, WarmUp, TestValue, UserValue }

        private static ConfigFile config;
        private static ConfigEntryBase entry;  // the setting being compared; null when inactive
        private static object userValue, testValue;
        private static string label, userText, testText;
        private static Phase phase;
        private static bool testValueSaved;

        public static void Install(ConfigFile file)
        {
            config = file;
            Plugin.BenchmarkAB.SettingChanged += (_, __) => Parse();
            config.ConfigReloaded += (_, __) => Apply();  // a reload put the file's value back
            config.SettingChanged += (_, __) =>
            {
                if (phase == Phase.TestValue && config.SaveOnConfigSet) testValueSaved = true;
            };
            Parse();
        }

        /// <summary>Call once per frame: starts and stops with the benchmark flight.</summary>
        public static void Update()
        {
            bool run = entry != null && BenchmarkFlight.Running;
            if (run == (phase != Phase.Off)) return;
            if (!run)
            {
                Restore();
                return;
            }
            phase = Phase.WarmUp;
            userValue = entry.BoxedValue;  // read now, not at parse time: the setting may have changed since
            userText = TomlTypeConverter.ConvertToString(userValue, entry.SettingType);
            Plugin.Log.LogInfo($"A/B comparison of {label}: A = {userText} (your setting), B = {testText}, switching at every status line.");
        }

        /// <summary>Suffix for the status line: which variant the window that just ended measured.</summary>
        public static string WindowLabel()
        {
            switch (phase)
            {
                case Phase.WarmUp: return $" | A/B: warm-up (partial window, A {label}={userText})";
                case Phase.TestValue: return $" | A/B: B {label}={testText}";
                case Phase.UserValue: return $" | A/B: A {label}={userText}";
                default: return "";
            }
        }

        /// <summary>Call right after the status line: the next window measures the other variant.</summary>
        public static void NextWindow()
        {
            if (phase == Phase.Off) return;
            phase = phase == Phase.TestValue ? Phase.UserValue : Phase.TestValue;
            Apply();
        }

        /// <summary>Puts the user's value back and ends the comparison.</summary>
        public static void Restore()
        {
            if (phase == Phase.Off) return;
            phase = Phase.Off;
            Set(userValue);
            if (testValueSaved && config.SaveOnConfigSet) config.Save();
            testValueSaved = false;
            Plugin.Log.LogInfo($"A/B comparison ended; {label} is back to {userText}.");
        }

        private static void Parse()
        {
            Restore();
            entry = null;
            string setting = (Plugin.BenchmarkAB.Value ?? "").Trim();
            if (setting.Length == 0) return;
            int equals = setting.IndexOf('=');
            int dot = equals > 0 ? setting.LastIndexOf('.', equals - 1) : -1;
            var definition = dot > 0 ? new ConfigDefinition(setting.Substring(0, dot).Trim(), setting.Substring(dot + 1, equals - dot - 1).Trim()) : null;
            if (definition == null || !config.ContainsKey(definition))
            {
                Plugin.Log.LogWarning($"BenchmarkAB '{setting}' is not Section.Key=value for an existing setting (e.g. Performance.EyeShadowDistance=120); A/B is off.");
                return;
            }
            ConfigEntryBase candidate = config[definition];
            try
            {
                object value = TomlTypeConverter.ConvertToValue(setting.Substring(equals + 1).Trim(), candidate.SettingType);
                testValue = candidate.Description.AcceptableValues?.Clamp(value) ?? value;
            }
            catch (Exception e)
            {
                Plugin.Log.LogWarning($"BenchmarkAB '{setting}': the value doesn't fit {definition.Key} ({e.Message}); A/B is off.");
                return;
            }
            entry = candidate;
            label = definition.Section + "." + definition.Key;
            testText = TomlTypeConverter.ConvertToString(testValue, entry.SettingType);
        }

        private static void Apply()
        {
            if (phase == Phase.Off) return;
            Set(phase == Phase.TestValue ? testValue : userValue);
        }

        // Without saving: the config file keeps the user's value.
        private static void Set(object value)
        {
            bool save = config.SaveOnConfigSet;
            config.SaveOnConfigSet = false;
            try { entry.BoxedValue = value; }
            finally { config.SaveOnConfigSet = save; }
        }
    }
}
