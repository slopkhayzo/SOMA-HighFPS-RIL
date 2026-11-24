#pragma once

// Render/simulation split, Phase 4: a job queue for the render thread.
// Ported from AmnesiaTheBunker-OptiPerf's render_jobs.
//
// The engine has one job queue (cEngine +0x58), built by 0x380360 with
// min(CPUs, 8) - 1 workers and 1024 slots. AddJob (0x380320) stages a job
// without a lock, Kick (0x3802B0) publishes the staged jobs, and Wait
// (0x3800D0) runs queued jobs on the caller, then sleeps until nothing is
// queued and nothing runs: completion is queue-wide. With the renderer on its
// own thread beside the tick, each would wait for the other's jobs and race on
// the staging index.
//
// The first time the render thread uses the engine's queue, this module builds
// a second queue with the engine's own constructor, and from then on sends the
// render thread's AddJob, Kick and Wait calls on the engine's queue there.
// GOG Soma.exe only (prologues checked at install).

#include <cstdint>
#include <string>

namespace soma::renderjobs {

struct Stats {
    bool created = false;
    int workers = 0;
    std::uint64_t added = 0;
    std::uint64_t kicks = 0;
    std::uint64_t waits = 0;
    double waitMs = 0.0;
};

// After renderthread::Install, before MH_EnableHook.
[[nodiscard]] bool Install(std::wstring& error);
// Main thread, at cEngine::Run entry: the engine whose queue is rerouted.
void SetEngine(void* engine) noexcept;
[[nodiscard]] Stats Read() noexcept;

} // namespace soma::renderjobs
