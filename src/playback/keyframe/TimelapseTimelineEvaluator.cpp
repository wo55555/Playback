#include "TimelapseTimelineEvaluator.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>

namespace playback::keyframe {
namespace {

using state::editing::model::clampTimelapseOutputTicks;
using state::editing::model::MaxTimelapseOutputTicks;
using state::editing::model::MaxTimelapseSpeed;
using state::editing::model::MinTimelapseOutputTicks;
using state::editing::model::MinTimelapseSpeed;
using state::editing::model::TimelapseTrack;

[[nodiscard]] bool isSegmentValid(int startTick, int endTick, int startOutputTicks, int endOutputTicks) noexcept {
    return endTick > startTick && endOutputTicks > startOutputTicks;
}

[[nodiscard]] double
computeSegmentSpeed(int startTick, int endTick, int startOutputTicks, int endOutputTicks) noexcept {
    if (!isSegmentValid(startTick, endTick, startOutputTicks, endOutputTicks)) return 1.0;
    double const raw =
        static_cast<double>(endTick - startTick) / static_cast<double>(endOutputTicks - startOutputTicks);
    return std::clamp(raw, MinTimelapseSpeed, MaxTimelapseSpeed);
}

[[nodiscard]] std::optional<std::pair<
    std::map<int, state::editing::model::TimelapseKeyframe>::const_iterator,
    std::map<int, state::editing::model::TimelapseKeyframe>::const_iterator>>
findSegmentAt(TimelapseTrack const& track, long double replayTick) noexcept {
    if (!track.enabled || track.keysByTick.size() < 2 || !std::isfinite(replayTick)) return std::nullopt;
    auto const& keys = track.keysByTick;
    if (replayTick < static_cast<long double>(keys.begin()->first)
        || replayTick >= static_cast<long double>(keys.rbegin()->first)) {
        return std::nullopt;
    }
    auto const upper = keys.upper_bound(static_cast<int>(std::floor(replayTick)));
    if (upper == keys.begin() || upper == keys.end()) return std::nullopt;
    auto const left  = std::prev(upper);
    auto const right = upper;
    if (!isSegmentValid(left->first, right->first, left->second.outputTicks, right->second.outputTicks)) {
        return std::nullopt;
    }
    return std::pair{left, right};
}

[[nodiscard]] std::string_view trimWhitespace(std::string_view view) noexcept {
    auto const isSpace = [](unsigned char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!view.empty() && isSpace(static_cast<unsigned char>(view.front()))) view.remove_prefix(1);
    while (!view.empty() && isSpace(static_cast<unsigned char>(view.back()))) view.remove_suffix(1);
    return view;
}

[[nodiscard]] std::optional<int64_t> parseNonNegativeInt(std::string_view token) noexcept {
    if (token.empty()) return std::nullopt;
    for (char c : token) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    int64_t    value = 0;
    auto const res   = std::from_chars(token.data(), token.data() + token.size(), value);
    if (res.ec != std::errc{} || res.ptr != token.data() + token.size() || value < 0) return std::nullopt;
    return value;
}

struct DecimalTicks {
    int64_t     wholeTicks{};
    std::string fraction; // Decimal digits of a tick, most significant first, stored as values 0..9.

    bool add(std::string_view token, int ticksPerUnit, bool clockSeconds = false) {
        auto const dot   = token.find('.');
        auto const whole = token.substr(0, dot);
        if (whole.empty()) return false;
        int64_t units = 0;
        for (char c : whole) {
            if (c < '0' || c > '9') return false;
            units = std::min<int64_t>(MaxTimelapseOutputTicks, units * 10 + (c - '0'));
        }
        if (clockSeconds && units >= 60) return false;

        int carry = 0;
        if (dot != std::string_view::npos) {
            auto const digits = token.substr(dot + 1);
            if (digits.empty()) return false;
            if (digits.size() > fraction.size()) fraction.resize(digits.size(), 0);
            // Add right to left so even sub-millisecond terms can carry into a half tick.
            for (size_t i = digits.size(); i > 0; --i) {
                char const c = digits[i - 1];
                if (c < '0' || c > '9') return false;
                int const sum   = (c - '0') * ticksPerUnit + fraction[i - 1] + carry;
                fraction[i - 1] = static_cast<char>(sum % 10);
                carry           = sum / 10;
            }
        }
        wholeTicks = std::min<int64_t>(MaxTimelapseOutputTicks, wholeTicks + units * ticksPerUnit + carry);
        return true;
    }

