#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "depthxr/srs_voice.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>

#include "depthxr/logger.h"

namespace depthxr {
namespace {

// ---- SRS's status, as far as it is needed --------------------------------

struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object } type{Type::Null};
    bool boolean{false};
    double number{0};
    std::string text;
    std::vector<Json> items;
    std::map<std::string, Json> fields;
    const Json& operator[](const char* key) const {
        static const Json none;
        const auto it = fields.find(key);
        return it == fields.end() ? none : it->second;
    }
};

class JsonReader {
  public:
    explicit JsonReader(std::string_view text) : text_(text) {}
    bool Read(Json& out) { return Value(out, 0) && (Space(), at_ == text_.size()); }

  private:
    void Space() {
        while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\n' || text_[at_] == '\r' || text_[at_] == '\t')) ++at_;
    }
    bool Take(char c) {
        Space();
        if (at_ >= text_.size() || text_[at_] != c) return false;
        ++at_;
        return true;
    }
    bool Word(std::string_view word) {
        if (text_.substr(at_, word.size()) != word) return false;
        at_ += word.size();
        return true;
    }
    bool Hex(unsigned& code) {
        if (at_ + 4 > text_.size()) return false;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[at_++];
            if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
            code = code * 16 + static_cast<unsigned>(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        return true;
    }
    static void Utf8(unsigned code, std::string& out) {
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xc0 | code >> 6);
            out += static_cast<char>(0x80 | (code & 63));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xe0 | code >> 12);
            out += static_cast<char>(0x80 | (code >> 6 & 63));
            out += static_cast<char>(0x80 | (code & 63));
        } else {
            out += static_cast<char>(0xf0 | code >> 18);
            out += static_cast<char>(0x80 | (code >> 12 & 63));
            out += static_cast<char>(0x80 | (code >> 6 & 63));
            out += static_cast<char>(0x80 | (code & 63));
        }
    }
    bool String(std::string& out) {
        if (!Take('"')) return false;
        while (at_ < text_.size()) {
            const char c = text_[at_++];
            if (c == '"') return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at_ >= text_.size()) return false;
            const char escape = text_[at_++];
            switch (escape) {
            case 'n': case 'r': case 't': case 'b': case 'f': out += ' '; break;
            case 'u': {
                unsigned code = 0;
                if (!Hex(code)) return false;
                if (code >= 0xd800 && code < 0xdc00 && Word("\\u")) {
                    unsigned low = 0;
                    if (!Hex(low)) return false;
                    code = low >= 0xdc00 && low < 0xe000 ? 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00) : 0xfffd;
                } else if (code >= 0xd800 && code < 0xe000) {
                    code = 0xfffd;
                }
                Utf8(code, out);
                break;
            }
            default: out += escape;
            }
        }
        return false;
    }
    bool Value(Json& out, int depth) {
        Space();
        if (at_ >= text_.size() || depth > 16) return false;
        const char c = text_[at_];
        if (c == '"') {
            out.type = Json::Type::String;
            return String(out.text);
        }
        if (c == '{') {
            ++at_;
            out.type = Json::Type::Object;
            if (Take('}')) return true;
            do {
                std::string key;
                Space();
                if (!String(key) || !Take(':') || !Value(out.fields[key], depth + 1)) return false;
            } while (Take(','));
            return Take('}');
        }
        if (c == '[') {
            ++at_;
            out.type = Json::Type::Array;
            if (Take(']')) return true;
            do {
                if (!Value(out.items.emplace_back(), depth + 1)) return false;
            } while (Take(','));
            return Take(']');
        }
        if (Word("null")) return true;
        if (Word("true") || Word("false")) {
            out.type = Json::Type::Bool;
            out.boolean = c == 't';
            return true;
        }
        const std::size_t end = text_.find_first_not_of("+-.0123456789eE", at_);
        const std::string digits(text_.substr(at_, end == std::string_view::npos ? end : end - at_));
        char* stop = nullptr;
        out.number = std::strtod(digits.c_str(), &stop);
        if (digits.empty() || *stop) return false;
        at_ += digits.size();
        out.type = Json::Type::Number;
        return true;
    }
    std::string_view text_;
    std::size_t at_{0};
};

