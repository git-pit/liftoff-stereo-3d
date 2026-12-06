// Eye swapchains owned by the layer; see eye_swapchains.h.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

#include "eye_swapchains.h"

namespace {

struct Eye {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    std::vector<ID3D11Texture2D*> images;  // owned by the runtime
    void* checkedSource = nullptr;         // the plugin texture last found copyable
    bool hasImage = false;                 // an image was released since the swapchain was created
};

// g_lock guards everything up to g_eyes. The render thread holds it while it waits for a
// swapchain image, so the main thread (statistics, status) must never take it: it reads the
// atomics and the message instead.
std::mutex g_lock;
EyeSwapchainRuntime g_runtime = {};
XrSession g_session = XR_NULL_HANDLE;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;  // the immediate context Unity's render thread uses
int64_t g_gameFormat = 0;
Eye g_eyes[2];

std::atomic<int32_t> g_state{(int32_t)EyeSwapchainState::NoSession};
std::atomic<int32_t> g_width{0};
std::atomic<int32_t> g_height{0};
std::atomic<int32_t> g_format{0};

std::mutex g_messageLock;
std::string g_message;  // why the eye swapchains are unavailable or failed

void SetState(EyeSwapchainState state, const std::string& message) {
    g_state.store((int32_t)state);
    std::lock_guard<std::mutex> lock(g_messageLock);
    g_message = message;
}

void PublishSize() {
    bool exists = g_eyes[0].swapchain != XR_NULL_HANDLE;
    g_width.store(exists ? (int32_t)g_eyes[0].width : 0);
    g_height.store(exists ? (int32_t)g_eyes[0].height : 0);
    g_format.store(exists ? (int32_t)g_gameFormat : 0);
}

void DestroyEye(Eye& eye) {
    if (eye.swapchain != XR_NULL_HANDLE) g_runtime.destroySwapchain(eye.swapchain);
    eye = Eye();
}

void DestroySwapchains() {
    DestroyEye(g_eyes[0]);
    DestroyEye(g_eyes[1]);
    PublishSize();
}

// Failures stay for the rest of the session; the plugin sees the state and stops asking.
void Fail(const char* why) {
    DestroySwapchains();
    SetState(EyeSwapchainState::Failed, why);
}

void ReleaseSession() {
    DestroySwapchains();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    g_context = nullptr;
    g_device = nullptr;
    g_session = XR_NULL_HANDLE;
    g_gameFormat = 0;
    SetState(EyeSwapchainState::NoSession, "");
}

bool HasRuntime() {
    return g_runtime.createSwapchain && g_runtime.destroySwapchain && g_runtime.enumerateImages &&
           g_runtime.acquireImage && g_runtime.waitImage && g_runtime.releaseImage;
}

// A texture copy needs source and destination in the same format family (same bits per texel).
int64_t FormatFamily(int64_t format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default:
            return format;
    }
}

// Whether a plugin texture can be copied into swapchains of the game's format.
bool CheckSource(ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& desc) {
    ID3D11Device* device = nullptr;
    source->GetDevice(&device);
    bool sameDevice = device == g_device;
    if (device) device->Release();
    char why[192];
    if (!sameDevice) {
        Fail("the eye textures belong to another Direct3D 11 device than the OpenXR session");
        return false;
    }
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1) {
        std::snprintf(why, sizeof(why), "the eye textures have %u samples and %u layers (1 and 1 needed)",
                      desc.SampleDesc.Count, desc.ArraySize);
        Fail(why);
        return false;
    }
    if (FormatFamily((int64_t)desc.Format) != FormatFamily(g_gameFormat)) {
        std::snprintf(why, sizeof(why), "the eye textures (DXGI format %d) can't be copied into the game's swapchain format %lld",
                      (int)desc.Format, (long long)g_gameFormat);
        Fail(why);
        return false;
    }
    return true;
}

bool Create(Eye& eye, uint32_t width, uint32_t height) {
    DestroyEye(eye);
    // Same usage, format and layout as the game plugin's own swapchain.
    XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO,
                                  nullptr,
                                  0,
                                  XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                                  g_gameFormat,
                                  1,
                                  width,
                                  height,
                                  1,
                                  1,
                                  1};
    char why[160];
    XrResult result = g_runtime.createSwapchain(g_session, &info, &eye.swapchain);
    if (XR_FAILED(result)) {
        eye.swapchain = XR_NULL_HANDLE;
        std::snprintf(why, sizeof(why), "xrCreateSwapchain(%ux%u, format %lld) returned %d", width, height,
                      (long long)g_gameFormat, (int)result);
        Fail(why);
        return false;
    }
    uint32_t count = 0;
    result = g_runtime.enumerateImages(eye.swapchain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR, nullptr, nullptr});
    if (!XR_FAILED(result) && count > 0) {
        result = g_runtime.enumerateImages(eye.swapchain, count, &count,
                                           reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    }
    for (uint32_t i = 0; i < count && i < images.size() && images[i].texture; ++i) eye.images.push_back(images[i].texture);
    if (XR_FAILED(result) || eye.images.empty() || eye.images.size() != count) {
        std::snprintf(why, sizeof(why), "xrEnumerateSwapchainImages returned %d with %u images", (int)result, count);
        Fail(why);
        return false;
    }
    eye.width = width;
    eye.height = height;
    PublishSize();
    return true;
}

