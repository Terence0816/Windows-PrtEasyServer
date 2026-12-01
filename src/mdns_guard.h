#pragma once

// Platform-independent mDNS question validation and send throttling.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mdns {

inline constexpr std::uint16_t kPtr = 12;
inline constexpr std::uint16_t kTxt = 16;
inline constexpr std::uint16_t kSrv = 33;
inline constexpr std::uint16_t kAny = 255;
inline constexpr char kIpp[] = "_ipp._tcp.local";
inline constexpr char kUniversal[] = "_universal._sub._ipp._tcp.local";
inline constexpr char kPrint[] = "_print._sub._ipp._tcp.local";
inline constexpr char kPrinter[] = "_printer._tcp.local";

inline std::uint16_t U16(std::string_view data, std::size_t pos) {
    return static_cast<std::uint16_t>(
        (static_cast<unsigned char>(data[pos]) << 8) |
        static_cast<unsigned char>(data[pos + 1]));
}

inline std::string LowerAscii(std::string value) {
    for (char& ch : value) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return value;
}

// Decode labels and compressed names with strict bounds, backwards-only
// pointers, a finite hop count and the DNS 255-byte expanded-name limit.
inline bool ReadName(std::string_view packet, std::size_t& pos, std::string& name) {
    std::size_t cursor = pos;
    std::size_t expanded = 1;
    std::size_t hops = 0;
    bool jumped = false;
    name.clear();
    while (cursor < packet.size()) {
        const unsigned char len = static_cast<unsigned char>(packet[cursor]);
        if ((len & 0xc0) == 0xc0) {
            if (cursor + 1 >= packet.size() || ++hops > 32) return false;
            const std::size_t target = ((len & 0x3f) << 8) |
                static_cast<unsigned char>(packet[cursor + 1]);
            if (target < 12 || target >= cursor) return false;
            if (!jumped) pos = cursor + 2;
            jumped = true;
            cursor = target;
            continue;
        }
        if ((len & 0xc0) != 0 || cursor + 1 + len > packet.size()) return false;
        ++cursor;
        if (!len) {
            if (!jumped) pos = cursor;
            return true;
        }
        expanded += 1 + len;
        if (expanded > 255) return false;
        if (!name.empty()) name.push_back('.');
        const auto label = packet.substr(cursor, len);
        // Service/instance names generated here never have literal dots in a label.
        if (label.find('.') != std::string_view::npos ||
            label.find('\0') != std::string_view::npos) return false;
        name.append(label.data(), label.size());
        cursor += len;
    }
    return false;
}

struct Question {
    std::string name;
    std::string wireName; // Preserve original case in legacy unicast questions.
    std::string service;
    std::uint16_t type = 0;
    std::uint16_t qclass = 0;
    bool unicast = false;
    bool instance = false;
};

struct Query {
    std::uint16_t id = 0;
    std::vector<Question> questions;
};

inline bool Classify(Question& q) {
    q.wireName = q.name;
    q.name = LowerAscii(q.name);
    if (q.qclass != 1 && q.qclass != 255) return false;
    if (q.type == kPtr || q.type == kAny) {
        for (const char* service : {kIpp, kUniversal, kPrint, kPrinter}) {
            if (q.name == service) {
                q.service = service;
                return true;
            }
        }
    }
    if (q.type != kSrv && q.type != kTxt && q.type != kAny) return false;
    const std::size_t dot = q.name.find('.');
    if (dot == std::string::npos || dot == 0) return false;
    const std::string suffix = q.name.substr(dot + 1);
    if (suffix != kIpp && suffix != kPrinter) return false;
    q.service = suffix;
    q.instance = true;
    return true;
}

// Never treat a response (including our own multicast announcement) as a
// query. Inspect ONLY the question section; known-answer RRs are not requests.
inline bool ParseQuery(std::string_view packet, Query& out) {
    out = Query{};
    if (packet.size() < 12) return false;
    const std::uint16_t flags = U16(packet, 2);
    if (flags & 0xF800) return false;  // QR=1 or nonstandard opcode
    const std::uint16_t count = U16(packet, 4);
    if (!count || count > 64 || count > (packet.size() - 12) / 5) return false;
    Query result;
    result.id = U16(packet, 0);
    std::size_t pos = 12;
    for (std::uint16_t i = 0; i < count; ++i) {
        Question q;
        if (!ReadName(packet, pos, q.name) || packet.size() - pos < 4) return false;
        q.type = U16(packet, pos);
        const std::uint16_t rawClass = U16(packet, pos + 2);
        q.qclass = rawClass & 0x7fff;
        q.unicast = (rawClass & 0x8000) != 0;
        pos += 4;
        if (!Classify(q)) continue;
        // Prefer multicast when the same question is present in both forms.
        auto existing = std::find_if(result.questions.begin(), result.questions.end(),
            [&q](const Question& old) {
                return old.name == q.name && old.type == q.type && old.qclass == q.qclass;
            });
        if (existing == result.questions.end()) {
            result.questions.push_back(std::move(q));
        } else {
            existing->unicast = existing->unicast && q.unicast;
        }
    }
    if (result.questions.empty()) return false;
    out = std::move(result);
    return true;
}

// Sliding one-second packet budget shared by all announcements and replies.
// The caller waits briefly before sending; the limit is not a per-client map.
class PacketBudget {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kPacketsPerSecond = 64;
    bool TryAcquire(Clock::time_point now) {
        while (!sent_.empty() && now - sent_.front() >= std::chrono::seconds(1)) {
            sent_.pop_front();
        }
        if (sent_.size() >= kPacketsPerSecond) return false;
        sent_.push_back(now);
        return true;
    }
private:
    std::deque<Clock::time_point> sent_;
};

inline bool MatchesSubnet(std::uint32_t local, unsigned int prefix, std::uint32_t peer) {
    if (prefix == 0 || prefix > 32) return false;
    const auto mask = static_cast<std::uint32_t>(0xffffffffu << (32 - prefix));
    return (local & mask) == (peer & mask);
}

}  // namespace mdns