std::string RadioName(const Json& radio) {
    if (radio["modulation"].text == "INTERCOM") return "Intercom";
    const Json& channel = radio["channel"];
    return channel.type == Json::Type::Number && channel.number >= 1 && channel.number < 1000
               ? "Ch " + std::to_string(static_cast<int>(channel.number))
               : std::string();
}

// ---- One request ----------------------------------------------------------

class Socket {
  public:
    Socket() : handle_(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        u_long nonblocking = 1;
        if (handle_ != INVALID_SOCKET) ioctlsocket(handle_, FIONBIO, &nonblocking);
    }
    ~Socket() {
        if (handle_ != INVALID_SOCKET) closesocket(handle_);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    SOCKET Get() const { return handle_; }

  private:
    SOCKET handle_;
};

// Waits in short slices, so stopping never has to wait for SRS.
bool WaitFor(SOCKET socket, bool write, std::uint64_t deadline, const std::atomic<bool>& stop) {
    while (!stop && GetTickCount64() < deadline) {
        fd_set ready, failed;
        FD_ZERO(&ready);
        FD_ZERO(&failed);
        FD_SET(socket, &ready);
        FD_SET(socket, &failed);
        timeval slice{0, 20000};
        const int count = select(0, write ? nullptr : &ready, write ? &ready : nullptr, &failed, &slice);
        if (count < 0 || (count > 0 && FD_ISSET(socket, &failed))) return false;
        if (count > 0) return true;
    }
    return false;
}

std::optional<std::string> FetchStatus(int port, const std::atomic<bool>& stop) {
    constexpr std::size_t kMaxReply = 4u << 20;
    const Socket socket;
    if (socket.Get() == INVALID_SOCKET) return std::nullopt;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const std::uint64_t deadline = GetTickCount64() + 1000;
    if (connect(socket.Get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0 &&
        (WSAGetLastError() != WSAEWOULDBLOCK || !WaitFor(socket.Get(), true, deadline, stop))) {
        return std::nullopt;
    }
    constexpr std::string_view request = "GET /status HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (send(socket.Get(), request.data(), static_cast<int>(request.size()), 0) != static_cast<int>(request.size())) return std::nullopt;
    std::string reply;
    std::array<char, 16384> buffer;
    while (WaitFor(socket.Get(), false, deadline, stop)) {
        const int count = recv(socket.Get(), buffer.data(), static_cast<int>(buffer.size()), 0);
        if (count == 0) {
            const std::size_t body = reply.find("\r\n\r\n");
            if (body == std::string::npos || reply.compare(0, 5, "HTTP/") != 0 || reply.compare(8, 5, " 200 ") != 0) return std::nullopt;
            return reply.substr(body + 4);
        }
        if (count < 0) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return std::nullopt;
        }
        reply.append(buffer.data(), static_cast<std::size_t>(count));
        if (reply.size() > kMaxReply) return std::nullopt;
    }
    return std::nullopt;
}

// ---- Drawing --------------------------------------------------------------

constexpr int kRowStep = 88, kRowHeight = 76, kRowTop = 6, kRowLeft = 4, kTextLeft = 92, kRadius = 18;
constexpr int kMaxRows = VoicePicture::kHeight / kRowStep;
constexpr int kIcon = 56;

float Linear(int value) {
    const float v = static_cast<float>(value) / 255.0f;
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

// White text on black, read back as coverage.
class TextMask {
  public:
    TextMask() : dc_(CreateCompatibleDC(nullptr)) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = VoicePicture::kWidth;
        info.bmiHeader.biHeight = -VoicePicture::kHeight;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        bitmap_ = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits_), nullptr, 0);
        if (dc_ && bitmap_) {
            old_ = SelectObject(dc_, bitmap_);
            SetBkMode(dc_, TRANSPARENT);
            SetTextColor(dc_, RGB(255, 255, 255));
        }
    }
    ~TextMask() {
        if (old_) SelectObject(dc_, old_);
        if (bitmap_) DeleteObject(bitmap_);
        if (dc_) DeleteDC(dc_);
    }
    TextMask(const TextMask&) = delete;
    TextMask& operator=(const TextMask&) = delete;
    bool Valid() const { return old_ != nullptr; }
    // Draws one line, cut with an ellipsis at `limit`, and returns its width.
    int Text(int x, int y, int height, int limit, int size, bool bold, const std::string& text) {
        const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring wide(static_cast<std::size_t>(std::max(count, 0)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), count);
        const HFONT font = CreateFontW(-size, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        const HGDIOBJ previous = SelectObject(dc_, font);
        SIZE extent{};
        GetTextExtentPoint32W(dc_, wide.c_str(), static_cast<int>(wide.size()), &extent);
        const int width = std::min(static_cast<int>(extent.cx), limit);
        RECT box{x, y, x + width + 1, y + height};
        DrawTextW(dc_, wide.c_str(), static_cast<int>(wide.size()), &box, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(dc_, previous);
        DeleteObject(font);
        return width;
    }
    float At(int x, int y) const {
        return static_cast<float>(bits_[static_cast<std::size_t>(y) * VoicePicture::kWidth + static_cast<std::size_t>(x)] >> 8 & 255) / 255.0f;
    }

  private:
    HDC dc_{};
    HBITMAP bitmap_{};
    HGDIOBJ old_{};
    std::uint32_t* bits_{};
};

// A loudspeaker with two waves, as coverage in a kIcon square.
const std::array<float, kIcon * kIcon>& SpeakerIcon() {
    static const auto icon = [] {
        const auto inside = [](float x, float y) {
            const float dy = std::fabs(y - 28);
            if (x >= 4 && x < 14 && dy <= 8) return true;
            if (x >= 14 && x <= 27 && dy <= 8 + (x - 14) * 11 / 13) return true;
            const float dx = x - 26, distance = std::sqrt(dx * dx + dy * dy);
            const bool sector = dx > 0 && dy <= dx * 1.25f;
            return sector && ((distance >= 11 && distance <= 16) || (distance >= 21 && distance <= 26));
        };
        std::array<float, kIcon * kIcon> out{};
        for (int y = 0; y < kIcon; ++y) {
            for (int x = 0; x < kIcon; ++x) {
                int hits = 0;
                for (int s = 0; s < 16; ++s) {
                    hits += inside(static_cast<float>(x) + (static_cast<float>(s % 4) + 0.5f) / 4, static_cast<float>(y) + (static_cast<float>(s / 4) + 0.5f) / 4);
                }
                out[static_cast<std::size_t>(y * kIcon + x)] = static_cast<float>(hits) / 16.0f;
            }
        }
        return out;
    }();
    return icon;
}

float RoundedRow(float x, float y, float width) {
    const float half_w = width / 2, half_h = kRowHeight / 2.0f;
    const float qx = std::fabs(x - half_w) - half_w + kRadius, qy = std::fabs(y - half_h) - half_h + kRadius;
    const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::clamp(0.5f - (std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - kRadius), 0.0f, 1.0f);
}

} // namespace

