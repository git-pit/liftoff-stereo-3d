// Liftoff Stereo 3D: an OpenXR API layer for Liftoff's built-in "XR goggles" mode.
//
// The game's native plugin (LiftoffXRGoggles.dll) shows the captured game screen as one
// quad layer that both eyes see, from a swapchain sized to the image it is given. When stereo
// is on, the BepInEx plugin hands the game plugin a side-by-side image instead, in one of two
// layouts: squeezed (the screen's size, each eye squeezed into its half) or wide (two full eye
// images side by side, twice as wide as one eye). This layer then splits that quad into one
// view per eye in xrEndFrame:
//   * Quad mode: two quads, the left half visible only to the left eye and the right half
//     only to the right eye, moved apart by the viewer's eye distance.
//   * Projection mode: one projection layer whose two views show the halves as a virtual
//     screen straight ahead of each eye.
// Either way each eye's screen has the size the game chose: the same diagonal, at the aspect
// ratio of one eye's image.
// When the eye pair is too wide for one swapchain, the plugin instead copies each eye into a
// swapchain the layer owns (eye_swapchains.h) and gives the game plugin just one eye's image;
// the layer then shows its own swapchains to the eyes.
// A side-by-side frame looks exactly like a mono frame to the runtime, so the plugin marks
// every frame with a render event (LS3D_GetRenderEventFunc) queued on Unity's render thread
// right before the game plugin's own events. Only frames marked stereo are split.
//
// For the plugin's status log the layer also measures frame pacing (LS3D_GetStats): headset
// frames missed between xrWaitFrame calls, time the render thread blocks inside the runtime,
// and render-thread timestamps of the plugin's eye pass and submit (timing render events).
// The headset's refresh rate comes from XR_FB_display_refresh_rate, which the layer enables on
// the game's instance when the runtime has it. The plugin's timing events also mark every step
// of a stereo frame, and the layer splits each frame into segments between those marks, on the
// render thread's clock and on the GPU's (frame_timing.h, gpu_timing.h).
//
// Every frame with a both-eyes quad (mono frames too) also has the headset's eye views located
// once (EyeViews): the split uses them, the plugin reads them to limit the game's screen size
// setting (LS3D_GetEyeViews), and as a safety net a screen that would reach past what the
// headset shows is shrunk to fit (counted in LS3D_Stats.screenClamps).
//
// Immersive frames (FrameKind::Immersive*) are no screen at all: the plugin rendered each eye
// with that eye's own field of view and position, so the layer shows the two eye images as a
// projection layer with exactly those views, in the game quad's space (the head's view space:
// head-locked, like real FPV goggles). The plugin sizes the eyes from the runtime's recommended
// image size, which the layer records when the session is created (LS3D_GetRecommendedEyeSize).
//
// With a screen curve (LS3D_SetScreenCurve, the plugin's [XR] ScreenCurve) every screen the layer
// shows, 2D frames and each eye's screen of a stereo frame, is a cylinder layer
// (XR_KHR_composition_layer_cylinder, which the layer enables on the game's instance when the
// runtime has it) instead of a flat quad; see CurveScreen.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "eye_swapchains.h"
#include "frame_timing.h"
#include "gpu_timing.h"
#include "layer_stats.h"
#include "openxr_min.h"

#define LS3D_EXPORT extern "C" __declspec(dllexport)

namespace {

const char* const kLayerName = "XR_APILAYER_LIFTOFF_stereo3d";

enum class SplitMode : int { Quad = 0, Projection = 1 };

struct StereoSettings {
    SplitMode mode = SplitMode::Quad;
    float screenSeparation = 0.063f;  // metres between the two eye quads (quad mode, fallback)
    bool autoIpd = true;              // quad mode: use the headset's eye distance instead
};

// How the next submitted frame is laid out, as the plugin last said with a render event.
enum class FrameKind : int {
    Mono = 0,      // pass through
    Squeezed = 1,  // side by side, each eye squeezed into its half of a screen-sized image
    Wide = 2,      // side by side, each half a full eye image
    Immersive = 3, // side by side, each half an eye image rendered with that eye's own view
    EyeSwapchains = 4,           // the eyes are in the layer's own swapchains
    ImmersiveEyeSwapchains = 5,  // immersive eye images in the layer's own swapchains
};

bool UsesEyeSwapchains(FrameKind kind) { return kind == FrameKind::EyeSwapchains || kind == FrameKind::ImmersiveEyeSwapchains; }
bool IsImmersive(FrameKind kind) { return kind == FrameKind::Immersive || kind == FrameKind::ImmersiveEyeSwapchains; }

// Render event ids queued by the plugin before each frame it submits: 'LS3' and the FrameKind.
const int kEventNextFrameMono = 0x4C533300;
const int kEventNextFrameStereo = 0x4C533301;
const int kEventNextFrameStereoWide = 0x4C533302;
const int kEventNextFrameImmersive = 0x4C533303;
const int kEventNextFrameEyeSwapchains = 0x4C533304;
const int kEventNextFrameImmersiveEyeSwapchains = 0x4C533305;

std::mutex g_mutex;
StereoSettings g_settings;
std::string g_status = "Layer loaded; no OpenXR instance yet.";
std::string g_lastSignature;

PFN_xrGetInstanceProcAddr g_nextGetInstanceProcAddr = nullptr;
PFN_xrEndFrame g_nextEndFrame = nullptr;
PFN_xrLocateViews g_nextLocateViews = nullptr;
PFN_xrEnumerateViewConfigurationViews g_nextEnumerateViewConfigurationViews = nullptr;
PFN_xrWaitFrame g_nextWaitFrame = nullptr;
PFN_xrWaitSwapchainImage g_nextWaitSwapchainImage = nullptr;
PFN_xrCreateSession g_nextCreateSession = nullptr;
PFN_xrDestroySession g_nextDestroySession = nullptr;
PFN_xrCreateSwapchain g_nextCreateSwapchain = nullptr;
PFN_xrDestroySwapchain g_nextDestroySwapchain = nullptr;
PFN_xrEnumerateSwapchainImages g_nextEnumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage g_nextAcquireSwapchainImage = nullptr;
PFN_xrReleaseSwapchainImage g_nextReleaseSwapchainImage = nullptr;
PFN_xrGetDisplayRefreshRateFB g_nextGetDisplayRefreshRate = nullptr;  // only when the extension is enabled

std::atomic<int> g_active{0};
std::atomic<int> g_nextFrameKind{(int)FrameKind::Mono};
std::atomic<float> g_measuredIpd{0.0f};  // last eye distance reported by the runtime, metres
std::atomic<uint64_t> g_framesSeen{0};
std::atomic<uint64_t> g_framesEmpty{0};  // frames without layers (the runtime asked the app not to render)
std::atomic<uint64_t> g_framesSplit{0};
std::atomic<uint64_t> g_projectionFallbacks{0};
std::atomic<uint64_t> g_eyeSwapchainFrames{0};
std::atomic<uint64_t> g_eyeSwapchainFallbacks{0};
std::atomic<uint64_t> g_immersiveFrames{0};
// The runtime's recommended image size per eye for the session (0 while unknown).
std::atomic<int32_t> g_recommendedWidth{0};
std::atomic<int32_t> g_recommendedHeight{0};
// The screen curve the plugin asked for (0 flat ... 1), and whether the runtime can show it.
std::atomic<float> g_screenCurve{0.0f};
std::atomic<bool> g_cylinderEnabled{false};

void SetStatus(const std::string& status) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_status = status;
}

StereoSettings SnapshotSettings() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_settings;
}

// ---- frame pacing diagnostics ----
//
// Cumulative counters behind LS3D_GetStats. Each is written by one thread (xrWaitFrame: the game
// plugin's frame thread; xrWaitSwapchainImage, xrEndFrame and the render events: Unity's render
// thread) and read by the plugin on the main thread, so relaxed atomics are enough.

// Timing render events (CommandBuffer.IssuePluginEventAndData, data = the main thread's
// QueryPerformanceCounter value when it issued the event).
const int kEventEyesBegin = 0x4C533310;
const int kEventEyesEnd = 0x4C533311;
const int kEventSubmit = 0x4C533312;
// Further marks of the frame breakdown (frame_timing.h): their data is not used, only when the
// render thread and the GPU reach them.
const int kEventEyesMid = 0x4C533313;
const int kEventSubmitBegin = 0x4C533314;
const int kEventMirrorBegin = 0x4C533315;
const int kEventMirrorEnd = 0x4C533316;
const int kEventGogglesEnd = 0x4C533317;
const int kEventPresentBegin = 0x4C533318;
const int kEventPresentEnd = 0x4C533319;
const int kEventUpdateBegin = 0x4C53331A;

// The breakdown point a timing event marks; kFrameStart for the submit, -1 for other ids.
int PointFor(int eventId) {
    switch (eventId) {
        case kEventSubmit: return kFrameStart;
        case kEventGogglesEnd: return kGogglesEnd;
        case kEventPresentBegin: return kPresentBegin;
        case kEventPresentEnd: return kPresentEnd;
        case kEventUpdateBegin: return kUpdateBegin;
        case kEventEyesBegin: return kEyesBegin;
        case kEventEyesMid: return kEyesMid;
        case kEventEyesEnd: return kEyesEnd;
        case kEventSubmitBegin: return kSubmitBegin;
        case kEventMirrorBegin: return kMirrorBegin;
        case kEventMirrorEnd: return kMirrorEnd;
        default: return -1;
    }
}

