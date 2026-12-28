// The voice HUD against a stand-in OpenXR runtime: which quad it hands over,
// when it copies, and when it stays out of the way. With "d3d11" or "d3d12"
// the copies run on a real device (WARP if there is no GPU) and are read back.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "depthxr/voice_hud.h"

using namespace depthxr;
using Microsoft::WRL::ComPtr;

namespace {
constexpr int kW = VoiceHudShared::kWidth, kH = VoiceHudShared::kHeight;
constexpr std::int64_t kBgra = 91, kRgba = 29; // DXGI_FORMAT_*_UNORM_SRGB

void Check(bool ok, const char* what) {
    if (!ok) {
        std::cerr << "FAILED: " << what << '\n';
        std::exit(1);
    }
}

struct Runtime {
    std::int64_t format{kRgba};
    int acquires{}, releases{}, timeouts{}, objects{};
    std::uint32_t last{};
    std::vector<ComPtr<ID3D11Texture2D>> d3d11;
    std::vector<ComPtr<ID3D12Resource>> d3d12;
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D12Device> device12;
} runtime;

XrResult XRAPI_PTR Formats(XrSession, std::uint32_t capacity, std::uint32_t* count, std::int64_t* formats) {
    *count = 2;
    if (capacity) formats[0] = 10, formats[1] = runtime.format;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Create(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    Check(info->width == kW && info->height == kH && info->format == runtime.format, "swapchain size and format");
    for (int i = 0; i < 3; ++i) {
        if (runtime.device11) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = kW, desc.Height = kH, desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.Format = static_cast<DXGI_FORMAT>(info->format);
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            Check(SUCCEEDED(runtime.device11->CreateTexture2D(&desc, nullptr, &runtime.d3d11.emplace_back())), "D3D11 texture");
        } else if (runtime.device12) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = kW, desc.Height = kH, desc.DepthOrArraySize = desc.MipLevels = 1, desc.SampleDesc.Count = 1;
            desc.Format = static_cast<DXGI_FORMAT>(info->format);
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            Check(SUCCEEDED(runtime.device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&runtime.d3d12.emplace_back()))), "D3D12 texture");
        }
    }
    ++runtime.objects;
    *swapchain = reinterpret_cast<XrSwapchain>(9);
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Images(XrSwapchain, std::uint32_t capacity, std::uint32_t* count, XrSwapchainImageBaseHeader* images) {
    *count = 3;
    for (std::uint32_t i = 0; i < capacity; ++i) {
        if (runtime.device11) reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture = runtime.d3d11[i].Get();
        if (runtime.device12) reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture = runtime.d3d12[i].Get();
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Acquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    *index = runtime.last = static_cast<std::uint32_t>(runtime.acquires++ % 3);
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Wait(XrSwapchain, const XrSwapchainImageWaitInfo* info) {
    Check(info->timeout == 0, "a frame never waits");
    return runtime.timeouts-- > 0 ? XR_TIMEOUT_EXPIRED : XR_SUCCESS;
}
XrResult XRAPI_PTR Release(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return ++runtime.releases, XR_SUCCESS; }
XrResult XRAPI_PTR Destroy(XrSwapchain) { return --runtime.objects, XR_SUCCESS; }
XrResult XRAPI_PTR CreateSpace(XrSession, const XrReferenceSpaceCreateInfo* info, XrSpace* space) {
    ++runtime.objects;
    *space = reinterpret_cast<XrSpace>(static_cast<std::uintptr_t>(100 + info->referenceSpaceType));
    return XR_SUCCESS;
}
XrResult XRAPI_PTR DestroySpace(XrSpace) { return --runtime.objects, XR_SUCCESS; }
// The head at (1, 2, 3), turned 90 degrees left and looking 30 degrees down.
XrResult XRAPI_PTR Locate(XrSpace, XrSpace, XrTime, XrSpaceLocation* location) {
    const float y = std::sqrt(0.5f), sx = std::sin(-0.2617994f), cx = std::cos(-0.2617994f);
    location->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    location->pose = {{y * sx, y * cx, -y * sx, y * cx}, {1, 2, 3}};
    return XR_SUCCESS;
}
XrSpace Space(XrReferenceSpaceType type) { return reinterpret_cast<XrSpace>(static_cast<std::uintptr_t>(100 + type)); }

struct FakeGraphics final : OsdGraphics {
    static inline std::vector<std::uint32_t> pixels;
    static inline int busy{};
    const char* Name() const override { return "Fake"; }
    std::vector<std::int64_t> Formats() const override { return {kBgra, kRgba}; }
    bool Rgba(std::int64_t format) const override { return format == kRgba; }
    bool Images(XrSwapchain, const OsdDispatch&, std::string&) override { return true; }
    OsdUpload Upload(std::uint32_t, const OsdBitmap&, std::string&) override { return OsdUpload::Failed; }
    OsdUpload UploadRows(std::uint32_t, const std::uint32_t* source, int rows, std::string&) override {
        if (busy-- > 0) return OsdUpload::Busy;
        pixels.assign(source, source + static_cast<std::size_t>(TextureWidth()) * rows);
        return OsdUpload::Complete;
    }
    void Reset() override {}
};

std::vector<std::uint32_t> ReadBack(ID3D12CommandQueue* queue) {
    std::vector<std::uint32_t> out(static_cast<std::size_t>(kW) * kH);
    if (runtime.device11) {
        ComPtr<ID3D11DeviceContext> context;
        runtime.device11->GetImmediateContext(&context);
        D3D11_TEXTURE2D_DESC desc{};
        runtime.d3d11[runtime.last]->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING, desc.BindFlags = 0, desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        Check(SUCCEEDED(runtime.device11->CreateTexture2D(&desc, nullptr, &staging)), "D3D11 staging");
        context->CopyResource(staging.Get(), runtime.d3d11[runtime.last].Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        Check(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)), "D3D11 map");
        for (int y = 0; y < kH; ++y) std::memcpy(&out[static_cast<std::size_t>(y) * kW], static_cast<char*>(map.pData) + static_cast<std::size_t>(y) * map.RowPitch, kW * 4);
        context->Unmap(staging.Get(), 0);
        return out;
    }
    ComPtr<ID3D12Resource> buffer;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, desc.Width = out.size() * 4, desc.Height = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1, desc.SampleDesc.Count = 1, desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto& device = runtime.device12;
    Check(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))) &&
          SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
          SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
          SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "D3D12 readback objects");
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {runtime.d3d12[runtime.last].Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = runtime.d3d12[runtime.last].Get();
    to.pResource = buffer.Get(), to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {static_cast<DXGI_FORMAT>(runtime.format), kW, kH, 1, kW * 4};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    Check(SUCCEEDED(list->Close()), "D3D12 close");
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), 1);
    while (fence->GetCompletedValue() < 1) Sleep(1);
    void* data{};
    Check(SUCCEEDED(buffer->Map(0, nullptr, &data)), "D3D12 map");
    std::memcpy(out.data(), data, out.size() * 4);
    return out;
}

