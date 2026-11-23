#pragma once

// Game-independent parts of the automated test sessions: the per-tick camera
// track written beside a recording, its comparison against a playback, and
// the key schedule of unattended recordings.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace soma::session {

struct TrackSample {
    std::int32_t tick = 0;     // ticks since recording/playback started
    float position[3]{};
    float pitch = 0.0F;
    float yaw = 0.0F;
    std::uint32_t markers = 0; // F9 presses so far
};

// Text format, one line per tick: "tick x y z pitch yaw markers".
[[nodiscard]] std::string FormatTrack(const std::vector<TrackSample>& samples);
[[nodiscard]] bool ParseTrack(std::string_view text, std::vector<TrackSample>& samples);

inline constexpr double kDivergedMetres = 0.25;

class TrackComparison {
public:
    void SetReference(std::vector<TrackSample> reference);
    [[nodiscard]] bool HasReference() const noexcept { return !reference_.empty(); }
    // Compares one playback sample with the reference sample of the same tick.
    void Add(const TrackSample& sample) noexcept;

    [[nodiscard]] std::uint64_t Compared() const noexcept { return compared_; }
    [[nodiscard]] double MaxDistance() const noexcept { return maxDistance_; }
    [[nodiscard]] double MeanDistance() const noexcept;
    [[nodiscard]] std::int32_t FirstDivergedTick() const noexcept { return firstDiverged_; }
    [[nodiscard]] std::int32_t MaxDistanceTick() const noexcept { return maxTick_; }
    [[nodiscard]] std::uint64_t ExactTicks() const noexcept { return exact_; }

private:
    std::vector<TrackSample> reference_;
    std::uint64_t compared_ = 0;
    std::uint64_t exact_ = 0;
    double sumDistance_ = 0.0;
    double maxDistance_ = 0.0;
    std::int32_t maxTick_ = -1;
    std::int32_t firstDiverged_ = -1;
};

// "w:1-3,d:2-2.5": hold W from 1 s to 3 s after recording starts and D from
// 2 s to 2.5 s. Keys: a-z, space, lctrl, lshift.
struct KeyHold {
    std::uint32_t scancode = 0; // SDL_Scancode
    std::int32_t keycode = 0;   // SDL_Keycode
    std::uint16_t modifier = 0; // SDL_Keymod while held
    double start = 0.0;
    double end = 0.0;
};

[[nodiscard]] bool ParseKeySchedule(std::string_view text, std::vector<KeyHold>& holds,
                                    std::string& error);

} // namespace soma::session