    int rounded() const noexcept {
        return clampTimelapseOutputTicks(static_cast<int>(wholeTicks) + (!fraction.empty() && fraction.front() >= 5));
    }
};

} // namespace

std::vector<TimelapseSegment> collectTimelapseSegments(TimelapseTrack const& track) {
    std::vector<TimelapseSegment> segments;
    if (track.keysByTick.size() < 2) return segments;
    segments.reserve(track.keysByTick.size() - 1);
    for (auto left = track.keysByTick.begin(), right = std::next(left); right != track.keysByTick.end();
         left = right, ++right) {
        int const    startTick   = left->first;
        int const    endTick     = right->first;
        int const    startOutput = left->second.outputTicks;
        int const    endOutput   = right->second.outputTicks;
        bool const   valid       = isSegmentValid(startTick, endTick, startOutput, endOutput);
        double const speed       = computeSegmentSpeed(startTick, endTick, startOutput, endOutput);
        segments.push_back(TimelapseSegment{startTick, endTick, startOutput, endOutput, valid, speed});
    }
    return segments;
}

bool hasValidTimelapseSegment(TimelapseTrack const& track) noexcept {
    if (track.keysByTick.size() < 2) return false;
    for (auto left = track.keysByTick.begin(), right = std::next(left); right != track.keysByTick.end();
         left = right, ++right) {
        if (isSegmentValid(left->first, right->first, left->second.outputTicks, right->second.outputTicks)) {
            return true;
        }
    }
    return false;
}

bool hasActiveTimelapseTrack(TimelapseTrack const& track) noexcept {
    return track.enabled && hasValidTimelapseSegment(track);
}

bool hasActiveTimelapseTrack(state::editing::model::EditorStateExt const& project) noexcept {
    return hasActiveTimelapseTrack(project.timelapseTrack);
}

std::optional<double> sampleTimelapseSpeedAt(TimelapseTrack const& track, long double replayTick) noexcept {
    auto const seg = findSegmentAt(track, replayTick);
    if (!seg) return std::nullopt;
    auto const [left, right] = *seg;
    return computeSegmentSpeed(left->first, right->first, left->second.outputTicks, right->second.outputTicks);
}

TimelapseEvaluation evaluateTimelapseAt(TimelapseTrack const& track, long double replayTick) noexcept {
    auto const seg = findSegmentAt(track, replayTick);
    if (!seg) return {};
    auto const [left, right] = *seg;
    int const    startTick   = left->first;
    int const    endTick     = right->first;
    int const    deltaOut    = right->second.outputTicks - left->second.outputTicks;
    double const speed = computeSegmentSpeed(startTick, endTick, left->second.outputTicks, right->second.outputTicks);
    return TimelapseEvaluation{true, speed, startTick, endTick, deltaOut};
}

TimelapseEvaluation
evaluateTimelapseAt(state::editing::model::EditorStateExt const& project, long double replayTick) noexcept {
    return evaluateTimelapseAt(project.timelapseTrack, replayTick);
}

int suggestTimelapseOutputTicks(TimelapseTrack const& track, int tick) noexcept {
    if (track.keysByTick.empty()) return 0;
    if (auto const exact = track.keysByTick.find(tick); exact != track.keysByTick.end()) {
        return clampTimelapseOutputTicks(exact->second.outputTicks);
    }

    auto const lower = track.keysByTick.lower_bound(tick);
    auto const upper = track.keysByTick.upper_bound(tick);

    if (lower == track.keysByTick.begin()) {
        int const nextTick = upper->first;
        int const nextOut  = upper->second.outputTicks;
        return clampTimelapseOutputTicks(std::max(0, nextOut - std::max(20, (nextTick - tick) / 10)));
    }

    auto const prev = std::prev(lower);
    if (upper == track.keysByTick.end()) {
        int const prevTick = prev->first;
        int const prevOut  = prev->second.outputTicks;
        return clampTimelapseOutputTicks(prevOut + std::max(20, (tick - prevTick) / 10));
    }

    int const prevTick = prev->first;
    int const nextTick = upper->first;
    int const prevOut  = prev->second.outputTicks;
    int const nextOut  = upper->second.outputTicks;
    if (nextOut > prevOut + 1) {
        double const ratio  = static_cast<double>(tick - prevTick) / static_cast<double>(nextTick - prevTick);
        int const    interp = prevOut + static_cast<int>(std::llround(ratio * static_cast<double>(nextOut - prevOut)));
        return clampTimelapseOutputTicks(std::clamp(interp, prevOut + 1, nextOut - 1));
    }
    return clampTimelapseOutputTicks(prevOut + 1);
}

std::optional<int> parseTimelapseDurationTicks(std::string_view text) noexcept try {
    std::string_view const trimmed = trimWhitespace(text);
    if (trimmed.empty()) return std::nullopt;

    if (trimmed.back() == 't' || trimmed.back() == 'T') {
        auto const num = parseNonNegativeInt(trimWhitespace(trimmed.substr(0, trimmed.size() - 1)));
        if (!num) return std::nullopt;
        return clampTimelapseOutputTicks(
            static_cast<int>(std::clamp<int64_t>(*num, MinTimelapseOutputTicks, MaxTimelapseOutputTicks))
        );
    }

    DecimalTicks total;
    if (trimmed.find(':') != std::string_view::npos) {
        std::string_view parts[3];
        size_t           partCount = 0;
        size_t           start     = 0;
        while (true) {
            size_t const pos = trimmed.find(':', start);
            if (partCount >= 3) return std::nullopt;
            if (pos == std::string_view::npos) {
                parts[partCount++] = trimmed.substr(start);
                break;
            }
            parts[partCount++] = trimmed.substr(start, pos - start);
            start              = pos + 1;
        }
        auto const mm = parseNonNegativeInt(parts[partCount - 2]);
        if (!mm || (partCount == 3 && *mm >= 60)) return std::nullopt;
        total.wholeTicks = std::min<int64_t>(*mm, MaxTimelapseOutputTicks) * 1200;
        if (partCount == 3) {
            auto const hh = parseNonNegativeInt(parts[0]);
            if (!hh) return std::nullopt;
            total.wholeTicks += std::min<int64_t>(*hh, MaxTimelapseOutputTicks) * 72000;
        }
        if (!total.add(parts[partCount - 1], 20, true)) return std::nullopt;
        return total.rounded();
    }

    bool hasAlpha = false;
    for (char c : trimmed) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            hasAlpha = true;
            break;
        }
    }

    if (hasAlpha) {
        size_t idx          = 0;
        bool   parsedAny    = false;
        while (idx < trimmed.size()) {
            while (idx < trimmed.size() && (trimmed[idx] == ' ' || trimmed[idx] == '\t')) ++idx;
            if (idx >= trimmed.size()) break;

            size_t const numStart = idx;
            while (idx < trimmed.size() && ((trimmed[idx] >= '0' && trimmed[idx] <= '9') || trimmed[idx] == '.')) {
                ++idx;
            }
            if (idx == numStart || idx >= trimmed.size()) return std::nullopt;
            auto const token = trimmed.substr(numStart, idx - numStart);

            char const unit = trimmed[idx++];
            int        ticksPerUnit;
            if (unit == 'h' || unit == 'H') ticksPerUnit = 72000;
            else if (unit == 'm' || unit == 'M') ticksPerUnit = 1200;
            else if (unit == 's' || unit == 'S') ticksPerUnit = 20;
            else return std::nullopt;

            if (!total.add(token, ticksPerUnit)) return std::nullopt;
            parsedAny     = true;
        }
        if (!parsedAny) return std::nullopt;
        return total.rounded();
    }

    if (!total.add(trimmed, 20)) return std::nullopt;
    return total.rounded();
} catch (std::bad_alloc const&) {
    return std::nullopt;
} catch (std::length_error const&) {
    return std::nullopt;
}

} // namespace playback::keyframe
