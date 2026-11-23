#include "session_track.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <utility>

namespace soma::session {
namespace {

std::string_view Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return text;
}

bool ParseDouble(std::string_view text, double& value) {
    text = Trim(text);
    if (text.empty()) return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
           std::isfinite(value);
}

} // namespace

std::string FormatTrack(const std::vector<TrackSample>& samples) {
    std::string text;
    text.reserve(samples.size() * 64 + 64);
    text += "# tick x y z pitch yaw markers\n";
    char line[192];
    for (const TrackSample& s : samples) {
        const int written = std::snprintf(line, sizeof(line), "%d %.9g %.9g %.9g %.9g %.9g %u\n",
                                          s.tick, s.position[0], s.position[1], s.position[2],
                                          s.pitch, s.yaw, s.markers);
        if (written > 0) text.append(line, static_cast<std::size_t>(written));
    }
    return text;
}

bool ParseTrack(std::string_view text, std::vector<TrackSample>& samples) {
    samples.clear();
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = Trim(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (line.empty() || line.front() == '#') continue;
        double values[7]{};
        std::size_t count = 0;
        while (!line.empty() && count < 7) {
            const std::size_t space = line.find(' ');
            if (!ParseDouble(line.substr(0, space), values[count])) return false;
            ++count;
            line = space == std::string_view::npos ? std::string_view{}
                                                   : Trim(line.substr(space + 1));
        }
        if (count != 7 || !line.empty()) return false;
        TrackSample sample{};
        sample.tick = static_cast<std::int32_t>(values[0]);
        for (int axis = 0; axis < 3; ++axis) {
            sample.position[axis] = static_cast<float>(values[axis + 1]);
        }
        sample.pitch = static_cast<float>(values[4]);
        sample.yaw = static_cast<float>(values[5]);
        sample.markers = static_cast<std::uint32_t>(values[6]);
        samples.push_back(sample);
    }
    return true;
}

void TrackComparison::SetReference(std::vector<TrackSample> reference) {
    reference_ = std::move(reference);
}

void TrackComparison::Add(const TrackSample& sample) noexcept {
    if (sample.tick < 0 || static_cast<std::size_t>(sample.tick) >= reference_.size()) return;
    const TrackSample& expected = reference_[static_cast<std::size_t>(sample.tick)];
    if (expected.tick != sample.tick) return;
    double squared = 0.0;
    for (int axis = 0; axis < 3; ++axis) {
        const double delta = static_cast<double>(sample.position[axis]) -
                             static_cast<double>(expected.position[axis]);
        squared += delta * delta;
    }
    const double distance = std::sqrt(squared);
    ++compared_;
    if (distance == 0.0 && sample.pitch == expected.pitch && sample.yaw == expected.yaw) {
        ++exact_;
    }
    sumDistance_ += distance;
    if (distance > maxDistance_) {
        maxDistance_ = distance;
        maxTick_ = sample.tick;
    }
    if (firstDiverged_ < 0 && distance > kDivergedMetres) firstDiverged_ = sample.tick;
}

double TrackComparison::MeanDistance() const noexcept {
    return compared_ == 0 ? 0.0 : sumDistance_ / static_cast<double>(compared_);
}

bool ParseKeySchedule(std::string_view text, std::vector<KeyHold>& holds, std::string& error) {
    holds.clear();
    text = Trim(text);
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        const std::string_view item = Trim(text.substr(0, comma));
        text = comma == std::string_view::npos ? std::string_view{} : Trim(text.substr(comma + 1));
        if (item.empty()) continue;
        const std::size_t colon = item.find(':');
        const std::size_t dash = item.find('-', colon == std::string_view::npos ? 0 : colon);
        if (colon == std::string_view::npos || dash == std::string_view::npos) {
            error = "expected key:start-end in '" + std::string(item) + "'";
            return false;
        }
        const std::string_view key = Trim(item.substr(0, colon));
        KeyHold hold{};
        if (!ParseDouble(item.substr(colon + 1, dash - colon - 1), hold.start) ||
            !ParseDouble(item.substr(dash + 1), hold.end) || hold.start < 0.0 ||
            hold.end <= hold.start) {
            error = "bad time range in '" + std::string(item) + "'";
            return false;
        }
        if (key.size() == 1 && key[0] >= 'a' && key[0] <= 'z') {
            hold.scancode = 4U + static_cast<std::uint32_t>(key[0] - 'a'); // SDL_SCANCODE_A = 4
            hold.keycode = key[0];
        } else if (key == "space") {
            hold.scancode = 44U;
            hold.keycode = ' ';
        } else if (key == "lctrl") {
            hold.scancode = 224U;
            hold.keycode = 0x400000E0;
            hold.modifier = 0x0040;
        } else if (key == "lshift") {
            hold.scancode = 225U;
            hold.keycode = 0x400000E1;
            hold.modifier = 0x0001;
        } else {
            error = "unknown key '" + std::string(key) + "'";
            return false;
        }
        holds.push_back(hold);
    }
    return true;
}

} // namespace soma::session
