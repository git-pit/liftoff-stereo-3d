// Liftoff Stereo 3D: an OpenXR API layer for Liftoff's built-in "XR goggles" mode.
//
// The game's native plugin (LiftoffXRGoggles.dll) shows the captured game screen as one
// quad layer that both eyes see, from a swapchain the size of the game screen. When stereo
// is on, the BepInEx plugin hands the game plugin a half-width side-by-side image of the same
// size (left eye squeezed into the left half, right eye into the right half). This layer then
// splits that quad into one view per eye in xrEndFrame, stretching each half back to the
// full screen:
//   * Quad mode: two quads, the left half visible only to the left eye and the right half
//     only to the right eye, moved apart by the viewer's eye distance.
//   * Projection mode: one projection layer whose two views show the halves as a virtual
//     screen straight ahead of each eye.
// A side-by-side frame looks exactly like a mono frame to the runtime, so the plugin marks
// every frame with a render event (LS3D_GetRenderEventFunc) queued on Unity's render thread
// right before the game plugin's own events. Only frames marked stereo are split.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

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

// Render event ids queued by the plugin before each frame it submits.
const int kEventNextFrameMono = 0x4C533300;    // 'LS3' 0
const int kEventNextFrameStereo = 0x4C533301;  // 'LS3' 1

std::mutex g_mutex;
StereoSettings g_settings;
std::string g_status = "Layer loaded; no OpenXR instance yet.";
std::string g_lastSignature;

PFN_xrGetInstanceProcAddr g_nextGetInstanceProcAddr = nullptr;
PFN_xrEndFrame g_nextEndFrame = nullptr;
PFN_xrLocateViews g_nextLocateViews = nullptr;

std::atomic<int> g_active{0};
std::atomic<int> g_nextFrameStereo{0};
std::atomic<float> g_measuredIpd{0.0f};  // last eye distance reported by the runtime, metres
std::atomic<uint64_t> g_framesSeen{0};
std::atomic<uint64_t> g_framesEmpty{0};  // frames without layers (the runtime asked the app not to render)
std::atomic<uint64_t> g_framesSplit{0};
std::atomic<uint64_t> g_projectionFallbacks{0};

void SetStatus(const std::string& status) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_status = status;
}

StereoSettings SnapshotSettings() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_settings;
}

// ---- small vector maths ----

XrVector3f Add(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f Sub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f Scale(XrVector3f a, float s) { return {a.x * s, a.y * s, a.z * s}; }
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
    if (XR_FAILED(result) || count != 2 || (viewState.viewStateFlags & needed) != needed) return false;
    XrVector3f d = Sub(located[1].pose.position, located[0].pose.position);
    g_measuredIpd.store(std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z), std::memory_order_relaxed);
    return true;
}

// The eye distance to move the two eye quads apart by: the headset's own (IPD) when known, so
// scenery at infinity in the image appears at infinity; otherwise the configured value.
float QuadSeparation(XrSession session, XrTime displayTime, XrSpace space, const StereoSettings& s) {
    if (!s.autoIpd) return s.screenSeparation;
    XrView located[2];
    if (!LocateEyes(session, displayTime, space, located)) return s.screenSeparation;
    float ipd = g_measuredIpd.load(std::memory_order_relaxed);
    return (ipd > 0.04f && ipd < 0.09f) ? ipd : s.screenSeparation;  // ignore implausible values
}

// Each eye's half of the image is stretched over the whole quad, so the quad keeps the size
// (screen size and aspect ratio) the game plugin gave it.
void SplitAsQuads(const XrCompositionLayerQuad& quad, float separation, XrCompositionLayerQuad out[2]) {
    XrQuaternionf orientation = Normalized(quad.pose.orientation);
    for (int eye = 0; eye < 2; ++eye) {
        XrCompositionLayerQuad q = quad;
        q.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        q.subImage = HalfImage(quad.subImage, eye);
        float side = eye == 0 ? -0.5f : 0.5f;
        q.pose.position = Add(quad.pose.position, Rotate(orientation, {side * separation, 0.0f, 0.0f}));
        out[eye] = q;
    }
}

bool SplitAsProjection(XrSession session, XrTime displayTime, const XrCompositionLayerQuad& quad,
                       XrCompositionLayerProjection* projection, XrCompositionLayerProjectionView views[2]) {
    XrView located[2];
    if (!LocateEyes(session, displayTime, quad.space, located)) return false;

    // Both eyes look at the same virtual screen as seen from between the eyes, each from its
    // own position. Content with no disparity in the image (infinitely far away) then lands
    // straight ahead of each eye: at infinity, with the player's real eye distance.
    XrQuaternionf orientation = Normalized(quad.pose.orientation);
    XrVector3f headCenter = Scale(Add(located[0].pose.position, located[1].pose.position), 0.5f);
    XrVector3f eyeInQuad = Rotate(Conjugate(orientation), Sub(headCenter, quad.pose.position));
    if (eyeInQuad.z < 0.01f) return false;  // behind or inside the screen plane

    float halfW = quad.size.width * 0.5f;
    float halfH = quad.size.height * 0.5f;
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
        v.pose.position = located[eye].pose.position;
        v.fov = fov;
        v.subImage = HalfImage(quad.subImage, eye);
    }
    projection->type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    projection->next = nullptr;
    projection->layerFlags = quad.layerFlags;
    projection->space = quad.space;
    projection->viewCount = 2;
    projection->views = views;
    return true;
}