// A longer gap between frames is a pause (goggles off, loading), not frames missed by a late app.
const int64_t kPauseNs = 1000000000;

// Where the headset's refresh period comes from (LS3D_Stats.refreshSource).
enum class RefreshSource : int { Unknown = 0, Runtime = 1, ShortestPeriod = 2 };

std::atomic<int64_t> g_refreshPeriodNs{0};  // the headset's refresh period
std::atomic<int> g_refreshSource{(int)RefreshSource::Unknown};
std::atomic<bool> g_refreshStale{true};     // a new session: ask for the refresh rate again
std::atomic<int64_t> g_appPeriodNs{0};      // latest predictedDisplayPeriod
std::atomic<uint64_t> g_waitFrames{0};
std::atomic<uint64_t> g_missedFrames{0};
std::atomic<uint64_t> g_blockedWaitImageNs{0};
std::atomic<uint64_t> g_blockedEndFrameNs{0};
std::atomic<uint64_t> g_blockedWaitFrameNs{0};
std::atomic<uint64_t> g_rtFrames{0};
std::atomic<uint64_t> g_rtEyesNs{0};
std::atomic<uint64_t> g_rtLagNs{0};
std::atomic<uint64_t> g_submits{0};
std::atomic<uint64_t> g_unsubmitted{0};
std::atomic<uint64_t> g_rtEyesToSubmitNs{0};
std::atomic<uint64_t> g_rtFrameNs{0};
std::atomic<bool> g_submitPending{false};  // a stereo submit not yet followed by xrEndFrame

int64_t QpcFrequency() {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart;
}

const int64_t g_qpcFrequency = QpcFrequency();

int64_t QpcNow() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

// Negative intervals (clock read on another core a hair earlier) count as zero.
uint64_t QpcToNs(int64_t ticks) {
    return ticks > 0 ? (uint64_t)((double)ticks * 1e9 / (double)g_qpcFrequency) : 0;
}

double NsToMs(uint64_t ns) { return (double)ns / 1e6; }

void Accumulate(std::atomic<uint64_t>& counter, uint64_t amount) {
    counter.fetch_add(amount, std::memory_order_relaxed);
}

// The headset's refresh period, kept up to date on the frame thread. xrWaitFrame's
// predictedDisplayPeriod can't stand in for it: SteamVR reports the interval it paces the app
// at, e.g. 16.7 ms on a 120 Hz headset while the game makes 60 fps. The runtime's refresh rate
// (XR_FB_display_refresh_rate) is asked once per session; without it, the shortest period
// reported this session is the best guess (right once the game has kept up for a frame).
void UpdateRefreshPeriod(XrSession session, XrDuration reported) {
    static bool asked = false;      // frame thread only, like everything in xrWaitFrame
    static XrDuration shortest = 0;
    if (g_refreshStale.exchange(false, std::memory_order_relaxed)) {
        asked = false;
        shortest = 0;
        g_refreshSource.store((int)RefreshSource::Unknown, std::memory_order_relaxed);
    }
    if (!asked) {
        asked = true;
        float hz = 0.0f;
        if (g_nextGetDisplayRefreshRate && !XR_FAILED(g_nextGetDisplayRefreshRate(session, &hz)) && hz > 1.0f) {
            g_refreshPeriodNs.store((int64_t)(1e9 / hz + 0.5), std::memory_order_relaxed);
            g_refreshSource.store((int)RefreshSource::Runtime, std::memory_order_relaxed);
        }
    }
    if (g_refreshSource.load(std::memory_order_relaxed) == (int)RefreshSource::Runtime || reported <= 0) return;
    if (shortest == 0 || reported < shortest) {
        shortest = reported;
        g_refreshPeriodNs.store(reported, std::memory_order_relaxed);
        g_refreshSource.store((int)RefreshSource::ShortestPeriod, std::memory_order_relaxed);
    }
}

// Each xrWaitFrame predicts the display time of the next headset frame this app renders, so the
// previous frame stayed on screen from its display time to this one. Every headset refresh in
// that gap beyond the first repeated the game's image (reprojected): a missed frame. Rounding
// to whole refreshes absorbs the runtime's nominal-versus-measured rate (120 vs 119.88 Hz).
void CountDisplayFrame(XrSession session, const XrFrameState& state) {
    static XrTime lastDisplayTime = 0;  // OpenXR forbids concurrent xrWaitFrame calls on a session
    Accumulate(g_waitFrames, 1);
    if (state.predictedDisplayPeriod > 0) g_appPeriodNs.store(state.predictedDisplayPeriod, std::memory_order_relaxed);
    UpdateRefreshPeriod(session, state.predictedDisplayPeriod);
    int64_t refresh = g_refreshPeriodNs.load(std::memory_order_relaxed);
    XrDuration gap = state.predictedDisplayTime - lastDisplayTime;
    if (state.shouldRender && lastDisplayTime != 0 && refresh > 0 && gap > 0 && gap < kPauseNs) {
        int64_t shown = (gap + refresh / 2) / refresh;  // headset refreshes the previous image covered
        if (shown > 1) Accumulate(g_missedFrames, (uint64_t)(shown - 1));
    }
    lastDisplayTime = state.predictedDisplayTime;
}

// Render-thread timestamps of the current frame's marks; only the render thread touches them.
// These are wall-clock intervals on that thread, including its waits for graphics job output,
// not its busy time.
int64_t g_rtEyesBegin = 0;
int64_t g_rtEyesEnd = 0;
int64_t g_rtLastSubmit = 0;

void OnEyesBegin(int64_t now, int64_t issued) {
    g_rtEyesBegin = now;
    Accumulate(g_rtLagNs, QpcToNs(now - issued));
}

void OnEyesEnd(int64_t now) {
    if (g_rtEyesBegin == 0) return;
    Accumulate(g_rtEyesNs, QpcToNs(now - g_rtEyesBegin));
    Accumulate(g_rtFrames, 1);
    g_rtEyesBegin = 0;
    g_rtEyesEnd = now;
}

// The game plugin drops a frame without calling xrEndFrame when the headset hasn't asked for
// one yet, so a submit still pending at the next submit was never shown.
void OnSubmit(int64_t now) {
    if (g_rtEyesEnd != 0) Accumulate(g_rtEyesToSubmitNs, QpcToNs(now - g_rtEyesEnd));
    g_rtEyesEnd = 0;
    uint64_t sinceLast = g_rtLastSubmit != 0 ? QpcToNs(now - g_rtLastSubmit) : 0;
    if (sinceLast < (uint64_t)kPauseNs) Accumulate(g_rtFrameNs, sinceLast);
    g_rtLastSubmit = now;
    if (g_submitPending.exchange(true, std::memory_order_relaxed)) Accumulate(g_unsubmitted, 1);
    Accumulate(g_submits, 1);
}

// The render thread's frame breakdown: the current frame's marks, open from the first submit.
FrameMarks g_rtMarks;
bool g_rtFrameOpen = false;
ChainTotals g_rtChain;

// A frame is slow when the headset had to show the previous image again: it took more than 1.5
// refresh periods. 0 while the refresh period is unknown.
int64_t SlowFrameNs() { return g_refreshPeriodNs.load(std::memory_order_relaxed) * 3 / 2; }

// A submit closes the frame and opens the next, on both clocks.
void OnFrameBoundary(int64_t now) {
    if (g_rtFrameOpen) {
        g_rtMarks.Set(kFrameEnd, now);
        AddFrame(g_rtChain, g_rtMarks, 1e9 / (double)g_qpcFrequency, SlowFrameNs());
    }
    g_rtMarks.Clear();
    g_rtMarks.Set(kFrameStart, now);
    g_rtFrameOpen = true;
    gpu_timing::FrameBoundary(SlowFrameNs());
}

void OnTimingPoint(int point, int64_t now) {
    if (g_rtFrameOpen) g_rtMarks.Set(point, now);
    gpu_timing::Mark(point);
}

// ---- small vector maths ----

