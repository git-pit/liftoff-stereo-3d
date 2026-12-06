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
};

static_assert(offsetof(LS3D_Stats, displayPeriodMs) == 8, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, eyeSwapchainFrames) == 112, "LS3D_Stats layout");
static_assert(offsetof(LS3D_Stats, appPeriodMs) == 144, "LS3D_Stats layout");
static_assert(sizeof(LS3D_Stats) == 160, "LS3D_Stats layout");
