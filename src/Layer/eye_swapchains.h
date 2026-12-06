// The layer's own swapchains, one per eye, for stereo frames that don't go through the game
// plugin's single swapchain: a side-by-side pair wider than the runtime's largest image (2160p
// 21:9, or a large immersive render scale), or any wide frame when the BepInEx plugin asks for
// them. The plugin hands over its two eye textures with render events on Unity's render thread;
// they are copied into these swapchains there, and xrEndFrame shows them in place of the game
// plugin's image (as eye screens, or as an immersive projection layer).
//
// Direct3D 11 only, the graphics API the game runs on: the device comes from the session's
// graphics binding, and every other API leaves the feature unavailable (the plugin then keeps
// using the game plugin's swapchain).
#pragma once

#include <cstdint>
#include <string>

#include "openxr_min.h"

// The runtime functions the eye swapchains call. waitImage may be the layer's own timed hook.
struct EyeSwapchainRuntime {
    PFN_xrCreateSwapchain createSwapchain;
    PFN_xrDestroySwapchain destroySwapchain;
    PFN_xrEnumerateSwapchainImages enumerateImages;
    PFN_xrAcquireSwapchainImage acquireImage;
    PFN_xrWaitSwapchainImage waitImage;
    PFN_xrReleaseSwapchainImage releaseImage;
};

// Values of LS3D_Stats.eyeSwapchainState.
enum class EyeSwapchainState : int32_t { NoSession = 0, Ready = 1, NotD3D11 = 2, Failed = 3 };

struct EyeSwapchainInfo {
    EyeSwapchainState state;
    int32_t width, height;  // each eye swapchain's size, 0 while there are none
    int32_t format;         // their DXGI format, 0 while there are none
};

namespace eye_swapchains {

void SetRuntime(const EyeSwapchainRuntime& runtime);

// The game created its session; next is XrSessionCreateInfo::next (holds the graphics binding).
void OnSessionCreated(XrSession session, const void* next);

// The game is about to destroy its session: our swapchains must go first.
void OnSessionDestroying(XrSession session);

// The game plugin created its swapchain in this format. The eye swapchains use the same format,
// so the headset shows their images with exactly the colours it shows the game's.
void OnGameSwapchainCreated(int64_t format);

// Render thread: copies one eye's texture (an ID3D11Texture2D*) into that eye's swapchain,
// creating or resizing the swapchain to the texture's size first.
void CopyEye(int eye, void* texture);

// Render thread: frees the swapchains' memory when the plugin went back to side-by-side frames.
void ReleaseImages();

// For xrEndFrame: each eye's latest image, if both eyes have one.
bool CurrentImages(XrSwapchainSubImage images[2]);

// Lock-free, for the per-frame statistics.
EyeSwapchainInfo Info();

// One line for the layer status, or "" when there is nothing to say.
std::string Status();

}  // namespace eye_swapchains