XrVector3f Add(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f Sub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f Scale(XrVector3f a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float Length(XrVector3f a) { return std::sqrt(Dot(a, a)); }
XrVector3f Cross(XrVector3f a, XrVector3f b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

XrVector3f Rotate(XrQuaternionf q, XrVector3f v) {
    // v' = v + 2w(u x v) + 2(u x (u x v))
    XrVector3f u = {q.x, q.y, q.z};
    XrVector3f t = Scale(Cross(u, v), 2.0f);
    return Add(Add(v, Scale(t, q.w)), Cross(u, t));
}

XrQuaternionf Conjugate(XrQuaternionf q) { return {-q.x, -q.y, -q.z, q.w}; }

XrQuaternionf Normalized(XrQuaternionf q) {
    float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-6f) return {0, 0, 0, 1};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// ---- splitting ----

XrSwapchainSubImage HalfImage(const XrSwapchainSubImage& image, int eye) {
    XrSwapchainSubImage half = image;
    int halfWidth = image.imageRect.extent.width / 2;
    half.imageRect.extent.width = halfWidth;
    half.imageRect.offset.x = image.imageRect.offset.x + eye * halfWidth;
    return half;
}

// A screen of the same diagonal (the size the player chose in the game) at another aspect ratio.
XrExtent2Df SizeAtAspect(XrExtent2Df size, float aspect) {
    float diagonal = std::sqrt(size.width * size.width + size.height * size.height);
    float height = diagonal / std::sqrt(aspect * aspect + 1.0f);
    return {aspect * height, height};
}

float AspectOf(const XrSwapchainSubImage& image) {
    const XrExtent2Di& e = image.imageRect.extent;
    return e.height > 0 ? (float)e.width / (float)e.height : 1.0f;
}

// What each eye sees of the game's both-eyes quad, and how big its screen is.
struct EyeSource {
    XrSwapchainSubImage image[2];
    XrExtent2Df size;
};

// Side by side in the game plugin's image. A squeezed half is stretched back over the whole
// screen, so the quad keeps the game's size. A wide (or immersive) frame holds two full eye
// images, and the game plugin sized its quad for both side by side: twice too wide. (The size
// only matters for an immersive frame when it falls back to a screen.)
EyeSource HalvesOf(const XrCompositionLayerQuad& quad, FrameKind kind) {
    EyeSource source;
    source.image[0] = HalfImage(quad.subImage, 0);
    source.image[1] = HalfImage(quad.subImage, 1);
    bool fullEyes = kind == FrameKind::Wide || kind == FrameKind::Immersive;
    source.size = fullEyes ? SizeAtAspect(quad.size, AspectOf(source.image[0])) : quad.size;
    return source;
}

// The layer's own eye swapchains. The game plugin got one eye's image, so its quad usually has
// the right aspect already; it is recomputed anyway in case the plugin gave it another image.
EyeSource EyeSwapchainsFor(const XrCompositionLayerQuad& quad, const XrSwapchainSubImage own[2]) {
    EyeSource source;
    source.image[0] = own[0];
    source.image[1] = own[1];
    source.size = SizeAtAspect(quad.size, AspectOf(own[0]));
    return source;
}

// ---- the headset's eye views ----
//
// Where each eye is and what it sees (left, right), located once per frame that has a both-eyes
// quad, in that quad's space (the game's view space) at the frame's display time. A frame whose
// views the runtime can't locate (tracking lost) keeps the last ones: in view space the eyes
// don't move with the head. A new or destroyed session empties the cache.
struct EyeViews {
    XrFovf fov[2];
    XrPosef pose[2];
    bool valid;
};

EyeViews g_eyeViews = {};  // under g_mutex
std::atomic<uint64_t> g_screenClamps{0};

// Where the runtime says the eyes are at displayTime, in the given space.
bool LocateEyes(XrSession session, XrTime displayTime, XrSpace space, XrView located[2]) {
    if (!g_nextLocateViews) return false;
    XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                   displayTime, space};
    XrViewState viewState = {XR_TYPE_VIEW_STATE, nullptr, 0};
    located[0] = {XR_TYPE_VIEW, nullptr, {}, {}};
    located[1] = {XR_TYPE_VIEW, nullptr, {}, {}};
    uint32_t count = 0;
    XrResult result = g_nextLocateViews(session, &locateInfo, &viewState, 2, &count, located);
    const XrViewStateFlags needed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    return !XR_FAILED(result) && count == 2 && (viewState.viewStateFlags & needed) == needed;
}

const XrCompositionLayerQuad* BothEyesQuad(const XrCompositionLayerBaseHeader* layer) {
    if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_QUAD) return nullptr;
    auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
    return quad->eyeVisibility == XR_EYE_VISIBILITY_BOTH ? quad : nullptr;
}

// Locates the eyes in the space of the frame's first both-eyes quad, if it has one, and returns
// the cache. One xrLocateViews per frame at most.
EyeViews UpdateEyeViews(XrSession session, const XrFrameEndInfo* info) {
    const XrCompositionLayerQuad* quad = nullptr;
    for (uint32_t i = 0; i < info->layerCount && !quad; ++i) quad = BothEyesQuad(info->layers[i]);
    XrView located[2];
    bool fresh = quad && LocateEyes(session, info->displayTime, quad->space, located);
    if (fresh) {
        g_measuredIpd.store(Length(Sub(located[1].pose.position, located[0].pose.position)), std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (fresh) {
        for (int eye = 0; eye < 2; ++eye) {
            g_eyeViews.fov[eye] = located[eye].fov;
            g_eyeViews.pose[eye] = located[eye].pose;
        }
        g_eyeViews.valid = true;
    }
    return g_eyeViews;
}

void ClearEyeViews() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_eyeViews = {};
}

// The eye distance to move the two eye quads apart by: the headset's own (IPD) when known, so
// scenery at infinity in the image appears at infinity; otherwise the configured value.
float QuadSeparation(const EyeViews& eyes, const StereoSettings& s) {
    if (!s.autoIpd || !eyes.valid) return s.screenSeparation;
    float ipd = Length(Sub(eyes.pose[1].position, eyes.pose[0].position));
    return (ipd > 0.04f && ipd < 0.09f) ? ipd : s.screenSeparation;  // ignore implausible values
}

// ---- screen size limit ----

// The four planes through an eye that bound its view, as outward normals in eye space (the eye
// looks down -z, angles in radians, left and down negative): a point p is inside when
// Dot(n, p) <= 0, e.g. x <= tan(right) * -z.
void ViewPlanes(const XrFovf& fov, XrVector3f planes[4]) {
    planes[0] = {1.0f, 0.0f, std::tan(fov.angleRight)};
    planes[1] = {-1.0f, 0.0f, -std::tan(fov.angleLeft)};
    planes[2] = {0.0f, 1.0f, std::tan(fov.angleUp)};
    planes[3] = {0.0f, -1.0f, -std::tan(fov.angleDown)};
}

// The largest factor, at most 1, by which a flat screen (its centre, and half its width and
// height as vectors along its edges) can be scaled about its centre and still lie inside one
// eye's field of view. Inside means behind the four planes through the eye that bound its view;
// the screen is convex, so its corners decide, and each corner's distance to a plane changes
// linearly with the scale. A screen whose centre is outside the view can't be brought in by
// shrinking it, so it is left alone (1).
float FitScale(XrVector3f centre, XrVector3f halfWidth, XrVector3f halfHeight, const XrPosef& eye, const XrFovf& fov) {
    XrQuaternionf toEye = Conjugate(Normalized(eye.orientation));
    XrVector3f c = Rotate(toEye, Sub(centre, eye.position));
    XrVector3f u = Rotate(toEye, halfWidth);
    XrVector3f v = Rotate(toEye, halfHeight);
    XrVector3f planes[4];
    ViewPlanes(fov, planes);
    float scale = 1.0f;
    for (const XrVector3f& n : planes) {
        float atCentre = Dot(n, c);
        float perScale = std::fabs(Dot(n, u)) + std::fabs(Dot(n, v));  // the corner furthest out
        if (atCentre >= 0.0f) return 1.0f;
        if (atCentre + perScale > 0.0f) scale = std::fmin(scale, -atCentre / perScale);
    }
    return scale;
}

// How much a both-eyes screen of this size at this pose must shrink to fit the headset's view:
// the smallest FitScale over both eyes, each seeing the screen where the game put it (as in a
// mono frame) and centred in front of itself (as each eye's half of a split frame is shown).
// The plugin limits the game's setting by the same rule (ScreenSize.cs).
float ViewScale(const EyeViews& eyes, const XrPosef& pose, XrExtent2Df size) {
    if (!eyes.valid) return 1.0f;
    XrQuaternionf orientation = Normalized(pose.orientation);
    XrVector3f halfWidth = Rotate(orientation, {size.width * 0.5f, 0.0f, 0.0f});
    XrVector3f halfHeight = Rotate(orientation, {0.0f, size.height * 0.5f, 0.0f});
    XrVector3f headCenter = Scale(Add(eyes.pose[0].position, eyes.pose[1].position), 0.5f);
    float scale = 1.0f;
    for (int eye = 0; eye < 2; ++eye) {
        XrVector3f centred = Add(pose.position, Sub(eyes.pose[eye].position, headCenter));
        scale = std::fmin(scale, FitScale(pose.position, halfWidth, halfHeight, eyes.pose[eye], eyes.fov[eye]));
        scale = std::fmin(scale, FitScale(centred, halfWidth, halfHeight, eyes.pose[eye], eyes.fov[eye]));
    }
    return scale;
}

// ---- curved screen ----
//
// A screen curved into a section of a vertical cylinder (XR_KHR_composition_layer_cylinder).
// The curve c (0..1, LS3D_SetScreenCurve) sets the radius: r = d / c, where d is the screen's
// distance from the head (the origin of the game's view space) along the screen's normal. At
// c = 1 the cylinder's axis runs through the head; as c goes to 0 the radius grows without
// bound and the section becomes the flat screen. The axis is the screen's own vertical axis (a
// tilted screen gives a tilted cylinder), r in front of the screen, so the screen's centre stays
// where the game put it.
//
// The section keeps the flat screen's horizontal field of view as seen from the head: its edges
// are seen in the same directions as the flat screen's. With w the flat screen's width and
// phi = atan(w / 2d) the flat screen's half angle from the head, the section's half angle about
// the axis is
//     alpha = phi + asin((c - 1) * sin(phi))
// (an edge at alpha about the axis is r * (sin alpha, 1 - cos alpha) from the screen's centre;
// seen from the head, d in front of the centre, it must lie at phi: r sin alpha =
// tan(phi) (d - r + r cos alpha), i.e. sin(alpha - phi) = (d - r) / r * sin(phi)). At c = 1,
// alpha = phi. The image keeps its aspect ratio (aspectRatio = w / h), so the section is
// 2 r alpha long around the arc and 2 r alpha h / w high: at strong curves a little smaller than
// the flat screen, whose edges are further away than its centre.
struct CurvedScreen {
    XrPosef pose;      // the cylinder's centre, on its axis (the pose's y axis), the section at -z
    float radius;
    float halfAngle;   // alpha, radians
    float halfHeight;  // metres
    float aspectRatio; // the image's width / height as shown
};

const float kMinCurve = 0.001f;           // below this the screen stays flat (a radius over 1 km)
const float kMinScreenDistance = 0.05f;   // a screen nearer the head (or behind it) stays flat

// The cylinder that replaces a flat screen of this size at this pose; false when the screen stays
// flat (no curve, an empty screen, or one not in front of the head).
bool CurveScreen(const XrPosef& pose, XrExtent2Df size, float curve, CurvedScreen& out) {
    if (curve < kMinCurve || size.width <= 0.0f || size.height <= 0.0f) return false;
    XrQuaternionf orientation = Normalized(pose.orientation);
    XrVector3f front = Rotate(orientation, {0.0f, 0.0f, 1.0f});  // the screen's normal, towards the head
    float distance = -Dot(pose.position, front);
    if (distance < kMinScreenDistance) return false;
    double phi = std::atan(0.5 * size.width / distance);
    double alpha = phi + std::asin((curve - 1.0) * std::sin(phi));
    out.radius = distance / curve;
    out.halfAngle = (float)alpha;
    out.aspectRatio = size.width / size.height;
    out.halfHeight = (float)(out.radius * alpha / out.aspectRatio);
    out.pose.orientation = orientation;
    out.pose.position = Add(pose.position, Scale(front, out.radius));
    return true;
}

const float kPi = 3.14159265f;

// The largest value of a sin(b) - c cos(b) over |b| <= halfAngle: a sinusoid, R sin(b - psi) with
// psi = atan2(c, a), so either its peak R (at b = psi + pi/2) lies in the range or an end decides.
float ArcMax(float a, float c, float halfAngle) {
    float peak = std::atan2(c, a) + 0.5f * kPi;
    if (peak > kPi) peak -= 2.0f * kPi;
    if (std::fabs(peak) <= halfAngle) return std::sqrt(a * a + c * c);
    float s = std::sin(halfAngle), k = std::cos(halfAngle);
    return std::fmax(a * s - c * k, -a * s - c * k);
}

// Whether a curved screen, moved by offset, lies inside one eye's field of view (behind the
// planes of ViewPlanes). A surface point is axis + r sin(b) x - r cos(b) z + t y with |b| <= alpha
// and |t| <= the half height, so its distance to a plane is largest at the top or the bottom of
// the section and, along the arc, at ArcMax: exact, with no sampling. A screen whose centre is
// outside the view is let through, as FitScale leaves it alone.
bool CurvedFits(const CurvedScreen& screen, XrVector3f offset, const XrPosef& eye, const XrFovf& fov) {
    XrQuaternionf toEye = Conjugate(Normalized(eye.orientation));
    XrVector3f axis = Rotate(toEye, Sub(Add(screen.pose.position, offset), eye.position));
    XrVector3f x = Rotate(toEye, Rotate(screen.pose.orientation, {1.0f, 0.0f, 0.0f}));
    XrVector3f y = Rotate(toEye, Rotate(screen.pose.orientation, {0.0f, 1.0f, 0.0f}));
    XrVector3f z = Rotate(toEye, Rotate(screen.pose.orientation, {0.0f, 0.0f, 1.0f}));
    XrVector3f centre = Sub(axis, Scale(z, screen.radius));
    XrVector3f planes[4];
    ViewPlanes(fov, planes);
    for (const XrVector3f& n : planes) {
        if (Dot(n, centre) >= 0.0f) return true;
    }
    for (const XrVector3f& n : planes) {
        float furthest = Dot(n, axis) + std::fabs(Dot(n, y)) * screen.halfHeight +
                         screen.radius * ArcMax(Dot(n, x), Dot(n, z), screen.halfAngle);
        if (furthest > 0.0f) return false;
    }
    return true;
}

// Whether a flat screen of this size, curved, fits both eyes' views in ViewScale's two placements.
bool CurvedScreenFits(const EyeViews& eyes, const XrPosef& pose, XrExtent2Df size, float curve) {
    CurvedScreen screen;
    if (!CurveScreen(pose, size, curve, screen)) return true;  // empty: nothing to fit
    XrVector3f headCenter = Scale(Add(eyes.pose[0].position, eyes.pose[1].position), 0.5f);
    for (int eye = 0; eye < 2; ++eye) {
        if (!CurvedFits(screen, {0.0f, 0.0f, 0.0f}, eyes.pose[eye], eyes.fov[eye])) return false;
        if (!CurvedFits(screen, Sub(eyes.pose[eye].position, headCenter), eyes.pose[eye], eyes.fov[eye])) return false;
    }
    return true;
}

// ViewScale for the curved screen. Scaling the flat size changes the section's angle and height
// but not the radius, so the fit isn't linear in the scale; it only grows with it (alpha grows
// with phi), so bisection finds the largest fitting scale (to 1e-7). Only a screen that doesn't
// fit as it is gets searched.
float CurvedViewScale(const EyeViews& eyes, const XrPosef& pose, XrExtent2Df size, float curve) {
    if (CurvedScreenFits(eyes, pose, size, curve)) return 1.0f;
    float fits = 0.0f, fails = 1.0f;
    for (int i = 0; i < 24; ++i) {
        float mid = 0.5f * (fits + fails);
        if (CurvedScreenFits(eyes, pose, {size.width * mid, size.height * mid}, curve)) fits = mid;
        else fails = mid;
    }
    return fits;
}

// The plugin's limit is in whole degrees below the exact one, so a screen at the limit never
// needs shrinking; rounding must not count as a clamp either.
const float kFitTolerance = 0.9999f;

// Shrinks size, keeping its aspect, if the screen (flat, or curved when it will be shown curved)
// would reach past the headset's view.
bool ClampToView(const EyeViews& eyes, const XrPosef& pose, XrExtent2Df& size, float curve) {
    if (!eyes.valid) return false;
    CurvedScreen screen;
    float scale = CurveScreen(pose, size, curve, screen) ? CurvedViewScale(eyes, pose, size, curve) : ViewScale(eyes, pose, size);
    if (scale >= kFitTolerance) return false;
    size.width *= scale;
    size.height *= scale;
    return true;
}

// The curve screens are shown with: the plugin's, if the runtime can show cylinder layers.
float ScreenCurve() {
    return g_cylinderEnabled.load(std::memory_order_relaxed) ? g_screenCurve.load(std::memory_order_relaxed) : 0.0f;
}

void SplitAsQuads(const XrCompositionLayerQuad& quad, const EyeSource& source, float separation,
                  XrCompositionLayerQuad out[2]) {
    XrQuaternionf orientation = Normalized(quad.pose.orientation);
    for (int eye = 0; eye < 2; ++eye) {
        XrCompositionLayerQuad q = quad;
        q.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        q.subImage = source.image[eye];
        q.size = source.size;
        float side = eye == 0 ? -0.5f : 0.5f;
        q.pose.position = Add(quad.pose.position, Rotate(orientation, {side * separation, 0.0f, 0.0f}));
        out[eye] = q;
    }
}

// A cylinder layer showing image on the curved screen, with the game quad's flags and space.
XrCompositionLayerCylinderKHR CylinderLayer(const XrCompositionLayerQuad& quad, const XrSwapchainSubImage& image,
                                            const CurvedScreen& screen, XrEyeVisibility visibility) {
    XrCompositionLayerCylinderKHR c;
    c.type = XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR;
    c.next = nullptr;
    c.layerFlags = quad.layerFlags;
    c.space = quad.space;
    c.eyeVisibility = visibility;
    c.subImage = image;
    c.pose = screen.pose;
    c.radius = screen.radius;
    c.centralAngle = 2.0f * screen.halfAngle;
    c.aspectRatio = screen.aspectRatio;
    return c;
}

// Where each eye's screen goes relative to where the game put it, so that content without
// disparity in the two images appears at infinity: in quad mode apart by the separation along the
// screen's own x axis (as SplitAsQuads moves the eye quads); in projection mode by each eye's own
// offset from the head centre (where SplitAsProjection puts each eye's screen), when known.
void EyeScreenOffsets(const XrCompositionLayerQuad& quad, const EyeViews& eyes, const StereoSettings& s, XrVector3f out[2]) {
    if (s.mode == SplitMode::Projection && eyes.valid) {
        XrVector3f headCenter = Scale(Add(eyes.pose[0].position, eyes.pose[1].position), 0.5f);
        for (int eye = 0; eye < 2; ++eye) out[eye] = Sub(eyes.pose[eye].position, headCenter);
        return;
    }
    float separation = QuadSeparation(eyes, s);
    XrQuaternionf orientation = Normalized(quad.pose.orientation);
    out[0] = Rotate(orientation, {-0.5f * separation, 0.0f, 0.0f});
    out[1] = Rotate(orientation, {0.5f * separation, 0.0f, 0.0f});
}

// The curved counterpart of SplitAsQuads: the same cylinder for each eye, moved by that eye's
// offset, so the stereo depth is the flat screen's (with each eye at its cylinder's axis at full
// curve, content without disparity is at infinity wherever it is on the screen).
void SplitAsCylinders(const XrCompositionLayerQuad& quad, const EyeSource& source, const CurvedScreen& screen,
                      const XrVector3f offsets[2], XrCompositionLayerCylinderKHR out[2]) {
    for (int eye = 0; eye < 2; ++eye) {
        out[eye] = CylinderLayer(quad, source.image[eye], screen, eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT);
        out[eye].pose.position = Add(screen.pose.position, offsets[eye]);
    }
}

bool SplitAsProjection(const EyeViews& eyes, const XrCompositionLayerQuad& quad, const EyeSource& source,
                       XrCompositionLayerProjection* projection, XrCompositionLayerProjectionView views[2]) {
    if (!eyes.valid) return false;

    // Both eyes look at the same virtual screen as seen from between the eyes, each from its
    // own position. Content with no disparity in the image (infinitely far away) then lands
    // straight ahead of each eye: at infinity, with the player's real eye distance.
    XrQuaternionf orientation = Normalized(quad.pose.orientation);
    XrVector3f headCenter = Scale(Add(eyes.pose[0].position, eyes.pose[1].position), 0.5f);
    XrVector3f eyeInQuad = Rotate(Conjugate(orientation), Sub(headCenter, quad.pose.position));
    if (eyeInQuad.z < 0.01f) return false;  // behind or inside the screen plane

    float halfW = source.size.width * 0.5f;
    float halfH = source.size.height * 0.5f;
    XrFovf fov;
    fov.angleLeft = std::atan((-halfW - eyeInQuad.x) / eyeInQuad.z);
    fov.angleRight = std::atan((halfW - eyeInQuad.x) / eyeInQuad.z);
    fov.angleDown = std::atan((-halfH - eyeInQuad.y) / eyeInQuad.z);
    fov.angleUp = std::atan((halfH - eyeInQuad.y) / eyeInQuad.z);

    for (int eye = 0; eye < 2; ++eye) {
        XrCompositionLayerProjectionView& v = views[eye];
        v.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        v.next = nullptr;
        v.pose.orientation = orientation;
        v.pose.position = eyes.pose[eye].position;
        v.fov = fov;
        v.subImage = source.image[eye];
    }
    projection->type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    projection->next = nullptr;
    projection->layerFlags = quad.layerFlags;
    projection->space = quad.space;
    projection->viewCount = 2;
    projection->views = views;
    return true;
}

// An immersive frame: each eye's image was rendered with exactly that eye's field of view from
// that eye's position, so it is shown with the located view itself. The layer lives in the game
// quad's space, the head's view space, so the image moves with the head (head-locked).
bool SplitAsImmersive(const EyeViews& eyes, const XrCompositionLayerQuad& quad, const EyeSource& source,
                      XrCompositionLayerProjection* projection, XrCompositionLayerProjectionView views[2]) {
    if (!eyes.valid) return false;
    for (int eye = 0; eye < 2; ++eye) {
        XrCompositionLayerProjectionView& v = views[eye];
        v.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        v.next = nullptr;
        v.pose = eyes.pose[eye];
        v.fov = eyes.fov[eye];
        v.subImage = source.image[eye];
    }
    projection->type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    projection->next = nullptr;
    projection->layerFlags = quad.layerFlags;
    projection->space = quad.space;
    projection->viewCount = 2;
    projection->views = views;
    return true;
}

double Degrees(float radians) { return radians * 57.29577951308232; }

// Into a caller's string, whose capacity is kept from frame to frame: xrEndFrame runs this every
// frame on the render thread and must not allocate.
void DescribeLayers(const XrCompositionLayerBaseHeader* const* layers, uint32_t count, std::string& text) {
    text.clear();
    char buf[160];
    for (uint32_t i = 0; i < count; ++i) {
        const XrCompositionLayerBaseHeader* layer = layers[i];
        if (!layer) continue;
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
            std::snprintf(buf, sizeof(buf), "[quad eyes=%d rect=%dx%d size=%.3fx%.3fm z=%.2f]", (int)q->eyeVisibility,
                          q->subImage.imageRect.extent.width, q->subImage.imageRect.extent.height, q->size.width,
                          q->size.height, q->pose.position.z);
        } else if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION &&
                   reinterpret_cast<const XrCompositionLayerProjection*>(layer)->viewCount > 0) {
            // The left eye's view: its image size and field of view in degrees (left, right, up, down).
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            const XrCompositionLayerProjectionView& v = p->views[0];
            std::snprintf(buf, sizeof(buf), "[projection views=%u rect=%dx%d fov=%.1f/%.1f/%.1f/%.1f]", p->viewCount,
                          v.subImage.imageRect.extent.width, v.subImage.imageRect.extent.height, Degrees(v.fov.angleLeft),
                          Degrees(v.fov.angleRight), Degrees(v.fov.angleUp), Degrees(v.fov.angleDown));
        } else if (layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            auto* c = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer);
            std::snprintf(buf, sizeof(buf), "[cylinder eyes=%d rect=%dx%d r=%.2fm angle=%.1f aspect=%.2f]", (int)c->eyeVisibility,
                          c->subImage.imageRect.extent.width, c->subImage.imageRect.extent.height, c->radius,
                          Degrees(c->centralAngle), c->aspectRatio);
        } else {
            std::snprintf(buf, sizeof(buf), "[type %d]", (int)layer->type);
        }
        text += buf;
    }
    if (text.empty()) text = "[no layers]";
}

