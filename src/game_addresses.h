#pragma once

// Addresses of Soma.exe code the render-thread work hooks or patches, found
// by unique byte patterns in the running executable's .text (relocated bytes
// are wildcards). One table serves the GOG build, Steam's Soma.exe and
// Soma_NoSteam.exe (research/tools2/make_patterns.py builds and checks it).
// A name whose pattern is missing or not unique resolves to 0: the feature
// that needs it stays off.

#include <cstdint>

namespace soma::addresses {

enum class Name {
    rendererSetup,          // cRendererDeferred setup (render lists, lights, shadows)
    guiPostSwap,            // cGui updateable slot 1: clears the GUI queues
    jobAddJob,              // job queue AddJob
    jobKick,                // job queue Kick
    jobWait,                // job queue Wait
    jobQueueConstructor,    // job queue constructor
    cameraFrustum,          // cCamera frustum getter
    cameraBaseFrustum,      // cCamera base frustum getter
    cameraProjection,       // cCamera projection getter
    subMeshUpdate,          // cSubMeshEntity slot 12
    subMeshPalette,         // cSubMeshEntity slot 33
    visibilityMeshA,        // cMeshEntity visibility loop A (site at +0x11)
    visibilityMeshB,        // cMeshEntity visibility loop B (site at +0x17)
    visibilityLuxLoop,      // Lux entity loop visibility test (site at +0xA)
    visibilityLuxTest,      // Lux rendered-last-frame test (site at +0xB)
    containerManagerUpdate, // cRenderableContainer_Manager slot 20
    containerMovedInsert,   // cRenderableContainer_Manager +0x10 slot 1
    wantUpdate,             // cLogicTimer::WantUpdate (is a tick due?)
    rendererReflection,     // cRendererDeferred planar reflection pass
    count,
};

// Absolute address in the running Soma.exe, or 0. Resolved on first use.
[[nodiscard]] std::uintptr_t Get(Name name) noexcept;
[[nodiscard]] const char* NameText(Name name) noexcept;

} // namespace soma::addresses
