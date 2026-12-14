#pragma once

#include "session.h"

#include <string>

namespace soma::config {

struct Features {
    bool renderUnlock = false;
    bool presentationLimiter = false;
    bool cameraInterpolation = false;
    bool handsRootInterpolation = false;
    bool handsPoseInterpolation = false;
    bool toolInterpolation = false;
    bool worldRootInterpolation = false;
    bool worldPoseInterpolation = false;
    bool agentRootInterpolation = false;
    bool agentPoseInterpolation = false;
    bool ragdollPoseInterpolation = false;
    bool particleInterpolation = false;
    bool imageTrailTiming = false;
    bool mouseOverlay = false;
    bool guiMouseOverlay = false;
};

struct Settings {
    bool enabled = true;
    bool diagnostics = true;
    // [Logging]. None of these affect what the fix does; the timing the
    // smoothing features rely on is installed whenever one of them is on.
    bool healthReports = true;
    unsigned int reportIntervalSeconds = 5;
    bool detailedReports = false;
    Features features{};
    unsigned int targetFps = 0;
    // [Session]: automated record/playback (development INI only).
    session::Options session{};
    // [Probe] FrameTraceFile: per-frame trace CSV written at exit (empty: off).
    std::wstring frameTraceFile;
    // [Probe] Census: every RTTI vtable slot and GL entry point counted by
    // frame phase and thread (heavy; development only).
    bool census = false;
    std::wstring censusExclude = L"std::,Concurrency::";
    // Soma.exe RVAs (hex, comma-separated, at most four) to watch with
    // hardware data breakpoints: who accesses them, in which phase.
    std::wstring dataWatch;
    // Soma.exe RVAs (hex, comma-separated, at most eight) of functions taking
    // only integer/pointer arguments: inclusive time per call.
    std::wstring timeFunctions;
    // Log the main and render threads' stacks when no frame has started for
    // this many milliseconds (0: off).
    unsigned int stallStacksMs = 0;
    // Sample the main thread's stack when one updater message runs longer
    // than this many milliseconds (0: off).
    unsigned int slowMessageMs = 0;
    // The game's freeze in newton.dll (two physics jobs sorting one list):
    // newton_sort_fix.h.
    bool physicsFreezeFix = true;
    // [RenderThread]: the renderer on a thread of its own (development).
    bool renderThread = false;
    unsigned int renderThreadMainSpin = 50;   // microseconds
    unsigned int renderThreadRenderSpin = 50;
    bool renderThreadJobs = true; // its own job queue (Phase 4)
    // The interpolated camera's frustum and projection built into private
    // copies before the render, which reads those (Phase 5).
    bool renderThreadCameraCopies = false;
    // ... but render from the posed live camera and compare every getter
    // result with its copy (validation).
    bool renderThreadCameraCopiesVerify = false;
    // Interpolated skinning palettes served through cSubMeshEntity slot 33
    // instead of written into the mesh (Phase 5); verify writes both and
    // compares.
    bool renderThreadPaletteCopies = false;
    // Simulation-side "drawn in the current render frame" checks accept the
    // previous frame too (needed once culling overlaps the tick).
    bool renderThreadVisibilityPatch = false;
    // PostRender on the main thread; the modules' OnRenderSolid scripts
    // skipped on the render thread (Phase 6).
    bool renderThreadPostRenderOnMain = true;
    // Deleting destructors of renderables and GPU resources wait for a frame
    // in flight (lifetime_guard.h); counts deletions per class.
    bool renderThreadLifetimeGuard = true;
    // Stage 1: the next tick overlaps the frame's passes, flush and present
    // (needs CameraCopies).
    bool renderThreadOverlap = false;
    // Stage 1b: culling and setup overlap the next tick too (needs Overlap,
    // PaletteCopies, LifetimeGuard; turns on VisibilityPatch).
    bool renderThreadOverlapCulling = false;
    bool renderThreadSkipRenderScripts = true;
    bool renderThreadPaletteCopiesVerify = false;
};

struct LoadResult {
    bool ok = false;
    Settings settings{};
    std::wstring error;
};

[[nodiscard]] LoadResult Load(const std::wstring& path);
[[nodiscard]] bool AnyBehavioralFeatureEnabled(const Features& features) noexcept;
// True when a feature needs the fixed-update and presentation timing hooks,
// which is every feature except the bare render unlock.
[[nodiscard]] bool AnySmoothingFeatureEnabled(const Features& features) noexcept;
[[nodiscard]] bool AnyRuntimeWorkEnabled(const Settings& settings) noexcept;

} // namespace soma::config

