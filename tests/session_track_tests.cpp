#include "session_track.h"

#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Expect(const bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++g_failures;
    }
}

soma::session::TrackSample Sample(int tick, float x, float y, float z) {
    soma::session::TrackSample sample{};
    sample.tick = tick;
    sample.position[0] = x;
    sample.position[1] = y;
    sample.position[2] = z;
    sample.pitch = 0.25F * static_cast<float>(tick);
    sample.yaw = -0.5F;
    sample.markers = static_cast<std::uint32_t>(tick / 2);
    return sample;
}

} // namespace

int main() {
    using namespace soma::session;

    std::vector<TrackSample> track;
    for (int tick = 0; tick < 5; ++tick) {
        track.push_back(Sample(tick, 1.5F * static_cast<float>(tick), 2.0F, -3.25F));
    }
    std::vector<TrackSample> parsed;
    Expect(ParseTrack(FormatTrack(track), parsed), "a formatted track parses");
    Expect(parsed.size() == track.size(), "every sample survives the round trip");
    if (parsed.size() == track.size()) {
        Expect(parsed[3].tick == 3 && parsed[3].position[0] == 4.5F &&
                   parsed[3].pitch == 0.75F && parsed[3].markers == 1,
               "sample fields survive the round trip");
    }
    Expect(!ParseTrack("0 1 2 3\n", parsed), "a short line is rejected");
    Expect(!ParseTrack("0 1 2 3 4 5 x\n", parsed), "a non-number is rejected");

    TrackComparison comparison;
    comparison.SetReference(track);
    for (const TrackSample& sample : track) comparison.Add(sample);
    Expect(comparison.Compared() == 5 && comparison.ExactTicks() == 5 &&
               comparison.MaxDistance() == 0.0 && comparison.FirstDivergedTick() == -1,
           "an identical replay is exact");

    TrackComparison drift;
    drift.SetReference(track);
    drift.Add(Sample(0, 0.0F, 2.0F, -3.25F));
    drift.Add(Sample(1, 1.5F, 2.1F, -3.25F));  // 0.1 m
    drift.Add(Sample(2, 3.0F, 2.5F, -3.25F));  // 0.5 m
    drift.Add(Sample(9, 0.0F, 0.0F, 0.0F));    // beyond the reference: ignored
    Expect(drift.Compared() == 3, "ticks outside the reference are not compared");
    Expect(drift.FirstDivergedTick() == 2, "the first tick over 0.25 m is reported");
    Expect(drift.MaxDistanceTick() == 2 && drift.MaxDistance() > 0.49 &&
               drift.MaxDistance() < 0.51,
           "the largest distance and its tick are reported");

    std::vector<KeyHold> holds;
    std::string error;
    Expect(ParseKeySchedule("w:1-3, d:2-2.5,lshift:0-1", holds, error) && holds.size() == 3,
           "a schedule parses");
    if (holds.size() == 3) {
        Expect(holds[0].scancode == 26 && holds[0].keycode == 'w' && holds[0].start == 1.0 &&
                   holds[0].end == 3.0,
               "W maps to SDL_SCANCODE_W");
        Expect(holds[2].scancode == 225 && holds[2].modifier == 0x0001, "lshift maps");
    }
    Expect(!ParseKeySchedule("w:3-1", holds, error), "an empty range is rejected");
    Expect(!ParseKeySchedule("f1:0-1", holds, error), "an unknown key is rejected");
    Expect(ParseKeySchedule("", holds, error) && holds.empty(), "an empty schedule is valid");

    if (g_failures != 0) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "session_track_tests passed\n";
    return 0;
}
