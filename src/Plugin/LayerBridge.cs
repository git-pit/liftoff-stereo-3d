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
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void GetStatsFn(ref LayerStats stats, int size);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int GetFrameSegmentsFn(int clock, [Out] double[] ms, int count);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int GetEyeViewsFn([Out] float[] fov2, [Out] float[] pose2);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int GetRecommendedEyeSizeFn(out int width, out int height);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void SetScreenCurveFn(float curve);

        private static IsActiveFn isActive;
        private static SetOptionsFn setOptions;
        private static GetMeasuredIpdFn getMeasuredIpd;
        private static GetStatusFn getStatus;
        private static GetCountersFn getCounters;
        private static GetStatsFn getStats;
        private static GetFrameSegmentsFn getFrameSegments;
        private static GetEyeViewsFn getEyeViews;
        private static GetRecommendedEyeSizeFn getRecommendedEyeSize;
        private static SetScreenCurveFn setScreenCurve;
        private static IsActiveFn hasCylinderLayers;
        private static readonly byte[] statusBuffer = new byte[512];
        private static readonly int statsSize = Marshal.SizeOf(typeof(LayerStats));
        private static LayerStats stats;

        public static bool Loaded { get; private set; }
        public static string LoadError { get; private set; } = "not loaded";

        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibraryW(string path);

        [DllImport("kernel32", CharSet = CharSet.Ansi, ExactSpelling = true, SetLastError = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, string name);

        // The layer timestamps its render thread with this clock. Stopwatch can't stand in for it:
        // Unity's Mono rescales it to 100 ns ticks.
        [DllImport("kernel32")]
        private static extern bool QueryPerformanceCounter(out long count);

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
                getStats = Bind<GetStatsFn>(module, "LS3D_GetStats");
                getFrameSegments = Bind<GetFrameSegmentsFn>(module, "LS3D_GetFrameSegments");
                getEyeViews = Bind<GetEyeViewsFn>(module, "LS3D_GetEyeViews");
                getRecommendedEyeSize = Bind<GetRecommendedEyeSizeFn>(module, "LS3D_GetRecommendedEyeSize");
                setScreenCurve = Bind<SetScreenCurveFn>(module, "LS3D_SetScreenCurve");
                hasCylinderLayers = Bind<IsActiveFn>(module, "LS3D_HasCylinderLayers");
                RenderEventAndDataFunc = Bind<GetRenderEventFuncFn>(module, "LS3D_GetRenderEventAndDataFunc")();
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

        // Render events understood by RenderEventFunc. Queue one before a frame the game plugin
        // submits whenever the layout changes: the layer splits stereo frames and passes the others through.
        public const int EventNextFrameMono = 0x4C533300;
        public const int EventNextFrameStereo = 0x4C533301;
        public const int EventNextFrameStereoWide = 0x4C533302;
        public const int EventNextFrameImmersive = 0x4C533303;
        public const int EventNextFrameEyeSwapchains = 0x4C533304;
        public const int EventNextFrameImmersiveEyeSwapchains = 0x4C533305;

        public static int EventFor(FrameKind kind)
        {
            switch (kind)
            {
                case FrameKind.Stereo: return EventNextFrameStereo;
                case FrameKind.StereoWide: return EventNextFrameStereoWide;
                case FrameKind.EyeSwapchains: return EventNextFrameEyeSwapchains;
                case FrameKind.Immersive: return EventNextFrameImmersive;
                case FrameKind.ImmersiveEyeSwapchains: return EventNextFrameImmersiveEyeSwapchains;
                default: return EventNextFrameMono;
            }
        }

        /// <summary>Unity render event callback of the layer (for CommandBuffer.IssuePluginEvent).</summary>
        public static IntPtr RenderEventFunc { get; private set; }

        // Events for RenderEventAndDataFunc with an eye's ID3D11Texture2D* as data: the layer copies
        // it into that eye's own swapchain. Queue both before a frame marked EyeSwapchains.
        public const int EventCopyLeftEye = 0x4C533320;
        public const int EventCopyRightEye = 0x4C533321;

        // Timing events understood by RenderEventAndDataFunc, each with Timestamp() as data: the
        // layer measures the eye pass and the submit on the render thread, and how far it lags.
        public const int EventEyesBegin = 0x4C533310;
        public const int EventEyesEnd = 0x4C533311;
        public const int EventSubmit = 0x4C533312;
        // The other marks of the frame breakdown (FrameBreakdown), in the order of the frame.
        public const int EventEyesMid = 0x4C533313;
        public const int EventSubmitBegin = 0x4C533314;
        public const int EventMirrorBegin = 0x4C533315;
        public const int EventMirrorEnd = 0x4C533316;
        public const int EventGogglesEnd = 0x4C533317;
        public const int EventPresentBegin = 0x4C533318;
        public const int EventPresentEnd = 0x4C533319;
        public const int EventUpdateBegin = 0x4C53331A;

        /// <summary>Unity render event callback with data (for CommandBuffer.IssuePluginEventAndData).</summary>
        public static IntPtr RenderEventAndDataFunc { get; private set; }

        /// <summary>The main thread's QueryPerformanceCounter value, as the data of a timing event.</summary>
        public static IntPtr Timestamp()
        {
            QueryPerformanceCounter(out long count);
            return new IntPtr(count);
        }

        public static void SetOptions(StereoLayerMode mode, float screenSeparation, bool autoIpd)
        {
            if (Loaded) setOptions((int)mode, screenSeparation, autoIpd ? 1 : 0);
        }

        /// <summary>
        /// How much the layer curves every screen it shows (2D frames and each eye's screen): 0 flat,
        /// 1 a cylinder around the head (radius = the screen's distance; distance / curve in between).
        /// Only while CylinderLayers; the layer keeps the value across OpenXR instances.
        /// </summary>
        public static void SetScreenCurve(float curve)
        {
            if (Loaded) setScreenCurve(curve);
        }

        /// <summary>True when the game's OpenXR instance has cylinder layers (XR_KHR_composition_layer_cylinder), so screens can be curved.</summary>
        public static bool CylinderLayers => Loaded && hasCylinderLayers() != 0;

        /// <summary>The eye distance (IPD) in metres the headset last reported, or 0.</summary>
        public static float MeasuredIpd => Loaded ? getMeasuredIpd() : 0f;

        /// <summary>
        /// Copies the headset's eye views as the layer last located them, left eye then right, in the
        /// head's view space (OpenXR axes: x right, y up, -z ahead): fov gets 4 floats per eye
        /// (XrFovf: left, right, up, down, in radians, left and down negative), pose 7 (XrPosef:
        /// orientation x, y, z, w, then position x, y, z in metres). Returns false, leaving the arrays
        /// as they were, while there are none (before the headset's first frame of a session).
        /// No allocation: the arrays are pinned.
        /// </summary>
        public static bool GetEyeViews(float[] fov, float[] pose) => Loaded && getEyeViews(fov, pose) != 0;

        /// <summary>
        /// The OpenXR runtime's recommended image size per eye for the current session (it already
        /// includes the runtime's own resolution setting, e.g. SteamVR's), as the layer recorded it
        /// when the session was created. False, with zeros, while unknown.
        /// </summary>
        public static bool GetRecommendedEyeSize(out int width, out int height)
        {
            width = height = 0;
            return Loaded && getRecommendedEyeSize(out width, out height) != 0;
        }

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

        /// <summary>Reads the layer's frame pacing statistics into Stats. Cheap: no allocation.</summary>
        public static void RefreshStats()
        {
            if (!Loaded) return;
            var fresh = new LayerStats();  // a local, so the native side writes to the stack, not a static field
            getStats(ref fresh, statsSize);
            stats = fresh;
        }

        /// <summary>The statistics as of the last RefreshStats (cumulative since the layer loaded).</summary>
        public static LayerStats Stats => stats;

        /// <summary>
        /// Fills ms with the cumulative time of each frame breakdown segment on that clock (no
        /// allocation: the array is pinned). Returns the layer's segment count, 0 when it isn't loaded.
        /// </summary>
        public static int ReadFrameSegments(FrameClock clock, double[] ms)
        {
            return Loaded ? getFrameSegments((int)clock, ms, ms.Length) : 0;
        }

        /// <summary>The headset's refresh period in seconds; 0 until known. RefreshSource says where it came from.</summary>
        public static double DisplayPeriod => stats.displayPeriodMs / 1000.0;

        /// <summary>Where DisplayPeriod came from (as of the last RefreshStats).</summary>
        public static RefreshSource RefreshSource => (RefreshSource)stats.refreshSource;

        /// <summary>Whether the layer can show eye images from its own swapchains (as of the last RefreshStats).</summary>
        public static EyeSwapchainState EyeSwapchains => Loaded ? (EyeSwapchainState)stats.eyeSwapchainState : EyeSwapchainState.NoSession;
    }

    /// <summary>How a frame handed to the game plugin is laid out; the layer is told with a render event.</summary>
    internal enum FrameKind
    {
        /// <summary>The game's own 2D frame.</summary>
        Mono,
        /// <summary>Side by side in a screen-sized frame, each eye squeezed to half width.</summary>
        Stereo,
        /// <summary>Side by side, each half a full eye image (twice one eye's width).</summary>
        StereoWide,
        /// <summary>The eyes go to the layer's own swapchains; the game plugin gets the left eye's image.</summary>
        EyeSwapchains,
        /// <summary>Immersive: side by side, each half an eye image rendered with that eye's own view (shown as a projection layer).</summary>
        Immersive,
        /// <summary>Immersive eye images in the layer's own swapchains; the game plugin gets the left eye's image.</summary>
        ImmersiveEyeSwapchains,
    }

    /// <summary>Mirror of the layer's EyeSwapchainState (LS3D_Stats.eyeSwapchainState).</summary>
    internal enum EyeSwapchainState
    {
        NoSession = 0,
        Ready = 1,
        NotDirect3D11 = 2,
        Failed = 3,
    }

    /// <summary>Mirror of LS3D_Stats in layer_stats.h; all counts and times are cumulative.</summary>
    [StructLayout(LayoutKind.Sequential)]
    internal struct LayerStats
    {
        public int size;
        public double displayPeriodMs;
        public ulong waitFrames, missedFrames, submits, endFrames;
        public double blockedWaitImageMs, blockedEndFrameMs, rtEyesMs, rtEyesToSubmitMs, rtLagMs;
        public ulong rtFrames;
        public double rtFrameMs;
        public ulong unsubmitted;
        public ulong eyeSwapchainFrames, eyeSwapchainFallbacks;
        public int eyeSwapchainState, eyeSwapchainWidth, eyeSwapchainHeight, eyeSwapchainFormat;
        public double appPeriodMs;
        public int refreshSource;
        public ulong rtTimedFrames, rtIrregularFrames, gpuTimedFrames, gpuIrregularFrames, gpuDisjointFrames, gpuLateFrames;
        public int gpuTimingState;
        public ulong rtSlowFrames, gpuSlowFrames;
        public double blockedWaitFrameMs;
        public ulong screenClamps;
        public ulong immersiveFrames;
    }

    /// <summary>The frame sets of LS3D_GetFrameSegments: all frames or only the slow ones, on each clock.</summary>
    internal enum FrameClock
    {
        RenderThread = 0,
        Gpu = 1,
        RenderThreadSlow = 2,
        GpuSlow = 3,
    }

    /// <summary>Mirror of LS3D_Stats.gpuTimingState.</summary>
    internal enum GpuTimingState
    {
        NoSession = 0,
        Running = 1,
        NotDirect3D11 = 2,
        Failed = 3,
    }

    /// <summary>Mirror of LS3D_Stats.refreshSource: where the headset's refresh period came from.</summary>
    internal enum RefreshSource
    {
        Unknown = 0,
        /// <summary>The runtime's XR_FB_display_refresh_rate.</summary>
        Runtime = 1,
        /// <summary>The shortest frame period the runtime reported this session (it paces the game, so this can read low).</summary>
        ShortestPeriod = 2,
    }

    internal enum StereoLayerMode
    {
        /// <summary>One quad per eye, each shown only to its eye.</summary>
        Quad = 0,
        /// <summary>One projection layer with a view per eye. Try this if Quad shows both halves to both eyes.</summary>
        Projection = 1,
    }
}