void Run(const std::string& api, std::int64_t format) {
    runtime = {};
    runtime.format = format;
    ComPtr<ID3D12CommandQueue> queue;
    XrGraphicsBindingD3D11KHR binding11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    XrGraphicsBindingD3D12KHR binding12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    const void* chain = nullptr;
    if (api == "d3d11") {
        HRESULT made = E_FAIL;
        for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_WARP, D3D_DRIVER_TYPE_HARDWARE}) {
            if (FAILED(made)) made = D3D11CreateDevice(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &runtime.device11, nullptr, nullptr);
        }
        Check(SUCCEEDED(made), "D3D11 device");
        binding11.device = runtime.device11.Get();
        chain = &binding11;
    } else if (api == "d3d12") {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
        HRESULT made = E_FAIL;
        if (warp) made = D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&runtime.device12));
        if (FAILED(made)) made = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&runtime.device12));
        Check(SUCCEEDED(made), "D3D12 device");
        D3D12_COMMAND_QUEUE_DESC desc{};
        Check(SUCCEEDED(runtime.device12->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))), "D3D12 queue");
        binding12.device = runtime.device12.Get();
        binding12.queue = queue.Get();
        chain = &binding12;
    }
    const std::wstring name = L"Local\\VoiceHudTest." + std::to_wstring(GetCurrentProcessId());
    const OsdDispatch dispatch{Formats, Create, Images, Acquire, Wait, Release, Destroy, CreateSpace, DestroySpace, Locate};
    const auto session = reinterpret_cast<XrSession>(5);
    VoiceHudRenderer hud(name);
    if (chain) hud.Initialize(session, chain, 16, dispatch, nullptr, "test.exe");
    else hud.Initialize(session, std::make_unique<FakeGraphics>(), {}, 16, dispatch, nullptr, "test.exe");

    XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    frame.displayTime = 1000;
    frame.layerCount = 1;
    Check(!hud.Layer(frame, true, 0) && runtime.objects == 0, "nothing without VoiceHUD");

    const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(VoiceHudShared), name.c_str());
    auto* shared = static_cast<VoiceHudShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VoiceHudShared)));
    Check(shared != nullptr, "mapping");
    shared->magic = VoiceHudShared::kMagic;
    shared->image_id = 1;
    shared->position[2] = -1.5f;
    shared->orientation[3] = 1;
    shared->size[0] = 0.5f, shared->size[1] = 0.34f;
    const auto paint = [&](unsigned seed) { for (std::size_t i = 0; i < sizeof shared->pixels; ++i) shared->pixels[i] = static_cast<std::uint8_t>(i * seed + i / 4096); };
    const auto alive = [&] { shared->app_beat = GetTickCount64(); };
    paint(7);
    alive();
    Sleep(1100); // the next look for VoiceHUD
    alive();
    Check(!hud.Layer(frame, true, 0) && runtime.objects == 0, "nothing while nobody speaks");
    Check(shared->layer_beat != 0 && std::strstr(shared->layer_info, "HUD active (VectorXR"), "VoiceHUD is told");

    shared->visible = 1;
    runtime.timeouts = 1;
    FakeGraphics::busy = 1;
    Check(!hud.Layer(frame, true, 0), "no quad before the first picture is up");
    const XrCompositionLayerQuad* quad = nullptr;
    const auto show = [&] {
        quad = nullptr;
        for (int i = 0; i < 2000 && !quad; ++i) { alive(); quad = reinterpret_cast<const XrCompositionLayerQuad*>(hud.Layer(frame, true, 0)); if (!quad) Sleep(1); }
        return quad != nullptr;
    };
    Check(show() && runtime.acquires == 1 && runtime.releases == 1, "one image for the first picture");
    Check(quad->type == XR_TYPE_COMPOSITION_LAYER_QUAD && quad->space == Space(XR_REFERENCE_SPACE_TYPE_VIEW) &&
          quad->pose.position.z == -1.5f && quad->size.width == 0.5f && quad->subImage.imageRect.extent.width == kW &&
          (quad->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT), "the quad");
    const auto matches = [&] {
        const auto got = chain ? ReadBack(queue.Get()) : FakeGraphics::pixels;
        for (std::size_t i = 0; i < got.size(); ++i) {
            const std::uint8_t* p = shared->pixels + i * 4;
            const std::uint32_t want = format == kRgba ? p[0] | p[1] << 8 | p[2] << 16 | std::uint32_t{p[3]} << 24
                                                       : p[2] | p[1] << 8 | p[0] << 16 | std::uint32_t{p[3]} << 24;
            if (got[i] != want) return false;
        }
        return true;
    };
    Check(matches(), "the pixels");
    for (int i = 0; i < 200; ++i) hud.Layer(frame, true, 0);
    Check(runtime.acquires == 1, "no copies while nothing changes");

    shared->sequence = 1; // VoiceHUD is writing
    paint(3);
    shared->image_id = 2;
    Check(hud.Layer(frame, true, 0) && runtime.acquires == 1, "a picture being written is not taken");
    shared->sequence = 2;
    for (int i = 0; i < 2000 && runtime.releases < 2; ++i) { alive(); hud.Layer(frame, true, 0); Sleep(1); }
    Check(runtime.releases == 2 && matches(), "the new picture");

    shared->world_fixed = 1;
    Check(show() && quad->space == Space(XR_REFERENCE_SPACE_TYPE_LOCAL) && std::abs(quad->pose.position.x + 0.5f) < 1e-3f &&
          std::abs(quad->pose.position.y - 2) < 1e-3f && std::abs(quad->pose.position.z - 3) < 1e-3f, "pinned ahead, level");
    shared->world_fixed = 0;

    Check(!hud.Layer(frame, false, 0), "not in a frame that is not rendered");
    Check(!hud.Layer(frame, true, 15), "the runtime's layer limit");
    hud.SetSettings(false, {});
    Check(!hud.Layer(frame, true, 0), "the master switch");
    hud.SetSettings(true, {});
    shared->app_beat = GetTickCount64() > 3500 ? GetTickCount64() - 3500 : 0;
    if (GetTickCount64() > 3500) Check(!hud.Layer(frame, true, 0), "VoiceHUD closed");
    Check(show(), "VoiceHUD back");

    hud.SubmissionResult(XR_ERROR_TIME_INVALID);
    Check(show(), "a timing error is not the quad's");
    hud.SubmissionResult(XR_ERROR_LAYER_INVALID);
    alive();
    Check(!hud.Layer(frame, true, 0) && show(), "sits out, then returns");
    hud.SubmissionResult(XR_ERROR_LAYER_INVALID);
    Check(show(), "second refusal");
    hud.SubmissionResult(XR_ERROR_LAYER_INVALID);
    for (int i = 0; i < 400; ++i) { alive(); Check(!hud.Layer(frame, true, 0), "off after the third refusal"); }
    hud.Shutdown();
    Check(runtime.objects == 0, "everything given back");
    UnmapViewOfFile(shared);
    CloseHandle(mapping);
    std::cout << "voice HUD " << (chain ? api : "stand-in") << " format=" << format << " passed\n";
}
} // namespace

