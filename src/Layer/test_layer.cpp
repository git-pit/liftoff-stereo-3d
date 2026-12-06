// Offline tests for LiftoffStereo3DLayer.dll: drive the layer through the OpenXR loader
// interface with a fake runtime underneath and check what reaches xrEndFrame.
// Usage: test_layer.exe <path to LiftoffStereo3DLayer.dll>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "openxr_min.h"

namespace {

int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// ---- fake runtime ----
XrInstance const kInstance = reinterpret_cast<XrInstance>(0x1234);
XrSession const kSession = reinterpret_cast<XrSession>(0x5678);
XrSpace const kSpace = reinterpret_cast<XrSpace>(0x9abc);
XrSwapchain const kSwapchain = reinterpret_cast<XrSwapchain>(0xdef0);

std::vector<std::vector<unsigned char>> g_received;  // copies of each submitted layer
std::vector<XrStructureType> g_receivedTypes;
std::vector<XrCompositionLayerProjectionView> g_receivedViews;
bool g_viewsValid = true;
float g_eyeHalfIpd = 0.032f;

XrResult XRAPI_CALL Fake_xrEndFrame(XrSession session, const XrFrameEndInfo* info) {
    CHECK(session == kSession);
    g_received.clear();
    g_receivedTypes.clear();
    g_receivedViews.clear();
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        g_receivedTypes.push_back(layer->type);
        size_t size = layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD ? sizeof(XrCompositionLayerQuad)
                                                                      : sizeof(XrCompositionLayerProjection);
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(layer);
        g_received.emplace_back(bytes, bytes + size);
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            for (uint32_t v = 0; v < p->viewCount; ++v) g_receivedViews.push_back(p->views[v]);
        }
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrLocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state, uint32_t capacity,
                                       uint32_t* count, XrView* views) {
    CHECK(info->type == XR_TYPE_VIEW_LOCATE_INFO);
    CHECK(info->space == kSpace);
    *count = 2;
    if (capacity < 2) return XR_SUCCESS;
    state->viewStateFlags =
        g_viewsValid ? (XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT) : 0;
    for (int eye = 0; eye < 2; ++eye) {
        views[eye].pose.orientation = {0, 0, 0, 1};
        views[eye].pose.position = {eye == 0 ? -g_eyeHalfIpd : g_eyeHalfIpd, 0, 0};
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Fake_xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    if (std::strcmp(name, "xrEndFrame") == 0) {
        *fn = reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrEndFrame);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrLocateViews") == 0) {
        *fn = reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrLocateViews);
        return XR_SUCCESS;
    }
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

XrResult XRAPI_CALL Fake_xrCreateApiLayerInstance(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo* info,
                                                  XrInstance* instance) {
    CHECK(info->nextInfo == nullptr);  // the layer must strip itself from the chain
    *instance = kInstance;
    return XR_SUCCESS;
}

XrCompositionLayerQuad MakeQuad(int width, int height) {
    XrCompositionLayerQuad q = {};
    q.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    q.layerFlags = 0;
    q.space = kSpace;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = kSwapchain;
    q.subImage.imageRect = {{0, 0}, {width, height}};
    q.pose.orientation = {0, 0, 0, 1};
    q.pose.position = {0, 0, -2.0f};
    // Diagonal 1.6 m at the full image's aspect ratio.
    float aspect = (float)width / (float)height;
    float h = 1.6f / std::sqrt(1 + aspect * aspect);
    q.size = {aspect * h, h};
    return q;
}

XrResult Submit(PFN_xrEndFrame endFrame, const XrCompositionLayerQuad& quad) {
    const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    XrFrameEndInfo info = {XR_TYPE_FRAME_END_INFO, nullptr, 1000, XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 1, layers};
    return endFrame(kSession, &info);
}