// Acquire, wait, copy, release: the compositor shows the image released last.
void CopyInto(Eye& eye, ID3D11Texture2D* source) {
    char why[96];
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo acquireInfo = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
    XrResult result = g_runtime.acquireImage(eye.swapchain, &acquireInfo, &index);
    if (XR_FAILED(result) || index >= eye.images.size()) {
        std::snprintf(why, sizeof(why), "xrAcquireSwapchainImage returned %d (image %u)", (int)result, index);
        Fail(why);
        return;
    }
    XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    result = g_runtime.waitImage(eye.swapchain, &waitInfo);
    if (XR_FAILED(result)) {
        std::snprintf(why, sizeof(why), "xrWaitSwapchainImage returned %d", (int)result);
        Fail(why);
        return;
    }
    g_context->CopySubresourceRegion(eye.images[index], 0, 0, 0, 0, source, 0, nullptr);
    XrSwapchainImageReleaseInfo releaseInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
    result = g_runtime.releaseImage(eye.swapchain, &releaseInfo);
    if (XR_FAILED(result)) {
        std::snprintf(why, sizeof(why), "xrReleaseSwapchainImage returned %d", (int)result);
        Fail(why);
        return;
    }
    eye.hasImage = true;
}

}  // namespace

namespace eye_swapchains {

void SetRuntime(const EyeSwapchainRuntime& runtime) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_runtime = runtime;
}

void OnSessionCreated(XrSession session, const void* next) {
    std::lock_guard<std::mutex> lock(g_lock);
    ReleaseSession();  // a session the game never destroyed
    g_session = session;
    const XrBaseInStructure* first = static_cast<const XrBaseInStructure*>(next);
    const XrBaseInStructure* binding = first;
    while (binding && binding->type != XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) binding = binding->next;
    ID3D11Device* device = binding ? reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(binding)->device : nullptr;
    if (!device) {
        char why[128];
        std::snprintf(why, sizeof(why), "the session's graphics binding (structure type %d) isn't Direct3D 11",
                      first ? (int)first->type : 0);
        SetState(EyeSwapchainState::NotD3D11, why);
        return;
    }
    if (!HasRuntime()) {
        SetState(EyeSwapchainState::Failed, "the runtime lacks swapchain functions");
        return;
    }
    g_device = device;
    g_device->AddRef();
    g_device->GetImmediateContext(&g_context);
    SetState(EyeSwapchainState::Ready, "");
}

void OnSessionDestroying(XrSession session) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (session == g_session) ReleaseSession();
}

void OnGameSwapchainCreated(int64_t format) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_gameFormat = format;
}

void CopyEye(int eye, void* texture) {
    if (eye < 0 || eye > 1 || !texture) return;
    std::lock_guard<std::mutex> lock(g_lock);
    // The format comes from the game plugin's swapchain, created with its first frame; until then
    // the headset shows the game plugin's image.
    if (g_state.load() != (int32_t)EyeSwapchainState::Ready || g_gameFormat == 0) return;
    auto* source = static_cast<ID3D11Texture2D*>(texture);
    D3D11_TEXTURE2D_DESC desc;
    source->GetDesc(&desc);
    Eye& e = g_eyes[eye];
    if (source != e.checkedSource && !CheckSource(source, desc)) return;
    if ((e.swapchain == XR_NULL_HANDLE || desc.Width != e.width || desc.Height != e.height) &&
        !Create(e, desc.Width, desc.Height)) {
        return;
    }
    e.checkedSource = source;
    CopyInto(e, source);
}

void ReleaseImages() {
    std::lock_guard<std::mutex> lock(g_lock);
    DestroySwapchains();
}

bool CurrentImages(XrSwapchainSubImage images[2]) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_state.load() != (int32_t)EyeSwapchainState::Ready) return false;
    for (int i = 0; i < 2; ++i) {
        const Eye& e = g_eyes[i];
        if (!e.hasImage) return false;
        images[i] = {e.swapchain, {{0, 0}, {(int32_t)e.width, (int32_t)e.height}}, 0};
    }
    return true;
}

EyeSwapchainInfo Info() {
    return {(EyeSwapchainState)g_state.load(), g_width.load(), g_height.load(), g_format.load()};
}

std::string Status() {
    EyeSwapchainInfo info = Info();
    std::string message;
    {
        std::lock_guard<std::mutex> lock(g_messageLock);
        message = g_message;
    }
    switch (info.state) {
        case EyeSwapchainState::Ready: {
            if (info.width == 0) return "";
            char text[96];
            std::snprintf(text, sizeof(text), "eye swapchains %dx%d (DXGI format %d)", info.width, info.height, info.format);
            return text;
        }
        case EyeSwapchainState::NotD3D11:
            return "eye swapchains unavailable: " + message;
        case EyeSwapchainState::Failed:
            return "eye swapchains failed: " + message;
        default:
            return "";
    }
}

}  // namespace eye_swapchains
