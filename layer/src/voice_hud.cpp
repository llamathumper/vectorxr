#include <windows.h>
#include <d3d11.h>

#include "depthxr/voice_hud.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "depthxr/game_context_lock.h"
#include "depthxr/logger.h"

namespace depthxr {
static_assert(VoicePicture::kWidth == VoiceHudShared::kWidth && VoicePicture::kHeight == VoiceHudShared::kHeight);
namespace {

// VoiceHUD writes its beat about 20 times a second.
constexpr std::uint64_t kStaleMilliseconds = 3000;
constexpr int kSitOutFrames = 300;
constexpr int kMaxRefusals = 3;

XrVector3f Rotate(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}

XrQuaternionf Multiply(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

long Sequence(VoiceHudShared* shared) { return InterlockedCompareExchange(&shared->sequence, 0, 0); }

} // namespace

VoiceHudRenderer::VoiceHudRenderer(std::wstring mapping_name)
    : mapping_name_(std::move(mapping_name)), context_lock_(std::make_unique<GameContextLock>()) {}

VoiceHudRenderer::~VoiceHudRenderer() {
    Shutdown();
    if (VoiceHudShared* shared = shared_.exchange(nullptr)) {
        UnmapViewOfFile(shared);
    }
}

void VoiceHudRenderer::Initialize(XrSession session, const void* binding_chain, std::uint32_t max_layers,
                                  OsdDispatch api, Logger* logger, std::string application) {
    std::string error;
    auto graphics = CreateOsdGraphics(binding_chain, error);
    Initialize(session, std::move(graphics), std::move(error), max_layers, api, logger, std::move(application));
}

void VoiceHudRenderer::Initialize(XrSession session, std::unique_ptr<OsdGraphics> graphics, std::string unsupported,
                                  std::uint32_t max_layers, OsdDispatch api, Logger* logger,
                                  std::string application) {
    std::scoped_lock lock(mutex_);
    ShutdownLocked();
    session_ = session;
    max_layers_ = max_layers;
    api_ = api;
    logger_ = logger;
    application_ = std::move(application);
    graphics_ = std::move(graphics);
    context_lock_->Set(graphics_ ? graphics_->D3D11Device() : nullptr);
    if (!graphics_ && logger_) {
        logger_->Info("Voice HUD is not available: " + unsupported);
    }
    // VoiceHUD's own OpenXR layer draws the app's picture: showing it twice
    // helps nobody.
    app_layer_ = GetModuleHandleW(L"VoiceHUDLayer.dll") != nullptr;
    if (app_layer_ && logger_) {
        logger_->Info("Voice HUD: VoiceHUD's own OpenXR layer is loaded and draws that app's names.");
    }
    ApplyLocked();
}

void VoiceHudRenderer::SetSettings(bool enabled, const VoiceHudSettings& settings) {
    std::scoped_lock lock(mutex_);
    enabled_.store(enabled, std::memory_order_relaxed);
    settings_ = settings;
    ApplyLocked();
}

// SRS is asked only in a session that can show the names.
void VoiceHudRenderer::ApplyLocked() {
    if (session_ == XR_NULL_HANDLE) return;
    VoiceHudSettings wanted = settings_;
    wanted.enabled = wanted.enabled && graphics_ && enabled_.load(std::memory_order_relaxed);
    srs_.Update(wanted, logger_);
}

void VoiceHudRenderer::Shutdown() {
    std::scoped_lock lock(mutex_);
    ShutdownLocked();
}

// VoiceHUD's shared picture while that app runs. Looked for once a second.
VoiceHudShared* VoiceHudRenderer::FindApp(std::uint64_t now) {
    VoiceHudShared* shared = shared_.load();
    if (!shared && now >= next_open_.load(std::memory_order_relaxed)) {
        next_open_.store(now + 1000, std::memory_order_relaxed);
        std::scoped_lock lock(mutex_);
        if (!(shared = shared_.load())) {
            if (const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, mapping_name_.c_str())) {
                shared = static_cast<VoiceHudShared*>(
                    MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(VoiceHudShared)));
                CloseHandle(mapping);
                if (shared && shared->magic != VoiceHudShared::kMagic) {
                    UnmapViewOfFile(shared);
                    shared = nullptr;
                }
                shared_.store(shared);
            }
        }
    }
    return shared && now <= shared->app_beat + kStaleMilliseconds ? shared : nullptr;
}