std::optional<SrsStatus> ParseSrsStatus(std::string_view json) {
    Json root;
    if (!JsonReader(json).Read(root) || root["receiving"].type != Json::Type::Array || root["connected"].type != Json::Type::Bool) {
        return std::nullopt;
    }
    SrsStatus status;
    status.connected = root["connected"].boolean;
    for (const Json& receiving : root["receiving"].items) {
        SrsSpeaker speaker{receiving["sentBy"].text, RadioName(receiving), false};
        if (std::find(status.speakers.begin(), status.speakers.end(), speaker) == status.speakers.end()) {
            status.speakers.push_back(std::move(speaker));
        }
    }
    const Json& self = root["self"];
    if (self["transmitting"].type == Json::Type::Object) {
        status.speakers.push_back({self["name"].text, RadioName(self["transmitting"]), true});
    }
    return status;
}

const std::vector<VoiceRow>& VoiceRows::Update(const std::vector<SrsSpeaker>& speakers, std::uint64_t now_ms,
                                               std::uint64_t hold_ms, bool show_self) {
    for (const SrsSpeaker& speaker : speakers) {
        if (speaker.self && !show_self) continue;
        const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) { return entry.speaker == speaker; });
        if (it == entries_.end()) entries_.push_back({speaker, now_ms});
        else it->last = now_ms;
    }
    std::erase_if(entries_, [&](const Entry& entry) { return entry.last != now_ms && now_ms - entry.last > hold_ms; });
    rows_.clear();
    for (const Entry& entry : entries_) {
        rows_.push_back({entry.speaker.name.empty() ? "Name hidden" : entry.speaker.name, entry.speaker.detail, entry.last == now_ms});
    }
    return rows_;
}

