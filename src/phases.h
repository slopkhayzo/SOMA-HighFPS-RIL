#pragma once

#include <cstdint>

namespace soma {

// Where the engine-loop thread is in its frame, from the zones it is inside.
// Worker threads are attributed to the main thread's phase at the time of the
// call: the engine kicks jobs and waits for them inside one phase.
enum Phase : std::uint8_t {
    kPhaseOutside = 0,        // not inside EngineLoop (startup, shutdown)
    kPhaseEngine = 1,         // EngineLoop itself, between its child zones
    kPhaseTick = 2,           // GameLoop: Update + PostUpdate (fixed tick)
    kPhaseVariable = 3,       // VariableUpdate + PostVariableUpdate
    kPhaseDraw = 4,           // OnDraw (updater message 2, scripts' OnDraw)
    kPhaseRender = 5,         // RenderAll
    kPhaseRenderCallback = 6, // *Callback zones inside RenderAll (game code)
    kPhasePresent = 7,        // PostRender, FinalizeRendering, FlushRender, SwapBuffers, Wait...
    kPhaseCount = 8,
};

inline const char* PhaseName(const int phase) {
    static constexpr const char* kNames[kPhaseCount] = {
        "outside", "engine", "tick", "variable", "draw", "render", "callback", "present"};
    return phase >= 0 && phase < kPhaseCount ? kNames[phase] : "?";
}

} // namespace soma
