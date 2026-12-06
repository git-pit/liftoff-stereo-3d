// Frame pacing statistics the layer exports to the BepInEx plugin (LS3D_GetStats), shared with
// the tests. The plugin mirrors this layout in LayerBridge.LayerStats; append new fields at the
// end so an older caller, which passes a smaller size, still gets the fields it knows.
#pragma once

#include <cstddef>
#include <cstdint>

// All counts and times are cumulative since the layer loaded; the reader takes differences.
struct LS3D_Stats {
    int32_t size;                // sizeof(LS3D_Stats) of the layer that filled it
    double displayPeriodMs;      // the headset's refresh period (0 until known); see refreshSource
    uint64_t waitFrames;         // xrWaitFrame calls (one per frame the game plugin submits)
    uint64_t missedFrames;       // headset frames that repeated the game's previous image
    uint64_t submits;            // stereo frames the plugin handed to the game plugin
    uint64_t endFrames;          // xrEndFrame calls with layers
    double blockedWaitImageMs;   // time inside the runtime's xrWaitSwapchainImage
    double blockedEndFrameMs;    // time inside the runtime's xrEndFrame
    double rtEyesMs;             // render thread: eyes begin to eyes end
    double rtEyesToSubmitMs;     // render thread: eyes end to the stereo submit
    double rtLagMs;              // how far the render thread runs behind the main thread at eyes begin
    uint64_t rtFrames;           // frames with both eye marks seen on the render thread
    double rtFrameMs;            // render thread: time between consecutive stereo submits
    uint64_t unsubmitted;        // stereo frames the game plugin dropped (no xrEndFrame before the next one)
    uint64_t eyeSwapchainFrames;     // stereo frames shown from the layer's own eye swapchains
    uint64_t eyeSwapchainFallbacks;  // frames marked for them while they had no images (shown as the game sent them)
    int32_t eyeSwapchainState;       // 0 no session, 1 ready (Direct3D 11), 2 not Direct3D 11, 3 failed
    int32_t eyeSwapchainWidth;       // size of each eye swapchain, 0 while there are none
    int32_t eyeSwapchainHeight;
    int32_t eyeSwapchainFormat;      // their DXGI format (the game plugin's swapchain format)
    double appPeriodMs;              // latest predictedDisplayPeriod: the interval the runtime paces the game at
    int32_t refreshSource;           // where displayPeriodMs comes from: 0 unknown, 1 the runtime
                                     // (XR_FB_display_refresh_rate), 2 the shortest appPeriodMs this session
    // Frame breakdowns (frame_timing.h); their segment times come from LS3D_GetFrameSegments.
    uint64_t rtTimedFrames;          // render-thread frames in the breakdown
    uint64_t rtIrregularFrames;      // render-thread frames left out: marks out of order or repeated
    uint64_t gpuTimedFrames;         // GPU frames in the breakdown
    uint64_t gpuIrregularFrames;
    uint64_t gpuDisjointFrames;      // GPU frames dropped because the timestamps were unreliable
    uint64_t gpuLateFrames;          // GPU frames dropped because the results came too late for the query ring
    int32_t gpuTimingState;          // 0 no session, 1 running (Direct3D 11), 2 not Direct3D 11, 3 failed
    uint64_t rtSlowFrames;           // render-thread frames over 1.5 headset periods (their own breakdown)
    uint64_t gpuSlowFrames;          // GPU frames over 1.5 headset periods
    double blockedWaitFrameMs;       // time inside the runtime's xrWaitFrame (the game plugin's frame thread)
    uint64_t screenClamps;           // frames whose screen reached past the headset's view and was shrunk to fit
    uint64_t immersiveFrames;        // frames shown as an immersive projection layer (the eyes' own views)
};

static_assert(offsetof(LS3D_Stats, displayPeriodMs) == 8, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, eyeSwapchainFrames) == 112, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, appPeriodMs) == 144, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, rtTimedFrames) == 160, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, gpuTimingState) == 208, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, rtSlowFrames) == 216, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, screenClamps) == 240, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, immersiveFrames) == 248, "LS3D_Stats layout");
static_assert(sizeof(LS3D_Stats) == 256, "LS3D_Stats layout");

// LS3D_GetFrameSegments sets: all frames or only the slow ones, on each clock.
const int kClockRenderThread = 0;
const int kClockGpu = 1;
const int kClockRenderThreadSlow = 2;
const int kClockGpuSlow = 3;
