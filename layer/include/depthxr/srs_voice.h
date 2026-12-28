#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "depthxr/settings.h"

namespace depthxr {

class Logger;

// Who is speaking on SRS (IL-2 SimpleRadio Standalone, Community Edition
// 1.0.6 on), read from the client's local status API: GET /status on
// 127.0.0.1. SRS names a speaker only where its own window would.
struct SrsSpeaker {
    std::string name;   // empty: SRS does not show who it is
    std::string detail; // "Ch 2" or "Intercom"
    bool self{false};
    bool operator==(const SrsSpeaker&) const = default;
};
struct SrsStatus {
    bool connected{false};
    std::vector<SrsSpeaker> speakers;
};
// Nothing for text that is not SRS's status.
std::optional<SrsStatus> ParseSrsStatus(std::string_view json);

struct VoiceRow {
    std::string name, detail;
    bool speaking{true}; // false: just stopped, drawn faded
    bool operator==(const VoiceRow&) const = default;
};
// The rows as kWidth x kHeight RGBA pixels, sRGB, colour premultiplied in
// linear light. `opacity` (0-100) is the panels' background.
struct VoicePicture {
    static constexpr int kWidth = 1024;
    static constexpr int kHeight = 704;
    std::uint32_t id{0}; // changes with the pixels
    std::vector<std::uint8_t> pixels;
};
std::vector<std::uint8_t> RasterizeVoiceRows(const std::vector<VoiceRow>& rows, int opacity);

// Which rows show: speakers in the order they started, each kept for the hold
// time after their last word.
class VoiceRows {
  public:
    const std::vector<VoiceRow>& Update(const std::vector<SrsSpeaker>& speakers, std::uint64_t now_ms,
                                        std::uint64_t hold_ms, bool show_self);

  private:
    struct Entry {
        SrsSpeaker speaker;
        std::uint64_t last{0};
    };
    std::vector<Entry> entries_;
    std::vector<VoiceRow> rows_;
};

// Polls SRS and draws the names on a thread of its own: the game's threads
// only pick up the finished picture.
class SrsVoice {
  public:
    ~SrsVoice() { Stop(); }
    // Any time: applies to the next poll. The thread starts with the first
    // enabled settings and idles while they are off.
    void Update(const VoiceHudSettings& settings, Logger* logger);
    void Stop();
    // The names to show now, or none.
    std::shared_ptr<const VoicePicture> Picture() const;

  private:
    void Run();

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    VoiceHudSettings settings_;
    Logger* logger_{nullptr};
    std::shared_ptr<const VoicePicture> picture_;
};

} // namespace depthxr
