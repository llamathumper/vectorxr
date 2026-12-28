#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <openxr/openxr.h>

#include "depthxr/osd_graphics.h"
#include "depthxr/osd_renderer.h"
#include "depthxr/srs_voice.h"

namespace depthxr {

class Logger;
class GameContextLock;

// The picture VoiceHUD.exe publishes: who is speaking on SRS (and its other
// voice apps). The layout is VoiceHUD's common/shm.h; change both together.
struct VoiceHudShared {
    static constexpr std::uint32_t kMagic = 0x44554856; // "VHUD"
    static constexpr int kWidth = 1024;
    static constexpr int kHeight = 704;
    static constexpr const wchar_t* kMappingName = L"Local\\VoiceHUD.Frame.v1";

    std::uint32_t magic;
    volatile long sequence;           // odd while VoiceHUD writes
    volatile std::uint64_t app_beat;  // GetTickCount64 of VoiceHUD
    volatile std::uint64_t layer_beat; // GetTickCount64 of the last frame here
    std::uint32_t visible;
    std::uint32_t image_id;    // changes with the pixels
    std::uint32_t world_fixed; // 0: follows the head, 1: stays where pinned
    std::uint32_t pin_count;   // changes when the user pins again
    float position[3];         // metres from the head (or the pinned head pose)
    float orientation[4];      // x y z w
    float size[2];             // metres
    char layer_info[160];      // shown in VoiceHUD's window
    std::uint8_t pixels[kWidth * kHeight * 4]; // RGBA, sRGB, premultiplied
};

// Shows who is speaking as a quad layer of the layer's own, beside the OSD and
// with its upload paths (Direct3D 11, Direct3D 12, Vulkan). The names come from
// SRS (srs_voice.h, core.voiceHud), or, while the VoiceHUD app runs, from its
// picture, which also has Discord and TeamSpeak. Nothing is drawn, and next to
// nothing is spent, while nobody speaks. A picture is copied only when it
// changes.
class VoiceHudRenderer {
  public:
    explicit VoiceHudRenderer(std::wstring mapping_name = VoiceHudShared::kMappingName);
    ~VoiceHudRenderer();

    void Initialize(XrSession session, const void* binding_chain, std::uint32_t max_layers, OsdDispatch api,
                    Logger* logger, std::string application);
    void Initialize(XrSession session, std::unique_ptr<OsdGraphics> graphics, std::string unsupported,
                    std::uint32_t max_layers, OsdDispatch api, Logger* logger, std::string application);
    void Shutdown();
    // `enabled` is the runtime master switch ("VectorXR Enabled"). Applies at once.
    void SetSettings(bool enabled, const VoiceHudSettings& settings);
    // The quad for a frame about to go to the runtime, or none. `other_layers`
    // is what else the layer adds. Called where the OSD's Append is; the quad
    // stays valid until the next call or Shutdown. Direct3D 11 takes the
    // game's device's lock before this object's (GameContextLock).
    const XrCompositionLayerBaseHeader* Layer(const XrFrameEndInfo& info, bool should_render,
                                              std::uint32_t other_layers);
    // The runtime's answer to an xrEndFrame that carried the quad. The frame
    // is never sent again: a refused quad sits out for a while, and for the
    // rest of the session after the third refusal.
    void SubmissionResult(XrResult result);

  private:
    // What to show in a frame, whichever side drew it.
    struct Source {
        const std::uint8_t* pixels{nullptr};
        std::uint64_t id{0}; // never 0, and never the same for two pictures
        XrPosef pose{{0, 0, 0, 1}, {0, 0, 0}};
        XrExtent2Df size{0, 0};
        VoiceHudShared* shared{nullptr}; // VoiceHUD's, or none for the layer's own
    };
    VoiceHudShared* FindApp(std::uint64_t now);
    void ShutdownLocked();
    void ApplyLocked();
    void FailLocked(const std::string& what, XrResult result);
    bool CreateResourcesLocked();
    bool CopyPictureLocked(const Source& source);
    void UploadLocked();
    bool AnchorLocked(XrTime display_time);
    void ReportLocked(const std::string& text);

    const std::wstring mapping_name_;
    const std::unique_ptr<GameContextLock> context_lock_;
    std::atomic<bool> enabled_{true};
    // Read before mutex_ is taken, so it lives until destruction once mapped.
    std::atomic<VoiceHudShared*> shared_{nullptr};
    std::atomic<std::uint64_t> next_open_{0};
    // The picture on screen, 0 for none yet.
    std::atomic<std::uint64_t> shown_id_{0};
    SrsVoice srs_;

    mutable std::mutex mutex_;
    XrSession session_{XR_NULL_HANDLE};
    XrSwapchain swapchain_{XR_NULL_HANDLE};
    XrSpace view_{XR_NULL_HANDLE}, local_{XR_NULL_HANDLE};
    std::unique_ptr<OsdGraphics> graphics_;
    OsdDispatch api_;
    std::uint32_t max_layers_{0};
    Logger* logger_{nullptr};
    std::string application_;
    bool rgba_{false}, failed_{false}, reported_{false}, app_layer_{false};
    std::optional<std::uint32_t> acquired_;
    bool waited_{false};
    std::vector<std::uint32_t> picture_;
    bool picture_pending_{false};
    std::uint64_t picture_id_{0};
    VoiceHudSettings settings_;
    bool anchored_{false};
    std::uint32_t anchor_pin_{0};
    XrPosef anchor_{{0, 0, 0, 1}, {0, 0, 0}};
    int refusals_{0};
    int sit_out_{0};
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

} // namespace depthxr