// The status line says what the game submitted and, for frames the layer changed, what it
// showed instead; it changes only when either does.
void PublishStatus(const std::string& signature) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (signature == g_lastSignature) return;
    g_lastSignature = signature;
    g_status = "Game submits " + signature;
}

// The runtime's xrEndFrame, timed: the compositor's back-pressure blocks the render thread here.
XrResult NextEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    int64_t start = QpcNow();
    XrResult result = g_nextEndFrame(session, frameEndInfo);
    Accumulate(g_blockedEndFrameNs, QpcToNs(QpcNow() - start));
    return result;
}

// Layers handed to the runtime in place of the game's. They live until the next frame on this
// thread (the runtime only reads them during xrEndFrame) and keep their capacity, so xrEndFrame
// doesn't allocate once the first frames have sized them.
struct FrameStorage {
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    std::vector<XrCompositionLayerQuad> quads;
    std::vector<XrCompositionLayerCylinderKHR> cylinders;
    std::vector<XrCompositionLayerProjection> projections;
    std::vector<XrCompositionLayerProjectionView> views;
};

// This thread's storage, emptied, with room for n game layers each split in two: reserved up
// front so pointers into the vectors stay valid while they are filled.
FrameStorage& EmptyStorage(uint32_t n) {
    thread_local FrameStorage storage;
    storage.layers.clear();
    storage.quads.clear();
    storage.cylinders.clear();
    storage.projections.clear();
    storage.views.clear();
    storage.layers.reserve(n * 2);
    storage.quads.reserve(n * 2);
    storage.cylinders.reserve(n * 2);
    storage.projections.reserve(n);
    storage.views.reserve(n * 2);
    return storage;
}