namespace {
void TestStatus() {
    const auto status = ParseSrsStatus(R"({"version":1,"new":[1,-2.5e3,{"a":[]}],"connected":true,
        "self":{"name":"Me \"q\"","transmitting":{"radio":1,"channel":3,"modulation":"AM"}},
        "receiving":[{"radio":2,"channel":2,"modulation":"AM","sentBy":"\u017b\u00f3\u0142w \ud83d\ude00"},
                     {"radio":0,"channel":0,"modulation":"INTERCOM","sentBy":"Otto"},
                     {"radio":1,"channel":1,"modulation":"AM","sentBy":null},
                     {"radio":2,"channel":2,"modulation":"AM","sentBy":"\u017b\u00f3\u0142w \ud83d\ude00"}],
        "clients":[{"name":"x","roster":null,"radios":[]}]})");
    Check(status && status->connected && status->speakers.size() == 4, "the status");
    Check(status->speakers[0] == SrsSpeaker{"\xc5\xbb\xc3\xb3\xc5\x82w \xf0\x9f\x98\x80", "Ch 2", false}, "a name in UTF-8");
    Check(status->speakers[1] == SrsSpeaker{"Otto", "Intercom", false} && status->speakers[2] == SrsSpeaker{"", "Ch 1", false} &&
          status->speakers[3] == SrsSpeaker{"Me \"q\"", "Ch 3", true}, "intercom, a hidden name and oneself");
    for (const char* bad : {"", "[]", "{}", "<html>", "{\"connected\":true}", "{\"connected\":true,\"receiving\":[}", "{\"connected\":true,\"receiving\":[]} x"}) {
        Check(!ParseSrsStatus(bad), "not a status");
    }
    Check(!ParseSrsStatus(std::string(100000, '[')), "nesting has a limit");
}
void TestRows() {
    VoiceRows rows;
    const SrsSpeaker a{"A", "Ch 1", false}, b{"B", "Ch 2", false}, me{"Me", "Ch 1", true};
    Check(rows.Update({b, me}, 1000, 700, false) == std::vector<VoiceRow>{{"B", "Ch 2", true}}, "oneself is left out");
    Check(rows.Update({a, b}, 1150, 700, false) == std::vector<VoiceRow>{{"B", "Ch 2", true}, {"A", "Ch 1", true}}, "in the order they started");
    Check(rows.Update({a}, 1300, 700, false) == std::vector<VoiceRow>{{"B", "Ch 2", false}, {"A", "Ch 1", true}}, "held, faded");
    Check(rows.Update({a}, 1900, 700, false) == std::vector<VoiceRow>{{"A", "Ch 1", true}}, "gone after the hold time");
    Check(rows.Update({me}, 5000, 0, true) == std::vector<VoiceRow>{{"Me", "Ch 1", true}}, "oneself, when asked for");
    Check(rows.Update({}, 5150, 0, true).empty(), "no hold time");
}
void TestRaster(const char* file) {
    std::vector<VoiceRow> rows{{"Falcon", "Ch 2", true}, {"\xc5\xbb\xc3\xb3\xc5\x82w", "Intercom", false}, {std::string(200, 'W'), "Ch 1", true}};
    auto pixels = RasterizeVoiceRows(rows, 75);
    Check(pixels.size() == static_cast<std::size_t>(kW) * kH * 4, "the picture's size");
    const auto ink = [&](int row) {
        int count = 0;
        for (int y = row * 88; y < row * 88 + 88; ++y) for (int x = 92; x < kW; ++x) count += pixels[(static_cast<std::size_t>(y) * kW + x) * 4 + 1] > 90;
        return count;
    };
    Check(ink(0) > 300 && ink(1) > 100 && ink(2) > ink(0) && ink(3) == 0, "a name in each row, and nothing below");
    for (int y = 0; y < kH; ++y) Check(pixels[(static_cast<std::size_t>(y) * kW + kW - 1) * 4 + 3] == 0, "inside the picture");
    if (file) {
        FILE* out = std::fopen(file, "wb");
        std::fwrite(pixels.data(), 1, pixels.size(), out);
        std::fclose(out);
    }
    rows.assign(12, {"Pilot", "Ch 1", true});
    pixels = RasterizeVoiceRows(rows, 75);
    Check(ink(6) > 300 && ink(7) > 30 && ink(7) < ink(6), "the last row counts the rest");
    Check(RasterizeVoiceRows({}, 75) == std::vector<std::uint8_t>(pixels.size(), 0), "nothing for nobody");
}