void VoiceHudRenderer::ShutdownLocked() {
    srs_.Stop();
    // The copy in flight ends before its target goes.
    if (graphics_) graphics_->Reset();
    if (swapchain_ != XR_NULL_HANDLE && api_.destroy) api_.destroy(swapchain_);
    if (view_ != XR_NULL_HANDLE && api_.destroy_space) api_.destroy_space(view_);
    if (local_ != XR_NULL_HANDLE && api_.destroy_space) api_.destroy_space(local_);
    swapchain_ = XR_NULL_HANDLE;
    view_ = local_ = XR_NULL_HANDLE;
    session_ = XR_NULL_HANDLE;
    graphics_.reset();
    context_lock_->Set(nullptr);
    acquired_.reset();
    waited_ = failed_ = reported_ = picture_pending_ = anchored_ = app_layer_ = false;
    refusals_ = sit_out_ = 0;
    shown_id_.store(0);
}

void VoiceHudRenderer::ReportLocked(const std::string& text) {
    if (logger_) logger_->Info("Voice HUD: " + text);
    if (VoiceHudShared* shared = shared_.load()) {
        std::snprintf(shared->layer_info, sizeof shared->layer_info, "%s: %s", application_.c_str(), text.c_str());
    }
}

void VoiceHudRenderer::FailLocked(const std::string& what, XrResult result) {
    failed_ = true;
    ReportLocked("off for this session, " + what + " failed (" + std::to_string(static_cast<int>(result)) + ")");
}

bool VoiceHudRenderer::CreateResourcesLocked() {
    if (!api_.formats || !api_.create || !api_.images || !api_.acquire || !api_.wait || !api_.release ||
        !api_.destroy || !api_.create_space || !api_.destroy_space || !api_.locate) {
        FailLocked("finding the OpenXR calls", XR_ERROR_FUNCTION_UNSUPPORTED);
        return false;
    }
    std::uint32_t count = 0;
    XrResult result = api_.formats(session_, 0, &count, nullptr);
    std::vector<std::int64_t> formats(count);
    if (XR_SUCCEEDED(result) && count) result = api_.formats(session_, count, &count, formats.data());
    if (XR_FAILED(result) || formats.empty()) {
        FailLocked("xrEnumerateSwapchainFormats", result);
        return false;
    }
    const auto supported = graphics_->Formats();
    const auto format = std::find_if(formats.begin(), formats.end(), [&](std::int64_t candidate) {
        return std::find(supported.begin(), supported.end(), candidate) != supported.end();
    });
    if (format == formats.end()) {
        FailLocked("choosing an sRGB format", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);
        return false;
    }
    rgba_ = graphics_->Rgba(*format);
    graphics_->SetTextureSize(VoiceHudShared::kWidth, VoiceHudShared::kHeight);
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    create.format = *format;
    create.sampleCount = create.faceCount = create.arraySize = create.mipCount = 1;
    create.width = VoiceHudShared::kWidth;
    create.height = VoiceHudShared::kHeight;
    result = api_.create(session_, &create, &swapchain_);
    if (XR_FAILED(result)) {
        swapchain_ = XR_NULL_HANDLE;
        FailLocked("xrCreateSwapchain", result);
        return false;
    }
    std::string error;
    if (!graphics_->Images(swapchain_, api_, error)) {
        FailLocked(error, XR_ERROR_GRAPHICS_DEVICE_INVALID);
        return false;
    }
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.poseInReferenceSpace.orientation.w = 1.0f;
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    result = api_.create_space(session_, &space, &view_);
    if (XR_SUCCEEDED(result)) {
        space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        result = api_.create_space(session_, &space, &local_);
    }
    if (XR_FAILED(result)) {
        FailLocked("xrCreateReferenceSpace", result);
        return false;
    }
    return true;
}