std::vector<std::uint8_t> RasterizeVoiceRows(const std::vector<VoiceRow>& rows, int opacity) {
    constexpr int width = VoicePicture::kWidth, height = VoicePicture::kHeight;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * height * 4, 0);
    TextMask mask;
    if (!mask.Valid()) return out;
    // One row says how many more there are.
    std::vector<VoiceRow> shown(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(rows.size(), kMaxRows)));
    if (rows.size() > kMaxRows) shown.back() = {"+" + std::to_string(rows.size() - kMaxRows + 1), "", true};
    struct Box { int width, detail_left; };
    std::vector<Box> boxes;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        const int top = kRowTop + static_cast<int>(i) * kRowStep;
        const int name = mask.Text(kTextLeft, top, kRowHeight, 600, 44, true, shown[i].name);
        const int detail_left = kTextLeft + name + 24;
        const int detail = shown[i].detail.empty() ? 0 : mask.Text(detail_left, top + 4, kRowHeight, width - detail_left - 40, 30, false, shown[i].detail);
        boxes.push_back({(detail ? detail_left + detail : kTextLeft + name) + 28 - kRowLeft, detail_left});
    }
    GdiFlush();
    static const std::array<std::uint8_t, 4097> encode = [] {
        std::array<std::uint8_t, 4097> table{};
        for (int i = 0; i <= 4096; ++i) {
            const float v = static_cast<float>(i) / 4096.0f;
            table[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f) * 255 + 0.5f);
        }
        return table;
    }();
    const std::array<float, 3> back{Linear(12), Linear(16), Linear(22)}, white{1, 1, 1}, accent{Linear(255), Linear(183), Linear(77)};
    const auto& icon = SpeakerIcon();
    for (std::size_t i = 0; i < shown.size(); ++i) {
        const int top = kRowTop + static_cast<int>(i) * kRowStep;
        const float strength = shown[i].speaking ? 1.0f : 0.45f;
        const bool count_row = rows.size() > kMaxRows && i + 1 == shown.size();
        for (int y = 0; y < kRowHeight; ++y) {
            for (int x = 0; x < boxes[i].width; ++x) {
                const int px = kRowLeft + x, py = top + y;
                const float panel = RoundedRow(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, static_cast<float>(boxes[i].width)) *
                                    static_cast<float>(opacity) / 100.0f * strength;
                float ink = 0;
                const std::array<float, 3>* colour = &white;
                const int ix = px - 22, iy = y - 10;
                if (px >= kTextLeft) {
                    ink = mask.At(px, py);
                    if (px >= boxes[i].detail_left - 4) colour = &accent;
                } else if (!count_row && ix >= 0 && ix < kIcon && iy >= 0 && iy < kIcon) {
                    ink = icon[static_cast<std::size_t>(iy * kIcon + ix)];
                    colour = &accent;
                }
                ink *= strength;
                const float alpha = ink + panel * (1 - ink);
                if (alpha <= 0) continue;
                std::uint8_t* pixel = &out[(static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4];
                for (std::size_t c = 0; c < 3; ++c) {
                    const float light = (*colour)[c] * ink + back[c] * panel * (1 - ink);
                    pixel[c] = encode[static_cast<std::size_t>(std::clamp(light, 0.0f, 1.0f) * 4096 + 0.5f)];
                }
                pixel[3] = static_cast<std::uint8_t>(alpha * 255 + 0.5f);
            }
        }
    }
    return out;
}