// SRS's side: answers each request with the text it is given.
struct Srs {
    SOCKET listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    int port{};
    std::mutex mutex;
    std::string body;
    std::atomic<bool> stop{false};
    std::thread thread;
    Srs() {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof address;
        Check(bind(listener, reinterpret_cast<sockaddr*>(&address), size) == 0 && listen(listener, 8) == 0 &&
              getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0, "a port");
        port = ntohs(address.sin_port);
        thread = std::thread([this] {
            for (SOCKET client; (client = accept(listener, nullptr, nullptr)) != INVALID_SOCKET && !stop; closesocket(client)) {
                char request[1024]{};
                recv(client, request, sizeof request - 1, 0);
                Check(!std::strncmp(request, "GET /status HTTP/1.1\r\nHost: 127.0.0.1\r\n", 39), "the request");
                std::scoped_lock lock(mutex);
                const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                // In two pieces, as TCP may.
                send(client, reply.data(), 20, 0);
                Sleep(5);
                send(client, reply.data() + 20, static_cast<int>(reply.size()) - 20, 0);
                shutdown(client, SD_SEND);
                while (recv(client, request, sizeof request, 0) > 0) {}
            }
        });
    }
    void Say(const std::string& receiving) {
        std::scoped_lock lock(mutex);
        body = R"({"connected":true,"self":{"transmitting":null},"receiving":[)" + receiving + "]}";
    }
    ~Srs() {
        stop = true;
        closesocket(listener);
        thread.join();
    }
};

