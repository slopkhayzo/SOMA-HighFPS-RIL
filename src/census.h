#pragma once

#include "census_thunks.h"
#include "pe_image.h"

#include <cstdint>
#include <string>
#include <vector>

// Phase 1 census (simulation/render split plan): which virtual methods of
// which engine classes, and which OpenGL/GLEW/SDL-GL entry points, are called
// in which phase of the frame and from which thread.
//
// Every slot of every RTTI vtable in the executable (minus excluded
// namespaces) is redirected to a counting thunk. GL entry points (OPENGL32
// imports, GLEW function-pointer variables, SDL_GL_* imports) get recording
// thunks that also log their callers outside the render phases. A deleting
// destructor slot counts object destructions by dynamic class.
namespace soma::census {

enum class Kind : std::uint8_t {
    vcall,
    gl,   // OPENGL32.dll import
    glew, // GLEW function-pointer variable
    sdl,  // SDL_GL_* import
};

struct SlotInfo {
    Kind kind = Kind::vcall;
    std::uint32_t index = 0;     // vtable slot index (vcall)
    std::uint32_t offset = 0;    // vtable subobject offset (vcall)
    std::uintptr_t vtable = 0;   // vtable address (vcall)
    std::uintptr_t target = 0;   // original target when installed
    std::string name;            // class (vcall) or function
};

struct Caller {
    std::uint32_t slot = 0;
    std::uint32_t phaseAndThread = 0; // phase, +8 off the main thread
    std::uintptr_t address = 0;       // return address
    std::uint64_t count = 0;
};

struct Stats {
    std::uint32_t vtables = 0;
    std::uint32_t excludedVtables = 0;
    std::uint32_t vcallSlots = 0;
    std::uint32_t skippedSlots = 0;
    std::uint32_t failedSlots = 0;
    std::uint32_t captureSlots = 0;
    std::uint32_t glSlots = 0;
    std::uint32_t glewVariables = 0;
    std::uint32_t glewPatched = 0;
    std::uint32_t glewInits = 0;
    std::uint64_t callerOverflow = 0;
};

// Called on any thread, inside the thunk stub, for every call of a captured
// class's virtual method: static memory only, must not fault or throw.
// `object` is the whole object (the vtable's subobject offset removed).
using CaptureFn = void (*)(std::uint32_t classIndex, std::uintptr_t object,
                           std::uint32_t phaseAndThread);

struct Options {
    bool vcalls = true;
    bool gl = true;
    std::wstring exclude; // comma-separated class-name prefixes
    // Classes (exact RTTI names) whose vtable slots also capture `this`;
    // classIndex is the position in this list.
    std::vector<std::string> capture;
    CaptureFn captureFn = nullptr;
};

[[nodiscard]] bool Install(const pe::Image& image, const Options& options, std::wstring& error);
[[nodiscard]] bool Installed();

// Static after Install.
[[nodiscard]] const std::vector<SlotInfo>& Slots();
void Read(std::uint32_t slot, thunks::Counts& counts);
[[nodiscard]] std::vector<Caller> ReadCallers();
[[nodiscard]] Stats ReadStats();

// From here on, WriteReport counts only calls made after this point.
void Mark();
void SetImageBase(std::uintptr_t base);
// census.csv (calls per slot, phase and thread since Mark) and
// census-callers.csv (GL callers outside the render phases) in `directory`.
bool WriteReport(const std::wstring& directory);

// The runtime hooks publish the main thread's phase and identity here.
[[nodiscard]] volatile std::uint8_t* PhaseSink();
[[nodiscard]] volatile std::uint32_t* MainThreadSink();

} // namespace soma::census
