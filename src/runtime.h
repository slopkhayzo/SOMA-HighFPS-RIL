#pragma once

#include "session.h"
#include "target_mapping.h"

#include <string>

namespace soma::runtime {

struct Options {
    bool renderUnlock = false;
    bool telemetry = false;
    bool cameraInterpolation = false;
    bool handsRootInterpolation = false;
    bool handsPoseInterpolation = false;
    bool worldRootInterpolation = false;
    bool worldPoseInterpolation = false;
    bool agentRootInterpolation = false;
    bool agentPoseInterpolation = false;
    bool guiMouseOverlay = false;
    bool mouseLookPreview = false;
    bool ragdollPoseInterpolation = false;
    unsigned int reportIntervalSeconds = 5;
    // Periodic reports are a one-line health summary unless this is set; the
    // full counter dump is always written once at shutdown.
    bool detailedReports = false;
    // false writes no periodic line at all; the shutdown report remains.
    bool healthReports = true;
    // Automated record/playback sessions (development INI only).
    session::Options session{};
    std::wstring frameTraceFile;
    bool census = false;
    std::wstring censusExclude;
    std::wstring dataWatch;
    std::wstring timeFunctions;
    unsigned int stallStacksMs = 0;
    unsigned int slowMessageMs = 0;
    bool renderThread = false;
    unsigned int renderThreadMainSpin = 50;
    unsigned int renderThreadRenderSpin = 50;
    bool renderThreadJobs = true;
    bool renderThreadCameraCopies = false;
    bool renderThreadCameraCopiesVerify = false;
    bool renderThreadPaletteCopies = false;
    // The game's freeze in newton.dll (two physics jobs sorting one list):
    // newton_sort_fix.h.
    bool physicsFreezeFix = false;
    bool renderThreadVisibilityPatch = false;
    bool renderThreadPostRenderOnMain = true;
    bool renderThreadLifetimeGuard = true;
    bool renderThreadOverlap = false;
    bool renderThreadOverlapCulling = false;
    bool renderThreadSkipRenderScripts = true;
    bool renderThreadPaletteCopiesVerify = false;
};

[[nodiscard]] bool Initialize(const target::RuntimeMappings& mappings,
                              const Options& options,
                              std::wstring& error) noexcept;

[[nodiscard]] bool InitializeRenderUnlock(
    const target::RuntimeMappings& mappings, std::wstring& error) noexcept;

} // namespace soma::runtime
