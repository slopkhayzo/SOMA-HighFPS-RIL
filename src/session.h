#pragma once

// Automated test sessions on top of SOMA's own input recorder
// (hpl::cLowLevelInputSDL): every fixed tick's SDL events, mouse state and a
// fresh srand seed go to an .input file, and playback replays them tick for
// tick. The debug handler pairs the recorder with a save: once a load
// finishes, it starts a pending recording or playback and switches the
// engine to one VariableUpdate per tick (cEngine+0x79).
//
// A session drives that without the debug menu, from the main menu:
//   record    load <base>.sav, record <base>.input from the end of the load;
//             F11 (or RecordSeconds) stops. <base>.track gets the camera pose
//             and the F9 marker count of every tick.
//   playback  load <base>.sav, play <base>.input, compare the camera with
//             <base>.track tick for tick, then quit the game.
// Saves the game makes during a session go to a scratch folder.
// Development builds only; GOG Soma.exe only (every address is checked once).
// Mapping: research/analysis/session/MAPPING.md.

#include <cstdint>
#include <string>

namespace soma::session {

enum class Mode {
    off,
    record,
    playback,
};

struct Options {
    Mode mode = Mode::off;
    std::wstring base;                // recording path without extension
    unsigned int startDelaySeconds = 5;   // at the main menu before loading
    unsigned int exitDelaySeconds = 3;    // after the session ends, before quitting
    unsigned int startTimeoutSeconds = 180;
    bool redirectSaves = true;
    std::wstring outputTrack;         // playback: this run's own track
    unsigned int recordSeconds = 0;   // record: stop after this long (0: F11)
    unsigned int playTicks = 0;       // playback: stop after this many ticks (0: all)
    std::wstring autoInput;           // record: keys held on a schedule ("w:1-3,d:2-2.5")
    bool quitAfterRecord = true;
    // Record: wait in the running game for F11 instead of loading <base>.sav;
    // F11 saves the game to <base>.sav, reloads it and records from there.
    bool startInGame = false;
    // [Probe] CensusDir: where the census is written when the session ends
    // (counted from the recorder's first tick).
    std::wstring censusDir;
    // Diagnostics: a BMP of the frame every CaptureSeconds (0: off), any state.
    std::wstring captureDir;
    unsigned int captureSeconds = 0;
};

// Once, after the runtime hooks are installed. Validates the build and reads
// the recording's track; false leaves sessions off (the game runs normally).
[[nodiscard]] bool Install(const Options& options, std::wstring& error);
[[nodiscard]] bool Enabled() noexcept;

// Main thread. OnFrame: before each OnDraw message. OnTickEnd: after each
// PostUpdate message; camera is the rendered main camera if it is still valid.
void OnFrame() noexcept;
void OnTickEnd(const void* camera) noexcept;
// Ticks since recording/playback started, -1 outside a running session.
[[nodiscard]] std::int32_t CurrentTick() noexcept;

// Stall probe ([Probe] StallStacksMs, development): when no frame has started
// for that long, logs the main thread's and the render thread's stacks once
// per stall (at most 40 per run). Works without a session.
void StartStallProbe(unsigned int thresholdMs, std::uint32_t renderThreadId) noexcept;
// Main thread, every OnDraw (and at cEngine::Run entry, to name the thread).
void NoteFrame() noexcept;
// Slow-message probe ([Probe] SlowMessageMs, development): while the main
// thread has been inside one updater message longer than that, its stack is
// sampled once (at most 80 samples per run). Main thread, at each message.
void NoteMessage(int message, bool begin) noexcept;
void StartSlowMessageProbe(unsigned int thresholdMs) noexcept;
// The thread that presents, right before SDL_GL_SwapWindow.
void BeforePresent() noexcept;

} // namespace soma::session