// The picture in the swapchain's channel order. False while VoiceHUD is
// writing it: the next frame tries again.
bool VoiceHudRenderer::CopyPictureLocked(const Source& source) {
    const long before = source.shared ? Sequence(source.shared) : 0;
    if (before & 1) return false;
    constexpr std::size_t count = static_cast<std::size_t>(VoiceHudShared::kWidth) * VoiceHudShared::kHeight;
    picture_.resize(count);
    std::memcpy(picture_.data(), source.pixels, count * 4);
    MemoryBarrier();
    if (source.shared && Sequence(source.shared) != before) {
        picture_pending_ = false; // half old, half new
        return false;
    }
    if (!rgba_) {
        for (std::uint32_t& pixel : picture_) {
            pixel = (pixel & 0xff00ff00u) | ((pixel & 0xffu) << 16) | ((pixel >> 16) & 0xffu);
        }
    }
    picture_id_ = source.id;
    picture_pending_ = true;
    return true;
}

// Whatever cannot finish now (image in use, last copy running) goes on in the
// next frame with the same image: a frame never waits here.
void VoiceHudRenderer::UploadLocked() {
    if (!acquired_) {
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        std::uint32_t index = 0;
        const XrResult result = api_.acquire(swapchain_, &acquire, &index);
        if (XR_FAILED(result)) return FailLocked("xrAcquireSwapchainImage", result);
        acquired_ = index;
        waited_ = false;
    }
    if (!waited_) {
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = 0;
        const XrResult result = api_.wait(swapchain_, &wait);
        if (result == XR_TIMEOUT_EXPIRED) return;
        if (XR_FAILED(result)) return FailLocked("xrWaitSwapchainImage", result);
        waited_ = true;
    }
    std::string error;
    const OsdUpload upload = graphics_->UploadRows(*acquired_, picture_.data(), VoiceHudShared::kHeight, error);
    if (upload == OsdUpload::Busy) return;
    if (upload == OsdUpload::Failed) return FailLocked(error, XR_ERROR_RUNTIME_FAILURE);
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult result = api_.release(swapchain_, &release);
    acquired_.reset();
    if (XR_FAILED(result)) return FailLocked("xrReleaseSwapchainImage", result);
    picture_pending_ = false;
    shown_id_.store(picture_id_);
}

// Pins the picture to where the head is now, keeping only its heading so the
// names stay level.
bool VoiceHudRenderer::AnchorLocked(XrTime display_time) {
    const std::uint32_t pin = shared_.load()->pin_count;
    if (anchored_ && pin == anchor_pin_) return true;
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    constexpr XrSpaceLocationFlags valid =
        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if (XR_FAILED(api_.locate(view_, local_, display_time, &location)) || (location.locationFlags & valid) != valid) {
        return anchored_;
    }
    const XrVector3f forward = Rotate(location.pose.orientation, {0, 0, -1});
    const float yaw = std::atan2(-forward.x, -forward.z);
    anchor_.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
    anchor_.position = location.pose.position;
    anchor_pin_ = pin;
    return anchored_ = true;
}