XrResult EndFrameWith(XrSession session, const XrFrameEndInfo* frameEndInfo,
                      const std::vector<const XrCompositionLayerBaseHeader*>& layers) {
    XrFrameEndInfo modified = *frameEndInfo;
    modified.layerCount = (uint32_t)layers.size();
    modified.layers = layers.data();
    return NextEndFrame(session, &modified);
}

// Adds what the layer shows instead of the game's layers to the status signature.
void AppendShown(const FrameStorage& f, std::string& signature) {
    thread_local std::string shown;
    DescribeLayers(f.layers.data(), (uint32_t)f.layers.size(), shown);
    signature += " -> shown as ";
    signature += shown;
}

// A frame shown as the game plugin submitted it, except that each both-eyes screen is shrunk to
// fit if it would reach past the headset's view, and curved with a screen curve (in copies: the
// game's layers are const). Also publishes the status.
XrResult EndUnsplitFrame(XrSession session, const XrFrameEndInfo* frameEndInfo, const EyeViews& eyes, float curve,
                         std::string& signature) {
    if (!eyes.valid && curve < kMinCurve) {
        PublishStatus(signature);
        return NextEndFrame(session, frameEndInfo);
    }
    FrameStorage& f = EmptyStorage(frameEndInfo->layerCount);
    bool clamped = false, curved = false;
    for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = frameEndInfo->layers[i];
        if (const XrCompositionLayerQuad* quad = BothEyesQuad(layer)) {
            XrCompositionLayerQuad copy = *quad;
            bool shrunk = ClampToView(eyes, copy.pose, copy.size, curve);
            clamped |= shrunk;
            CurvedScreen screen;
            if (CurveScreen(copy.pose, copy.size, curve, screen)) {
                f.cylinders.push_back(CylinderLayer(copy, copy.subImage, screen, XR_EYE_VISIBILITY_BOTH));
                layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.cylinders.back());
                curved = true;
            } else if (shrunk) {
                f.quads.push_back(copy);
                layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.quads.back());
            }
        }
        f.layers.push_back(layer);
    }
    if (curved) AppendShown(f, signature);  // a shrunk flat screen keeps the game's status, as before
    PublishStatus(signature);
    if (clamped) Accumulate(g_screenClamps, 1);
    if (!clamped && !curved) return NextEndFrame(session, frameEndInfo);
    return EndFrameWith(session, frameEndInfo, f.layers);
}