const XrCompositionLayerQuad& ReceivedQuad(size_t i) {
    return *reinterpret_cast<const XrCompositionLayerQuad*>(g_received[i].data());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: test_layer <LiftoffStereo3DLayer.dll>\n");
        return 2;
    }
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::printf("Could not load %s (error %lu)\n", argv[1], GetLastError());
        return 2;
    }
    typedef XrResult(XRAPI_PTR * PFN_Negotiate)(const XrNegotiateLoaderInfo*, const char*, XrNegotiateApiLayerRequest*);
    typedef int (*PFN_IsActive)();
    typedef void (*PFN_SetOptions)(int, float, int);
    typedef float (*PFN_GetMeasuredIpd)();
    typedef void(__stdcall * PFN_RenderEvent)(int);
    typedef void* (*PFN_GetRenderEventFunc)();
    typedef int (*PFN_GetStatus)(char*, int);
    auto negotiate = reinterpret_cast<PFN_Negotiate>(GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface"));
    auto isActive = reinterpret_cast<PFN_IsActive>(GetProcAddress(dll, "LS3D_IsActive"));
    auto setOptions = reinterpret_cast<PFN_SetOptions>(GetProcAddress(dll, "LS3D_SetOptions"));
    auto getMeasuredIpd = reinterpret_cast<PFN_GetMeasuredIpd>(GetProcAddress(dll, "LS3D_GetMeasuredIpd"));
    CHECK(getMeasuredIpd != nullptr);
    auto getRenderEventFunc = reinterpret_cast<PFN_GetRenderEventFunc>(GetProcAddress(dll, "LS3D_GetRenderEventFunc"));
    auto getStatus = reinterpret_cast<PFN_GetStatus>(GetProcAddress(dll, "LS3D_GetStatus"));
    CHECK(negotiate && isActive && setOptions && getRenderEventFunc && getStatus);
    if (!negotiate || !isActive || !setOptions || !getRenderEventFunc || !getStatus) return 1;
    auto renderEvent = reinterpret_cast<PFN_RenderEvent>(getRenderEventFunc());
    const int kMono = 0x4C533300, kStereo = 0x4C533301;

    std::printf("negotiation\n");
    XrNegotiateLoaderInfo loaderInfo = {XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                                        sizeof(XrNegotiateLoaderInfo), 1, 1, XR_MAKE_VERSION(1, 0, 0),
                                        XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
    XrNegotiateApiLayerRequest request = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST,
                                          XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(XrNegotiateApiLayerRequest)};
    CHECK(negotiate(&loaderInfo, "XR_APILAYER_LIFTOFF_stereo3d", &request) == XR_SUCCESS);
    CHECK(request.layerInterfaceVersion == 1);
    CHECK(request.getInstanceProcAddr && request.createApiLayerInstance);
    XrNegotiateApiLayerRequest wrongName = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST,
                                            XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(XrNegotiateApiLayerRequest)};
    CHECK(negotiate(&loaderInfo, "XR_APILAYER_other", &wrongName) != XR_SUCCESS);
    CHECK(isActive() == 0);

    std::printf("instance creation\n");
    XrApiLayerNextInfo next = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                               sizeof(XrApiLayerNextInfo)};
    std::strcpy(next.layerName, "XR_APILAYER_LIFTOFF_stereo3d");
    next.nextGetInstanceProcAddr = &Fake_xrGetInstanceProcAddr;
    next.nextCreateApiLayerInstance = &Fake_xrCreateApiLayerInstance;
    next.next = nullptr;
    XrApiLayerCreateInfo createInfo = {};
    createInfo.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
    createInfo.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
    createInfo.structSize = sizeof(XrApiLayerCreateInfo);
    createInfo.nextInfo = &next;
    XrInstance instance = nullptr;
    CHECK(request.createApiLayerInstance(nullptr, &createInfo, &instance) == XR_SUCCESS);
    CHECK(instance == kInstance);
    CHECK(isActive() == 1);

    PFN_xrVoidFunction fn = nullptr;
    CHECK(request.getInstanceProcAddr(instance, "xrEndFrame", &fn) == XR_SUCCESS);
    auto endFrame = reinterpret_cast<PFN_xrEndFrame>(fn);
    CHECK(endFrame && endFrame != &Fake_xrEndFrame);
    CHECK(request.getInstanceProcAddr(instance, "xrLocateViews", &fn) == XR_SUCCESS);
    CHECK(fn == reinterpret_cast<PFN_xrVoidFunction>(&Fake_xrLocateViews));
    CHECK(request.getInstanceProcAddr(instance, "xrGetInstanceProcAddr", &fn) == XR_SUCCESS);
    CHECK(fn == reinterpret_cast<PFN_xrVoidFunction>(request.getInstanceProcAddr));
    if (!endFrame) return 1;

    std::printf("mono frames pass through\n");
    XrCompositionLayerQuad screen = MakeQuad(3440, 1440);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1);
    CHECK(std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);

    std::printf("unknown render events change nothing\n");
    renderEvent(1);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1);

    std::printf("quad mode: a frame marked stereo becomes one quad per eye\n");
    setOptions(0, 0.063f, 0);  // fixed screen separation
    renderEvent(kStereo);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    if (g_received.size() == 2) {
        const XrCompositionLayerQuad& left = ReceivedQuad(0);
        const XrCompositionLayerQuad& right = ReceivedQuad(1);
        CHECK(left.type == XR_TYPE_COMPOSITION_LAYER_QUAD && right.type == XR_TYPE_COMPOSITION_LAYER_QUAD);
        CHECK(left.eyeVisibility == XR_EYE_VISIBILITY_LEFT);
        CHECK(right.eyeVisibility == XR_EYE_VISIBILITY_RIGHT);
        CHECK(left.subImage.swapchain == kSwapchain && right.subImage.swapchain == kSwapchain);
        CHECK(left.subImage.imageRect.offset.x == 0 && left.subImage.imageRect.extent.width == 1720);
        CHECK(right.subImage.imageRect.offset.x == 1720 && right.subImage.imageRect.extent.width == 1720);
        CHECK(left.subImage.imageRect.extent.height == 1440 && right.subImage.imageRect.extent.height == 1440);
        // Each half is stretched over the full screen: the quad keeps the game's size.
        CHECK(Near(left.size.width, screen.size.width) && Near(left.size.height, screen.size.height));
        CHECK(Near(right.size.width, screen.size.width) && Near(right.size.height, screen.size.height));
        CHECK(Near(left.pose.position.x, -0.0315f) && Near(right.pose.position.x, 0.0315f));
        CHECK(Near(left.pose.position.z, -2.0f) && Near(right.pose.position.z, -2.0f));
    }

    std::printf("the stereo mark lasts until the plugin marks a mono frame\n");
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 2);
    renderEvent(kMono);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_received.size() == 1 && std::memcmp(g_received[0].data(), &screen, sizeof(screen)) == 0);

    std::printf("quad mode: automatic IPD uses the headset's eye distance\n");
    setOptions(0, 0.063f, 1);
    renderEvent(kStereo);
    g_eyeHalfIpd = 0.034f;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) {
        CHECK(Near(ReceivedQuad(0).pose.position.x, -0.034f) && Near(ReceivedQuad(1).pose.position.x, 0.034f));
    }
    if (getMeasuredIpd) CHECK(Near(getMeasuredIpd(), 0.068f));
    std::printf("quad mode: automatic IPD falls back to the configured value without tracking\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.0315f));
    g_viewsValid = true;
    g_eyeHalfIpd = 0.0f;  // implausible IPD (0 mm) is ignored too
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    if (g_received.size() == 2) CHECK(Near(ReceivedQuad(1).pose.position.x, 0.0315f));
    g_eyeHalfIpd = 0.032f;
    setOptions(0, 0.063f, 0);

    std::printf("quad mode: rotated quad moves the eyes apart along its own x axis\n");
    renderEvent(kStereo);
    XrCompositionLayerQuad turned = screen;
    turned.pose.orientation = {0, 0.70710678f, 0, 0.70710678f};  // 90 degrees about +y
    CHECK(Submit(endFrame, turned) == XR_SUCCESS);
    if (g_received.size() == 2) {
        // Local +x maps to world -z for this rotation.
        CHECK(Near(ReceivedQuad(0).pose.position.z, -2.0f + 0.0315f));
        CHECK(Near(ReceivedQuad(1).pose.position.z, -2.0f - 0.0315f));
        CHECK(Near(ReceivedQuad(0).pose.position.x, 0.0f));
    }

    std::printf("quads already limited to one eye are left alone\n");
    XrCompositionLayerQuad leftOnly = screen;
    leftOnly.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    CHECK(Submit(endFrame, leftOnly) == XR_SUCCESS);
    CHECK(g_received.size() == 1);

    std::printf("projection mode: one projection layer with a view per eye\n");
    setOptions(1, 0.063f, 1);
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 1 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_PROJECTION);
    CHECK(g_receivedViews.size() == 2);
    if (g_receivedViews.size() == 2) {
        const XrCompositionLayerProjectionView& l = g_receivedViews[0];
        const XrCompositionLayerProjectionView& r = g_receivedViews[1];
        CHECK(l.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW);
        CHECK(l.subImage.imageRect.offset.x == 0 && l.subImage.imageRect.extent.width == 1720);
        CHECK(r.subImage.imageRect.offset.x == 1720 && r.subImage.imageRect.extent.width == 1720);
        CHECK(Near(l.pose.position.x, -0.032f) && Near(r.pose.position.x, 0.032f));
        // Screen 2 m straight ahead: symmetric field of view covering the game's quad, identical per eye.
        float halfW = screen.size.width / 2, halfH = screen.size.height / 2;
        CHECK(Near(l.fov.angleRight, std::atan(halfW / 2.0f)) && Near(l.fov.angleLeft, -std::atan(halfW / 2.0f)));
        CHECK(Near(l.fov.angleUp, std::atan(halfH / 2.0f)) && Near(l.fov.angleDown, -std::atan(halfH / 2.0f)));
        CHECK(Near(l.fov.angleLeft, r.fov.angleLeft) && Near(l.fov.angleUp, r.fov.angleUp));
    }

    std::printf("projection mode: untracked views fall back to quads\n");
    g_viewsValid = false;
    CHECK(Submit(endFrame, screen) == XR_SUCCESS);
    CHECK(g_receivedTypes.size() == 2 && g_receivedTypes[0] == XR_TYPE_COMPOSITION_LAYER_QUAD);
    g_viewsValid = true;
    renderEvent(kMono);

    char status[256];
    getStatus(status, sizeof(status));
    std::printf("status: %s\n", status);

    std::printf(g_failures == 0 ? "ALL TESTS PASSED\n" : "%d CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