void SrsVoice::Update(const VoiceHudSettings& settings, Logger* logger) {
    {
        std::scoped_lock lock(mutex_);
        settings_ = settings;
        logger_ = logger;
        if (!settings.enabled) picture_.reset();
        if (settings.enabled && !thread_.joinable()) {
            stop_ = false;
            thread_ = std::thread(&SrsVoice::Run, this);
        }
    }
    wake_.notify_all();
}

void SrsVoice::Stop() {
    std::thread thread;
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
        thread = std::move(thread_);
    }
    wake_.notify_all();
    if (thread.joinable()) thread.join();
    std::scoped_lock lock(mutex_);
    picture_.reset();
}

std::shared_ptr<const VoicePicture> SrsVoice::Picture() const {
    std::scoped_lock lock(mutex_);
    return picture_;
}

void SrsVoice::Run() {
    WSADATA data{};
    const bool network = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    VoiceRows rows;
    std::vector<VoiceRow> drawn;
    int drawn_opacity = -1;
    std::uint32_t id = 0;
    std::shared_ptr<const VoicePicture> picture;
    std::optional<std::string> logged;
    std::uint64_t next_try = 0;
    int misses = 0;
    int port = 0;
    while (!stop_) {
        VoiceHudSettings settings;
        Logger* logger = nullptr;
        {
            std::unique_lock lock(mutex_);
            // A closed SRS is looked for every two seconds; rows still fade meanwhile.
            wake_.wait_for(lock, std::chrono::milliseconds(settings_.enabled ? 150 : 1000), [&] { return stop_.load(); });
            settings = settings_;
            logger = logger_;
        }
        if (stop_ || !settings.enabled) continue;
        if (port != settings.srs_port) next_try = 0, port = settings.srs_port;
        const std::uint64_t now = GetTickCount64();
        std::optional<SrsStatus> status;
        if (network && now >= next_try) {
            if (const auto reply = FetchStatus(port, stop_)) status = ParseSrsStatus(*reply);
            // One slow answer is no reason to look away from who is speaking.
            misses = status ? 0 : misses + 1;
            if (misses >= 3 || (!status && !logged)) next_try = GetTickCount64() + 2000;
            const std::string state = !status && misses < 3 && logged ? *logged
                                      : !status ? "SRS not found (needs SRS Community Edition 1.0.6.0-beta.2 or newer)"
                                      : status->connected ? "connected to SRS, on a server" : "connected to SRS, not on a server";
            if (logger && logged != state) logger->Info("Voice names: " + state);
            logged = state;
        }
        std::vector<VoiceRow> wanted =
            rows.Update(status ? status->speakers : std::vector<SrsSpeaker>{}, now, static_cast<std::uint64_t>(settings.hold_seconds * 1000), settings.show_self);
        if (settings.sample) {
            wanted = {{"Falcon", "Ch 2", true}, {"Otto", "Ch 1", true}, {"Marek", "Intercom", false}};
        }
        if (wanted != drawn || settings.opacity != drawn_opacity) {
            drawn = wanted;
            drawn_opacity = settings.opacity;
            picture.reset();
            if (!drawn.empty()) {
                auto next = std::make_shared<VoicePicture>();
                next->id = ++id;
                next->pixels = RasterizeVoiceRows(drawn, drawn_opacity);
                picture = std::move(next);
            }
        }
        std::scoped_lock lock(mutex_);
        picture_ = settings_.enabled ? picture : nullptr;
    }
    if (network) WSACleanup();
}

} // namespace depthxr
