using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Talks to LiftoffStereo3DLayer.dll, the OpenXR API layer that splits the game's XR goggles
    /// screen into one image per eye. The plugin loads the DLL itself (by full path) before the
    /// OpenXR loader does, so both use the same module and share its state.
    /// </summary>
    internal static class LayerBridge
    {
        public const string LayerName = "XR_APILAYER_LIFTOFF_stereo3d";
        public const string LayerDll = "LiftoffStereo3DLayer.dll";
        public const string ManifestFile = LayerName + ".json";

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int IsActiveFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void SetOptionsFn(int mode, float screenSeparation, int autoIpd);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate float GetMeasuredIpdFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate IntPtr GetRenderEventFuncFn();
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int GetStatusFn(byte[] buffer, int capacity);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void GetCountersFn(out ulong framesSeen, out ulong framesSplit, out ulong projectionFallbacks, out ulong framesEmpty);

        private static IsActiveFn isActive;
        private static SetOptionsFn setOptions;
        private static GetMeasuredIpdFn getMeasuredIpd;
        private static GetStatusFn getStatus;
        private static GetCountersFn getCounters;
        private static readonly byte[] statusBuffer = new byte[512];

        public static bool Loaded { get; private set; }
        public static string LoadError { get; private set; } = "not loaded";

        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibraryW(string path);

        [DllImport("kernel32", CharSet = CharSet.Ansi, ExactSpelling = true, SetLastError = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, string name);

        /// <summary>
        /// Loads the layer DLL and points the OpenXR loader inside the game's goggles plugin at it.
        /// Must run before the game creates its OpenXR instance.
        /// </summary>
        public static void Initialize(string pluginDirectory)
        {
            string dllPath = Path.Combine(pluginDirectory, LayerDll);
            string manifestPath = Path.Combine(pluginDirectory, ManifestFile);
            if (!File.Exists(dllPath) || !File.Exists(manifestPath))
            {
                LoadError = $"{LayerDll} or {ManifestFile} is missing from {pluginDirectory}";
                return;
            }

            IntPtr module = LoadLibraryW(dllPath);
            if (module == IntPtr.Zero)
            {
                LoadError = $"LoadLibrary({dllPath}) failed with Windows error {Marshal.GetLastWin32Error()}";
                return;
            }

            try
            {
                isActive = Bind<IsActiveFn>(module, "LS3D_IsActive");
                setOptions = Bind<SetOptionsFn>(module, "LS3D_SetOptions");
                getMeasuredIpd = Bind<GetMeasuredIpdFn>(module, "LS3D_GetMeasuredIpd");
                RenderEventFunc = Bind<GetRenderEventFuncFn>(module, "LS3D_GetRenderEventFunc")();
                getStatus = Bind<GetStatusFn>(module, "LS3D_GetStatus");
                getCounters = Bind<GetCountersFn>(module, "LS3D_GetCounters");
            }
            catch (Exception e)
            {
                LoadError = e.Message;
                return;
            }

            // The OpenXR loader reads these when the game creates its instance.
            AppendEnvironmentList("XR_API_LAYER_PATH", pluginDirectory);
            AppendEnvironmentList("XR_ENABLE_API_LAYERS", LayerName);
            Loaded = true;
            LoadError = null;
        }

        private static T Bind<T>(IntPtr module, string name) where T : class
        {
            IntPtr fn = GetProcAddress(module, name);
            if (fn == IntPtr.Zero) throw new EntryPointNotFoundException($"{LayerDll} has no export {name}");
            return Marshal.GetDelegateForFunctionPointer(fn, typeof(T)) as T;
        }

        private static void AppendEnvironmentList(string variable, string value)
        {
            string current = System.Environment.GetEnvironmentVariable(variable);
            if (string.IsNullOrEmpty(current))
            {
                System.Environment.SetEnvironmentVariable(variable, value);
                return;
            }
            foreach (string part in current.Split(Path.PathSeparator))
            {
                if (string.Equals(part.Trim(), value, StringComparison.OrdinalIgnoreCase)) return;
            }
            System.Environment.SetEnvironmentVariable(variable, current + Path.PathSeparator + value);
        }

        /// <summary>True once the game's OpenXR instance was created through the layer.</summary>
        public static bool Active => Loaded && isActive() != 0;

        // Render events understood by RenderEventFunc. Queue one before each frame the game plugin
        // submits: the layer splits frames marked stereo and passes the others through.
        public const int EventNextFrameMono = 0x4C533300;
        public const int EventNextFrameStereo = 0x4C533301;

        /// <summary>Unity render event callback of the layer (for CommandBuffer.IssuePluginEvent).</summary>
        public static IntPtr RenderEventFunc { get; private set; }

        public static void SetOptions(StereoLayerMode mode, float screenSeparation, bool autoIpd)
        {
            if (Loaded) setOptions((int)mode, screenSeparation, autoIpd ? 1 : 0);
        }

        /// <summary>The eye distance (IPD) in metres the headset last reported, or 0.</summary>
        public static float MeasuredIpd => Loaded ? getMeasuredIpd() : 0f;

        public static string Status
        {
            get
            {
                if (!Loaded) return LoadError;
                int length = getStatus(statusBuffer, statusBuffer.Length);
                return Encoding.UTF8.GetString(statusBuffer, 0, Math.Min(length, statusBuffer.Length - 1));
            }
        }

        public static void GetCounters(out ulong framesSeen, out ulong framesSplit, out ulong projectionFallbacks, out ulong framesEmpty)
        {
            framesSeen = framesSplit = projectionFallbacks = framesEmpty = 0;
            if (Loaded) getCounters(out framesSeen, out framesSplit, out projectionFallbacks, out framesEmpty);
        }
    }

    internal enum StereoLayerMode
    {
        /// <summary>One quad per eye, each shown only to its eye.</summary>
        Quad = 0,
        /// <summary>One projection layer with a view per eye. Try this if Quad shows both halves to both eyes.</summary>
        Projection = 1,
    }
}