XrResult XRAPI_CALL Hook_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    if (!g_nextEndFrame) return XR_ERROR_RUNTIME_FAILURE;
    g_submitPending.store(false, std::memory_order_relaxed);
    if (!frameEndInfo || frameEndInfo->layerCount == 0 || !frameEndInfo->layers) {
        g_framesEmpty.fetch_add(1, std::memory_order_relaxed);
        return NextEndFrame(session, frameEndInfo);
    }
    g_framesSeen.fetch_add(1, std::memory_order_relaxed);

    thread_local std::string signature;
    DescribeLayers(frameEndInfo->layers, frameEndInfo->layerCount, signature);

    // Before any split, mono frames too: the plugin's screen size limit needs the views while menus show.
    EyeViews eyes = UpdateEyeViews(session, frameEndInfo);

    FrameKind kind = (FrameKind)g_nextFrameKind.load(std::memory_order_acquire);
    XrSwapchainSubImage own[2] = {};
    if (UsesEyeSwapchains(kind) && !eye_swapchains::CurrentImages(own)) {
        // No eye images (the first frame, or the eye swapchains failed): both eyes see the one
        // eye image the plugin gave the game plugin, which beats a black screen.
        Accumulate(g_eyeSwapchainFallbacks, 1);
        kind = FrameKind::Mono;
    }
    float curve = ScreenCurve();
    if (kind == FrameKind::Mono) return EndUnsplitFrame(session, frameEndInfo, eyes, curve, signature);
    StereoSettings s = SnapshotSettings();
    bool immersive = IsImmersive(kind);

    uint32_t n = frameEndInfo->layerCount;
    FrameStorage& f = EmptyStorage(n);
    bool split = false, clamped = false, shownImmersive = false;
    for (uint32_t i = 0; i < n; ++i) {
        const XrCompositionLayerBaseHeader* layer = frameEndInfo->layers[i];
        const XrCompositionLayerQuad* quad = BothEyesQuad(layer);
        if (quad && quad->subImage.imageRect.extent.width >= 2) {
            EyeSource source = UsesEyeSwapchains(kind) ? EyeSwapchainsFor(*quad, own) : HalvesOf(*quad, kind);
            // A curved screen is a cylinder per eye in either split mode (EyeScreenOffsets).
            CurvedScreen screen;
            bool curved = CurveScreen(quad->pose, source.size, curve, screen);
            // An immersive frame has no screen to limit unless it falls back to one (below).
            if (!immersive) clamped |= ClampToView(eyes, quad->pose, source.size, curve);
            if (immersive || (s.mode == SplitMode::Projection && !curved)) {
                f.projections.emplace_back();
                f.views.emplace_back();
                f.views.emplace_back();
                XrCompositionLayerProjectionView* eyeViews = &f.views[f.views.size() - 2];
                bool projected = immersive ? SplitAsImmersive(eyes, *quad, source, &f.projections.back(), eyeViews)
                                           : SplitAsProjection(eyes, *quad, source, &f.projections.back(), eyeViews);
                if (projected) {
                    f.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.projections.back()));
                    split = true;
                    shownImmersive |= immersive;
                    continue;
                }
                f.projections.pop_back();
                f.views.pop_back();
                f.views.pop_back();
                g_projectionFallbacks.fetch_add(1, std::memory_order_relaxed);
            }
            // A screen per eye: quad mode, a curved screen, or a projection without eye views this session.
            if (immersive) clamped |= ClampToView(eyes, quad->pose, source.size, curve);
            if (curved && CurveScreen(quad->pose, source.size, curve, screen)) {  // at the size after the clamp
                XrVector3f offsets[2];
                EyeScreenOffsets(*quad, eyes, s, offsets);
                XrCompositionLayerCylinderKHR eyeCylinders[2];
                SplitAsCylinders(*quad, source, screen, offsets, eyeCylinders);
                f.cylinders.push_back(eyeCylinders[0]);
                f.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.cylinders.back()));
                f.cylinders.push_back(eyeCylinders[1]);
                f.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.cylinders.back()));
                split = true;
                continue;
            }
            XrCompositionLayerQuad eyeQuads[2];
            SplitAsQuads(*quad, source, QuadSeparation(eyes, s), eyeQuads);
            f.quads.push_back(eyeQuads[0]);
            f.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.quads.back()));
            f.quads.push_back(eyeQuads[1]);
            f.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&f.quads.back()));
            split = true;
            continue;
        }
        f.layers.push_back(layer);
    }
    if (!split) return EndUnsplitFrame(session, frameEndInfo, eyes, curve, signature);

    AppendShown(f, signature);
    PublishStatus(signature);

    g_framesSplit.fetch_add(1, std::memory_order_relaxed);
    if (UsesEyeSwapchains(kind)) Accumulate(g_eyeSwapchainFrames, 1);
    if (shownImmersive) Accumulate(g_immersiveFrames, 1);
    if (clamped) Accumulate(g_screenClamps, 1);
    return EndFrameWith(session, frameEndInfo, f.layers);
}

// Timed too: the runtime holds the game plugin's frame thread here until the next frame is due.
XrResult XRAPI_CALL Hook_xrWaitFrame(XrSession session, const XrFrameWaitInfo* frameWaitInfo, XrFrameState* frameState) {
    if (!g_nextWaitFrame) return XR_ERROR_RUNTIME_FAILURE;
    int64_t start = QpcNow();
    XrResult result = g_nextWaitFrame(session, frameWaitInfo, frameState);
    Accumulate(g_blockedWaitFrameNs, QpcToNs(QpcNow() - start));
    if (!XR_FAILED(result) && frameState) CountDisplayFrame(session, *frameState);
    return result;
}

// The game plugin waits here with an infinite timeout before copying its frame in, so a slow
// compositor shows up as render thread time spent in this call.
XrResult XRAPI_CALL Hook_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo) {
    if (!g_nextWaitSwapchainImage) return XR_ERROR_RUNTIME_FAILURE;
    int64_t start = QpcNow();
    XrResult result = g_nextWaitSwapchainImage(swapchain, waitInfo);
    Accumulate(g_blockedWaitImageNs, QpcToNs(QpcNow() - start));
    return result;
}

// The runtime's recommended image size per eye for the session's headset, which already includes
// the runtime's own resolution setting (SteamVR's supersampling). The game plugin never asks
// (it only shows a quad); the plugin sizes immersive eye images from it. The larger of the two
// eyes, in case they differ.
void RecordRecommendedSize(XrInstance instance, XrSystemId system) {
    g_recommendedWidth.store(0);
    g_recommendedHeight.store(0);
    if (!g_nextEnumerateViewConfigurationViews) return;
    XrViewConfigurationView views[2] = {};
    for (XrViewConfigurationView& v : views) v.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    uint32_t count = 0;
    XrResult result = g_nextEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                            &count, views);
    if (XR_FAILED(result) || count != 2) return;
    uint32_t width = views[0].recommendedImageRectWidth > views[1].recommendedImageRectWidth ? views[0].recommendedImageRectWidth
                                                                                              : views[1].recommendedImageRectWidth;
    uint32_t height = views[0].recommendedImageRectHeight > views[1].recommendedImageRectHeight ? views[0].recommendedImageRectHeight
                                                                                                 : views[1].recommendedImageRectHeight;
    if (width == 0 || height == 0 || width > 65536 || height > 65536) return;  // nonsense from the runtime
    g_recommendedWidth.store((int32_t)width);
    g_recommendedHeight.store((int32_t)height);
}

// The eye swapchains and the GPU timing need the session's Direct3D 11 device, from its graphics
// binding; a new session may run at another refresh rate, and has its eye views located anew.
XrResult XRAPI_CALL Hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session) {
    if (!g_nextCreateSession) return XR_ERROR_RUNTIME_FAILURE;
    XrResult result = g_nextCreateSession(instance, createInfo, session);
    if (XR_FAILED(result)) return result;
    g_refreshStale.store(true, std::memory_order_relaxed);
    ClearEyeViews();  // another session may be another headset
    if (createInfo && session) {
        RecordRecommendedSize(instance, createInfo->systemId);
        eye_swapchains::OnSessionCreated(*session, createInfo->next);
        gpu_timing::OnSessionCreated(*session, createInfo->next);
    }
    return result;
}

XrResult XRAPI_CALL Hook_xrDestroySession(XrSession session) {
    if (!g_nextDestroySession) return XR_ERROR_RUNTIME_FAILURE;
    eye_swapchains::OnSessionDestroying(session);
    gpu_timing::OnSessionDestroying(session);
    ClearEyeViews();
    g_recommendedWidth.store(0);
    g_recommendedHeight.store(0);
    return g_nextDestroySession(session);
}

// Only the game plugin creates swapchains through this hook (the layer calls the runtime
// directly), so this is the game's format.
XrResult XRAPI_CALL Hook_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* createInfo,
                                           XrSwapchain* swapchain) {
    if (!g_nextCreateSwapchain) return XR_ERROR_RUNTIME_FAILURE;
    XrResult result = g_nextCreateSwapchain(session, createInfo, swapchain);
    if (!XR_FAILED(result) && createInfo) eye_swapchains::OnGameSwapchainCreated(createInfo->format);
    return result;
}

// The runtime's function of that name, or nullptr if it has none.
template <typename Fn>
void ResolveNext(XrInstance instance, const char* name, Fn& next) {
    PFN_xrVoidFunction fn = nullptr;
    next = XR_FAILED(g_nextGetInstanceProcAddr(instance, name, &fn)) ? nullptr : reinterpret_cast<Fn>(fn);
}