std::string DescribeLayers(const XrFrameEndInfo* info) {
    std::string text;
    char buf[160];
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        if (!layer) continue;
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
            std::snprintf(buf, sizeof(buf), "[quad eyes=%d rect=%dx%d size=%.3fx%.3fm z=%.2f]", (int)q->eyeVisibility,
                          q->subImage.imageRect.extent.width, q->subImage.imageRect.extent.height, q->size.width,
                          q->size.height, q->pose.position.z);
        } else {
            std::snprintf(buf, sizeof(buf), "[type %d]", (int)layer->type);
        }
        text += buf;
    }
    return text.empty() ? "[no layers]" : text;
}

XrResult XRAPI_CALL Hook_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    if (!g_nextEndFrame) return XR_ERROR_RUNTIME_FAILURE;
    if (!frameEndInfo || frameEndInfo->layerCount == 0 || !frameEndInfo->layers) {
        g_framesEmpty.fetch_add(1, std::memory_order_relaxed);
        return g_nextEndFrame(session, frameEndInfo);
    }
    g_framesSeen.fetch_add(1, std::memory_order_relaxed);

    std::string signature = DescribeLayers(frameEndInfo);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (signature != g_lastSignature) {
            g_lastSignature = signature;
            g_status = "Game submits " + signature;
        }
    }

    if (!g_nextFrameStereo.load(std::memory_order_acquire)) return g_nextEndFrame(session, frameEndInfo);
    StereoSettings s = SnapshotSettings();

    // Storage lives until the next call on this thread; the runtime only reads it during xrEndFrame.
    thread_local std::vector<const XrCompositionLayerBaseHeader*> layers;
    thread_local std::vector<XrCompositionLayerQuad> quads;
    thread_local std::vector<XrCompositionLayerProjection> projections;
    thread_local std::vector<XrCompositionLayerProjectionView> views;
    uint32_t n = frameEndInfo->layerCount;
    layers.clear();
    quads.clear();
    projections.clear();
    views.clear();
    // Reserve up front so pointers into these vectors stay valid while we fill them.
    layers.reserve(n * 2);
    quads.reserve(n * 2);
    projections.reserve(n);
    views.reserve(n * 2);

    bool split = false;
    for (uint32_t i = 0; i < n; ++i) {
        const XrCompositionLayerBaseHeader* layer = frameEndInfo->layers[i];
        if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
            if (quad->eyeVisibility == XR_EYE_VISIBILITY_BOTH && quad->subImage.imageRect.extent.width >= 2) {
                if (s.mode == SplitMode::Projection) {
                    projections.emplace_back();
                    views.emplace_back();
                    views.emplace_back();
                    XrCompositionLayerProjectionView* eyeViews = &views[views.size() - 2];
                    if (SplitAsProjection(session, frameEndInfo->displayTime, *quad, &projections.back(), eyeViews)) {
                        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections.back()));
                        split = true;
                        continue;
                    }
                    projections.pop_back();
                    views.pop_back();
                    views.pop_back();
                    g_projectionFallbacks.fetch_add(1, std::memory_order_relaxed);
                }
                XrCompositionLayerQuad eyes[2];
                SplitAsQuads(*quad, QuadSeparation(session, frameEndInfo->displayTime, quad->space, s), eyes);
                quads.push_back(eyes[0]);
                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads.back()));
                quads.push_back(eyes[1]);
                layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads.back()));
                split = true;
                continue;
            }
        }
        layers.push_back(layer);
    }
    if (!split) return g_nextEndFrame(session, frameEndInfo);

    g_framesSplit.fetch_add(1, std::memory_order_relaxed);
    XrFrameEndInfo modified = *frameEndInfo;
    modified.layerCount = (uint32_t)layers.size();
    modified.layers = layers.data();
    return g_nextEndFrame(session, &modified);
}

XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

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
    XrResult result = nextInfo->nextCreateApiLayerInstance(info, &forward, instance);
    if (XR_FAILED(result)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "Creating the OpenXR instance failed (XrResult %d).", (int)result);
        SetStatus(buf);
        return result;
    }

    g_nextGetInstanceProcAddr = nextInfo->nextGetInstanceProcAddr;
    PFN_xrVoidFunction fn = nullptr;
    g_nextEndFrame = XR_FAILED(g_nextGetInstanceProcAddr(*instance, "xrEndFrame", &fn))
                         ? nullptr
                         : reinterpret_cast<PFN_xrEndFrame>(fn);
    fn = nullptr;
    g_nextLocateViews = XR_FAILED(g_nextGetInstanceProcAddr(*instance, "xrLocateViews", &fn))
                            ? nullptr
                            : reinterpret_cast<PFN_xrLocateViews>(fn);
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
    if (std::strcmp(name, "xrEndFrame") == 0 && g_nextEndFrame) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&Hook_xrEndFrame);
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

// Eye distance (metres) the runtime last reported, or 0 if it hasn't been read yet.
LS3D_EXPORT float LS3D_GetMeasuredIpd() { return g_measuredIpd.load(); }

static void __stdcall OnRenderEvent(int eventId) {
    if (eventId == kEventNextFrameStereo) g_nextFrameStereo.store(1, std::memory_order_release);
    else if (eventId == kEventNextFrameMono) g_nextFrameStereo.store(0, std::memory_order_release);
}

// Unity render event callback (CommandBuffer.IssuePluginEvent). Queue kEventNextFrameStereo or
// kEventNextFrameMono before the game plugin's PrepareSource/SubmitFrame events of each frame.
LS3D_EXPORT void* LS3D_GetRenderEventFunc() { return reinterpret_cast<void*>(&OnRenderEvent); }

// Copies a one-line status into buffer (UTF-8, NUL-terminated). Returns the full length.
LS3D_EXPORT int LS3D_GetStatus(char* buffer, int capacity) {
    std::string status;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        status = g_status;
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