const XrCompositionLayerBaseHeader* VoiceHudRenderer::Layer(const XrFrameEndInfo& info, bool should_render,
                                                           std::uint32_t other_layers) {
    if (!enabled_.load(std::memory_order_relaxed)) return nullptr;
    const std::uint64_t now = GetTickCount64();
    VoiceHudShared* const shared = FindApp(now);
    std::shared_ptr<const VoicePicture> names; // keeps the pixels through this call
    Source source;
    source.shared = shared;
    if (shared) {
        if (shared->visible) source.pixels = shared->pixels;
        source.id = std::uint64_t{1} << 32 | shared->image_id;
        source.pose = {{shared->orientation[0], shared->orientation[1], shared->orientation[2], shared->orientation[3]},
                       {shared->position[0], shared->position[1], shared->position[2]}};
        source.size = {shared->size[0], shared->size[1]};
    } else if ((names = srs_.Picture())) {
        source.pixels = names->pixels.data();
        source.id = std::uint64_t{2} << 32 | names->id;
    } else {
        return nullptr;
    }

    // Direct3D 11 copies on the game's immediate context: its lock comes
    // before mutex_, and only for a frame with something to copy.
    const bool changed = shown_id_.load() != source.id;
    GameContextHold context_hold;
    if (changed && source.pixels && should_render && context_lock_->Active()) context_hold = context_lock_->Hold();
    std::scoped_lock lock(mutex_);
    if (!graphics_ || session_ == XR_NULL_HANDLE || failed_) return nullptr;
    if (shared) {
        if (app_layer_) return nullptr;
        shared->layer_beat = now;
        if (!reported_) {
            reported_ = true;
            ReportLocked(std::string("HUD active (VectorXR, ") + graphics_->Name() + ")");
        }
    } else {
        // Facing the eyes, that many degrees off the middle of the view.
        constexpr double radians = 3.14159265358979323846 / 180.0;
        const double x = settings_.horizontal_degrees * radians, y = settings_.vertical_degrees * radians;
        const double distance = settings_.distance_meters;
        source.pose.position = {static_cast<float>(distance * std::sin(x) * std::cos(y)), static_cast<float>(distance * std::sin(y)),
                                static_cast<float>(-distance * std::cos(x) * std::cos(y))};
        const XrQuaternionf yaw{0, static_cast<float>(std::sin(-x / 2)), 0, static_cast<float>(std::cos(x / 2))};
        const XrQuaternionf pitch{static_cast<float>(std::sin(y / 2)), 0, 0, static_cast<float>(std::cos(y / 2))};
        source.pose.orientation = Multiply(yaw, pitch);
        source.size.width = static_cast<float>(2 * distance * std::tan(settings_.size_degrees * radians / 2));
        source.size.height = source.size.width * VoiceHudShared::kHeight / VoiceHudShared::kWidth;
    }
    if (!source.pixels || !should_render || info.layerCount == 0) return nullptr;
    if (sit_out_ > 0) {
        --sit_out_;
        return nullptr;
    }
    if (info.layerCount + other_layers >= max_layers_) return nullptr;
    if (swapchain_ == XR_NULL_HANDLE && !CreateResourcesLocked()) return nullptr;
    if (changed) {
        // While an upload is held up, the newest picture replaces the waiting one.
        if (!picture_pending_ || picture_id_ != source.id) CopyPictureLocked(source);
        if (picture_pending_) UploadLocked();
    }
    // Never another source's picture at this one's place.
    if (failed_ || shown_id_.load() >> 32 != source.id >> 32) return nullptr;

    XrPosef pose = source.pose;
    const bool world = shared && shared->world_fixed != 0;
    if (world) {
        if (!AnchorLocked(info.displayTime)) return nullptr;
        const XrVector3f offset = Rotate(anchor_.orientation, pose.position);
        pose.position = {anchor_.position.x + offset.x, anchor_.position.y + offset.y, anchor_.position.z + offset.z};
        pose.orientation = Multiply(anchor_.orientation, pose.orientation);
    }
    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad_.space = world ? local_ : view_;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage.swapchain = swapchain_;
    quad_.subImage.imageRect = {{0, 0}, {VoiceHudShared::kWidth, VoiceHudShared::kHeight}};
    quad_.pose = pose;
    quad_.size = source.size;
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}

void VoiceHudRenderer::SubmissionResult(XrResult result) {
    // Errors of the frame's order or timing, or of the session, are not ours.
    if (result != XR_ERROR_LAYER_INVALID && result != XR_ERROR_LAYER_LIMIT_EXCEEDED &&
        result != XR_ERROR_VALIDATION_FAILURE && result != XR_ERROR_SWAPCHAIN_RECT_INVALID &&
        result != XR_ERROR_POSE_INVALID && result != XR_ERROR_HANDLE_INVALID) {
        return;
    }
    std::scoped_lock lock(mutex_);
    if (++refusals_ >= kMaxRefusals) return FailLocked("showing the names", result);
    sit_out_ = kSitOutFrames;
}

} // namespace depthxr