void ResolveRuntimeFunctions(XrInstance instance) {
    ResolveNext(instance, "xrEndFrame", g_nextEndFrame);
    ResolveNext(instance, "xrLocateViews", g_nextLocateViews);
    ResolveNext(instance, "xrEnumerateViewConfigurationViews", g_nextEnumerateViewConfigurationViews);
    ResolveNext(instance, "xrWaitFrame", g_nextWaitFrame);
    ResolveNext(instance, "xrWaitSwapchainImage", g_nextWaitSwapchainImage);
    ResolveNext(instance, "xrCreateSession", g_nextCreateSession);
    ResolveNext(instance, "xrDestroySession", g_nextDestroySession);
    ResolveNext(instance, "xrCreateSwapchain", g_nextCreateSwapchain);
    ResolveNext(instance, "xrDestroySwapchain", g_nextDestroySwapchain);
    ResolveNext(instance, "xrEnumerateSwapchainImages", g_nextEnumerateSwapchainImages);
    ResolveNext(instance, "xrAcquireSwapchainImage", g_nextAcquireSwapchainImage);
    ResolveNext(instance, "xrReleaseSwapchainImage", g_nextReleaseSwapchainImage);
    // Waits go through the timed hook, so the eye swapchains' waits count as blocked time too.
    eye_swapchains::SetRuntime({g_nextCreateSwapchain, g_nextDestroySwapchain, g_nextEnumerateSwapchainImages,
                                g_nextAcquireSwapchainImage, g_nextWaitSwapchainImage ? &Hook_xrWaitSwapchainImage : nullptr,
                                g_nextReleaseSwapchainImage});
}

// The layer's hook for a function, offered only when the runtime has the function it forwards to.
PFN_xrVoidFunction HookFor(const char* name) {
    struct Hook {
        const char* name;
        PFN_xrVoidFunction hook;
        bool available;
    };
    const Hook hooks[] = {
        {"xrEndFrame", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrEndFrame), g_nextEndFrame != nullptr},
        {"xrWaitFrame", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrWaitFrame), g_nextWaitFrame != nullptr},
        {"xrWaitSwapchainImage", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrWaitSwapchainImage),
         g_nextWaitSwapchainImage != nullptr},
        {"xrCreateSession", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrCreateSession), g_nextCreateSession != nullptr},
        {"xrDestroySession", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrDestroySession), g_nextDestroySession != nullptr},
        {"xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrCreateSwapchain),
         g_nextCreateSwapchain != nullptr},
    };
    for (const Hook& h : hooks) {
        if (h.available && std::strcmp(name, h.name) == 0) return h.hook;
    }
    return nullptr;
}

XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

// Extensions the layer adds to the game's instance when the runtime has them. The game plugin
// never sees them asked for and ignores them:
//   * XR_FB_display_refresh_rate, for the headset's refresh rate (UpdateRefreshPeriod): two
//     functions and an event for refresh changes;
//   * XR_KHR_composition_layer_cylinder, for the curved screen: only a layer type.
enum OptionalExtension { kRefreshRate = 0, kCylinder = 1, kOptionalCount = 2 };
const char* const kOptionalExtensions[kOptionalCount] = {"XR_FB_display_refresh_rate", "XR_KHR_composition_layer_cylinder"};

bool Enables(const XrInstanceCreateInfo* info, const char* extension) {
    for (uint32_t i = 0; info && info->enabledExtensionNames && i < info->enabledExtensionCount; ++i) {
        if (info->enabledExtensionNames[i] && std::strcmp(info->enabledExtensionNames[i], extension) == 0) return true;
    }
    return false;
}

// Creates the game's instance with the optional extensions the game didn't ask for added. A
// runtime refuses an instance asking for an extension it lacks, so the attempts are: all of them,
// then (with more than one) each alone, then exactly what the game asked for. enabled[e] says
// whether the instance has extension e.
XrResult CreateInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* forward,
                        PFN_xrCreateApiLayerInstance next, XrInstance* instance, bool enabled[kOptionalCount]) {
    unsigned missing = 0;
    int missingCount = 0;
    for (int e = 0; e < kOptionalCount; ++e) {
        enabled[e] = Enables(info, kOptionalExtensions[e]);
        if (info && !enabled[e]) {
            missing |= 1u << e;
            ++missingCount;
        }
    }
    unsigned attempts[1 + kOptionalCount];
    int attemptCount = 0;
    if (missing != 0) attempts[attemptCount++] = missing;
    for (int e = 0; e < kOptionalCount && missingCount > 1; ++e) {
        if (missing & (1u << e)) attempts[attemptCount++] = 1u << e;
    }
    for (int a = 0; a < attemptCount; ++a) {
        std::vector<const char*> names(info->enabledExtensionNames, info->enabledExtensionNames + info->enabledExtensionCount);
        for (int e = 0; e < kOptionalCount; ++e) {
            if (attempts[a] & (1u << e)) names.push_back(kOptionalExtensions[e]);
        }
        XrInstanceCreateInfo extended = *info;
        extended.enabledExtensionCount = (uint32_t)names.size();
        extended.enabledExtensionNames = names.data();
        XrResult result = next(&extended, forward, instance);
        if (XR_FAILED(result)) continue;
        for (int e = 0; e < kOptionalCount; ++e) enabled[e] = enabled[e] || (attempts[a] & (1u << e)) != 0;
        return result;
    }
    return next(info, forward, instance);
}

XrResult XRAPI_CALL Layer_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                   const XrApiLayerCreateInfo* apiLayerInfo, XrInstance* instance) {
    if (!apiLayerInfo || !apiLayerInfo->nextInfo || !instance) return XR_ERROR_INITIALIZATION_FAILED;
    XrApiLayerNextInfo* nextInfo = apiLayerInfo->nextInfo;
    if (std::strcmp(nextInfo->layerName, kLayerName) != 0 || !nextInfo->nextCreateApiLayerInstance ||
        !nextInfo->nextGetInstanceProcAddr) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    XrApiLayerCreateInfo forward = *apiLayerInfo;
    forward.nextInfo = nextInfo->next;
    bool enabled[kOptionalCount] = {};
    XrResult result = CreateInstance(info, &forward, nextInfo->nextCreateApiLayerInstance, instance, enabled);
    if (XR_FAILED(result)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "Creating the OpenXR instance failed (XrResult %d).", (int)result);
        SetStatus(buf);
        return result;
    }

    g_nextGetInstanceProcAddr = nextInfo->nextGetInstanceProcAddr;
    ResolveRuntimeFunctions(*instance);
    // Without the extension enabled the runtime may still hand the function out, but calling it is invalid.
    g_nextGetDisplayRefreshRate = nullptr;
    if (enabled[kRefreshRate]) ResolveNext(*instance, "xrGetDisplayRefreshRateFB", g_nextGetDisplayRefreshRate);
    g_cylinderEnabled.store(enabled[kCylinder]);  // without it, screens stay flat whatever the curve
    g_active.store(g_nextEndFrame ? 1 : 0);
    SetStatus(g_nextEndFrame ? "OpenXR instance created; waiting for frames."
                             : "The runtime returned no xrEndFrame; stereo is unavailable.");
    return result;
}

XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&Layer_xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (PFN_xrVoidFunction hook = HookFor(name)) {
        *function = hook;
        return XR_SUCCESS;
    }
    if (!g_nextGetInstanceProcAddr) {
        *function = nullptr;
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    return g_nextGetInstanceProcAddr(instance, name, function);
}

}  // namespace

// ---- entry point for the OpenXR loader ----

LS3D_EXPORT XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                   const char* layerName,
                                                                   XrNegotiateApiLayerRequest* request) {
    if (!loaderInfo || !request || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo) ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
        request->structSize != sizeof(XrNegotiateApiLayerRequest)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    if (layerName && std::strcmp(layerName, kLayerName) != 0) return XR_ERROR_INITIALIZATION_FAILED;
    if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    XrVersion apiVersion = XR_MAKE_VERSION(1, 0, 0);
    if (apiVersion < loaderInfo->minApiVersion) apiVersion = loaderInfo->minApiVersion;
    if (apiVersion > loaderInfo->maxApiVersion) apiVersion = loaderInfo->maxApiVersion;

    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = apiVersion;
    request->getInstanceProcAddr = &Layer_xrGetInstanceProcAddr;
    request->createApiLayerInstance = &Layer_xrCreateApiLayerInstance;
    SetStatus("Layer negotiated with the OpenXR loader.");
    return XR_SUCCESS;
}

// ---- control surface for the BepInEx plugin ----

// 1 once an OpenXR instance was created through this layer (xrEndFrame is hooked).
LS3D_EXPORT int LS3D_IsActive() { return g_active.load(); }

// How stereo frames are split. mode: 0 = two eye quads, 1 = projection layer.
// autoIpd: in quad mode, use the headset's eye distance and fall back to screenSeparation.
LS3D_EXPORT void LS3D_SetOptions(int mode, float screenSeparation, int autoIpd) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_settings.mode = mode == 1 ? SplitMode::Projection : SplitMode::Quad;
    g_settings.screenSeparation = screenSeparation;
    g_settings.autoIpd = autoIpd != 0;
}

// How much to curve the virtual screen: 0 flat (the game's quad as it is), 1 a cylinder around
// the head (radius = the screen's distance; distance / curve in between, see CurveScreen). It
// applies to every both-eyes screen the layer shows, 2D frames too, while the runtime has
// XR_KHR_composition_layer_cylinder (LS3D_HasCylinderLayers).
LS3D_EXPORT void LS3D_SetScreenCurve(float curve) {
    if (!(curve > 0.0f)) curve = 0.0f;  // NaN too
    if (curve > 1.0f) curve = 1.0f;
    g_screenCurve.store(curve, std::memory_order_relaxed);
}