// SRS to the headset, without the VoiceHUD app.
void TestSrsNames() {
    runtime = {};
    Srs srs;
    srs.Say("");
    const OsdDispatch dispatch{Formats, Create, Images, Acquire, Wait, Release, Destroy, CreateSpace, DestroySpace, Locate};
    VoiceHudRenderer hud(L"Local\\VoiceHudTest.none");
    VoiceHudSettings settings;
    settings.srs_port = srs.port;
    settings.horizontal_degrees = -30;
    settings.vertical_degrees = 20;
    settings.distance_meters = 2;
    hud.SetSettings(true, settings); // before the session, as at startup
    hud.Initialize(reinterpret_cast<XrSession>(5), std::make_unique<FakeGraphics>(), {}, 16, dispatch, nullptr, "test.exe");
    XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    frame.layerCount = 1;
    const auto within = [&](int ms, bool shown) {
        const auto end = GetTickCount64() + static_cast<unsigned>(ms);
        do {
            if ((hud.Layer(frame, true, 0) != nullptr) == shown) return true;
            Sleep(5);
        } while (GetTickCount64() < end);
        return false;
    };
    srs.Say(R"({"radio":1,"channel":2,"modulation":"AM","sentBy":"Broadway"})");
    Sleep(500);
    Check(!hud.Layer(frame, true, 0) && runtime.objects == 0, "off until switched on");
    settings.enabled = true;
    hud.SetSettings(true, settings);
    Check(within(3000, true), "Broadway speaks");
    const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(hud.Layer(frame, true, 0));
    Check(quad->space == Space(XR_REFERENCE_SPACE_TYPE_VIEW), "follows the head");
    // Up and left, two metres off, and facing the eyes.
    const auto& p = quad->pose.position;
    const auto& q = quad->pose.orientation;
    const float normal[3] = {2 * (q.x * q.z + q.w * q.y), 2 * (q.y * q.z - q.w * q.x), 1 - 2 * (q.x * q.x + q.y * q.y)};
    Check(std::abs(p.x + 0.9397f) < 1e-3f && std::abs(p.y - 0.6840f) < 1e-3f && std::abs(p.z + 1.6276f) < 1e-3f, "where it was put");
    Check(std::abs(normal[0] + p.x / 2) < 1e-3f && std::abs(normal[1] + p.y / 2) < 1e-3f && std::abs(normal[2] + p.z / 2) < 1e-3f, "facing the eyes");
    const auto want = RasterizeVoiceRows({{"Broadway", "Ch 2", true}}, settings.opacity);
    Check(FakeGraphics::pixels.size() * 4 == want.size() && !std::memcmp(FakeGraphics::pixels.data(), want.data(), want.size()), "the name");
    const int copies = runtime.releases;
    Sleep(500);
    for (int i = 0; i < 100; ++i) hud.Layer(frame, true, 0);
    Check(runtime.releases == copies, "no copies while the same people speak");
    srs.Say("");
    Check(within(3000, false), "gone when nobody speaks");
    settings.sample = true;
    hud.SetSettings(true, settings);
    Check(within(3000, true), "sample names");
    hud.SetSettings(false, settings);
    Check(!hud.Layer(frame, true, 0), "the master switch");
    hud.SetSettings(true, settings);
    Check(within(3000, true), "and back");
    const auto stopping = GetTickCount64();
    hud.Shutdown();
    Check(GetTickCount64() - stopping < 500 && runtime.objects == 0, "stops at once and gives everything back");
    std::cout << "SRS names passed\n";
}
} // namespace

int main(int argc, char** argv) {
    WSADATA data{};
    Check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Winsock");
    const std::string api = argc > 1 && std::string(argv[1]) != "draw" ? argv[1] : "";
    if (api.empty()) {
        TestStatus();
        TestRows();
        TestRaster(argc > 2 ? argv[2] : nullptr);
        TestSrsNames();
    }
    Run(api, kRgba);
    Run(api, kBgra);
    return 0;
}