// 1 when the game's OpenXR instance has XR_KHR_composition_layer_cylinder, so screens can be
// curved; 0 without it, or before the instance exists.
LS3D_EXPORT int LS3D_HasCylinderLayers() { return g_cylinderEnabled.load() ? 1 : 0; }

// Eye distance (metres) the runtime last reported, or 0 if it hasn't been read yet.
LS3D_EXPORT float LS3D_GetMeasuredIpd() { return g_measuredIpd.load(); }

// The headset's eye views (left, right) as the layer last located them, in the space of the
// game's screen quad (the head's view space): each eye's field of view (radians) and pose. For
// the plugin's screen size limit. Returns 1, or 0 with nothing written while there are none
// (before the first frame with a screen this session).
LS3D_EXPORT int LS3D_GetEyeViews(XrFovf* fov2, XrPosef* pose2) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_eyeViews.valid) return 0;
    for (int eye = 0; eye < 2; ++eye) {
        if (fov2) fov2[eye] = g_eyeViews.fov[eye];
        if (pose2) pose2[eye] = g_eyeViews.pose[eye];
    }
    return 1;
}

// The runtime's recommended image size per eye (width and height in pixels) for the current
// session, as it reported it when the session was created; it already includes the runtime's
// own resolution setting. Returns 1, or 0 with nothing written while unknown (no session, or the
// runtime didn't say).
LS3D_EXPORT int LS3D_GetRecommendedEyeSize(int* width, int* height) {
    int32_t w = g_recommendedWidth.load(), h = g_recommendedHeight.load();
    if (w <= 0 || h <= 0) return 0;
    if (width) *width = w;
    if (height) *height = h;
    return 1;
}

static void __stdcall OnRenderEvent(int eventId) {
    FrameKind kind;
    switch (eventId) {
        case kEventNextFrameMono: kind = FrameKind::Mono; break;
        case kEventNextFrameStereo: kind = FrameKind::Squeezed; break;
        case kEventNextFrameStereoWide: kind = FrameKind::Wide; break;
        case kEventNextFrameImmersive: kind = FrameKind::Immersive; break;
        case kEventNextFrameEyeSwapchains: kind = FrameKind::EyeSwapchains; break;
        case kEventNextFrameImmersiveEyeSwapchains: kind = FrameKind::ImmersiveEyeSwapchains; break;
        default: return;
    }
    // Side-by-side frames again: the plugin stopped using the eye swapchains, so free their memory.
    // (Mono frames keep them: menus come and go, and recreating them would cost a hitch each time.)
    if (kind == FrameKind::Squeezed || kind == FrameKind::Wide || kind == FrameKind::Immersive) eye_swapchains::ReleaseImages();
    g_nextFrameKind.store((int)kind, std::memory_order_release);
}

// Unity render event callback (CommandBuffer.IssuePluginEvent). Queue one of the kEventNextFrame*
// marks before the game plugin's PrepareSource/SubmitFrame events whenever the layout changes.
LS3D_EXPORT void* LS3D_GetRenderEventFunc() { return reinterpret_cast<void*>(&OnRenderEvent); }

// Eye images for the eye swapchains (data = the eye's ID3D11Texture2D*), queued before a frame
// marked kEventNextFrameEyeSwapchains.
const int kEventCopyLeftEye = 0x4C533320;
const int kEventCopyRightEye = 0x4C533321;

static void __stdcall OnRenderEventAndData(int eventId, void* data) {
    int64_t now = QpcNow();
    if (eventId == kEventCopyLeftEye || eventId == kEventCopyRightEye) {
        eye_swapchains::CopyEye(eventId == kEventCopyLeftEye ? 0 : 1, data);
        return;
    }
    int point = PointFor(eventId);
    if (point < 0) return;
    if (eventId == kEventEyesBegin) OnEyesBegin(now, (int64_t)(intptr_t)data);
    else if (eventId == kEventEyesEnd) OnEyesEnd(now);
    if (point == kFrameStart) {
        OnSubmit(now);
        OnFrameBoundary(now);
    } else {
        OnTimingPoint(point, now);
    }
}

// Unity render event callback with data (CommandBuffer.IssuePluginEventAndData) for the timing
// events kEventEyesBegin ... kEventUpdateBegin (data is the main thread's QueryPerformanceCounter
// value when it issued the event) and the eye copies.
LS3D_EXPORT void* LS3D_GetRenderEventAndDataFunc() { return reinterpret_cast<void*>(&OnRenderEventAndData); }

// Copies the cumulative frame pacing statistics into stats, at most size bytes of them.
LS3D_EXPORT void LS3D_GetStats(LS3D_Stats* stats, int size) {
    if (!stats || size <= 0) return;
    LS3D_Stats s = {};
    s.size = (int32_t)sizeof(LS3D_Stats);
    s.displayPeriodMs = NsToMs((uint64_t)g_refreshPeriodNs.load());
    s.waitFrames = g_waitFrames.load();
    s.missedFrames = g_missedFrames.load();
    s.submits = g_submits.load();
    s.endFrames = g_framesSeen.load();
    s.blockedWaitImageMs = NsToMs(g_blockedWaitImageNs.load());
    s.blockedEndFrameMs = NsToMs(g_blockedEndFrameNs.load());
    s.rtEyesMs = NsToMs(g_rtEyesNs.load());
    s.rtEyesToSubmitMs = NsToMs(g_rtEyesToSubmitNs.load());
    s.rtLagMs = NsToMs(g_rtLagNs.load());
    s.rtFrames = g_rtFrames.load();
    s.rtFrameMs = NsToMs(g_rtFrameNs.load());
    s.unsubmitted = g_unsubmitted.load();
    s.eyeSwapchainFrames = g_eyeSwapchainFrames.load();
    s.eyeSwapchainFallbacks = g_eyeSwapchainFallbacks.load();
    EyeSwapchainInfo eyes = eye_swapchains::Info();
    s.eyeSwapchainState = (int32_t)eyes.state;
    s.eyeSwapchainWidth = eyes.width;
    s.eyeSwapchainHeight = eyes.height;
    s.eyeSwapchainFormat = eyes.format;
    s.appPeriodMs = NsToMs((uint64_t)g_appPeriodNs.load());
    s.refreshSource = (int32_t)g_refreshSource.load();
    s.rtTimedFrames = g_rtChain.all.frames.load();
    s.rtIrregularFrames = g_rtChain.irregular.load();
    const GpuTotals& gpu = gpu_timing::Totals();
    s.gpuTimedFrames = gpu.chain.all.frames.load();
    s.gpuIrregularFrames = gpu.chain.irregular.load();
    s.gpuDisjointFrames = gpu.disjoint.load();
    s.gpuLateFrames = gpu.late.load();
    s.gpuTimingState = (int32_t)gpu_timing::CurrentState();
    s.rtSlowFrames = g_rtChain.slow.frames.load();
    s.gpuSlowFrames = gpu.chain.slow.frames.load();
    s.blockedWaitFrameMs = NsToMs(g_blockedWaitFrameNs.load());
    s.screenClamps = g_screenClamps.load();
    s.immersiveFrames = g_immersiveFrames.load();
    std::memcpy(stats, &s, (size_t)size < sizeof(s) ? (size_t)size : sizeof(s));
}

// Copies the cumulative time of each frame breakdown segment (frame_timing.h, in TimingPoint
// order: segment i starts at mark i) in milliseconds, at most count of them, for one of the
// kClock* sets (layer_stats.h). Returns the number of segments; the frames they cover are
// LS3D_Stats.rtTimedFrames, gpuTimedFrames, rtSlowFrames or gpuSlowFrames.
LS3D_EXPORT int LS3D_GetFrameSegments(int clock, double* ms, int count) {
    const ChainTotals& chain = clock == kClockGpu || clock == kClockGpuSlow ? gpu_timing::Totals().chain : g_rtChain;
    const SegmentTotals& set = clock == kClockRenderThreadSlow || clock == kClockGpuSlow ? chain.slow : chain.all;
    for (int s = 0; ms && s < count && s < kSegmentCount; ++s) ms[s] = NsToMs(set.segmentNs[s].load());
    return kSegmentCount;
}

// Copies a one-line status into buffer (UTF-8, NUL-terminated). Returns the full length.
LS3D_EXPORT int LS3D_GetStatus(char* buffer, int capacity) {
    std::string status;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        status = g_status;
    }
    for (const std::string& part : {eye_swapchains::Status(), gpu_timing::Status()}) {
        if (!part.empty()) status += "; " + part;
    }
    if (buffer && capacity > 0) {
        int count = (int)status.size() < capacity - 1 ? (int)status.size() : capacity - 1;
        std::memcpy(buffer, status.data(), count);
        buffer[count] = '\0';
    }
    return (int)status.size();
}

LS3D_EXPORT void LS3D_GetCounters(uint64_t* framesSeen, uint64_t* framesSplit, uint64_t* projectionFallbacks,
                                  uint64_t* framesEmpty) {
    if (framesSeen) *framesSeen = g_framesSeen.load();
    if (framesEmpty) *framesEmpty = g_framesEmpty.load();
    if (framesSplit) *framesSplit = g_framesSplit.load();
    if (projectionFallbacks) *projectionFallbacks = g_projectionFallbacks.load();
}
