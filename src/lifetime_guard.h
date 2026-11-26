#pragma once

#include "pe_image.h"

#include <cstdint>
#include <string>
#include <vector>

// Phase 6 of the render-thread plan (ported from AmnesiaTheBunker-OptiPerf): nothing a frame in flight on the
// render thread may draw is destroyed under it.
//
// While the render thread draws frame N and the main thread already runs the
// next tick, the game may delete a sub-mesh entity, light, particle emitter,
// material, texture or vertex buffer that frame N's render lists still point
// to. A guard thunk on the deleting destructor (vtable slot 0) of every vtable
// of those classes stops such a deletion on the main thread until the render
// thread has finished the frame; the object then dies as before, only later in
// the tick. Deletions on other threads pass straight through.
//
// The classes are found by RTTI: everything deriving from the bases in
// kGuardedBases. Slot 0 is the deleting destructor when the destructor is the
// class's first virtual function; a vtable whose slot 0 does not take its
// second argument like a deleting destructor is left alone (logged).
namespace soma::lifetimes {

// Main thread, inside a guarded deletion: waits until no frame that may still
// reference the object is in flight. Returns true if it had to wait.
using WaitFn = bool (*)();

struct Stats {
    std::uint32_t classes = 0;     // classes with at least one guarded vtable
    std::uint32_t vtables = 0;     // vtables whose slot 0 is guarded
    std::uint32_t skipped = 0;     // vtables left alone (slot 0 not a deleting destructor)
    std::uint64_t deletions = 0;   // main-thread deletions seen while armed
    std::uint64_t waits = 0;       // of those, ones that waited for the render thread
    std::uint64_t waitTicks = 0;   // time spent waiting
    std::uint64_t longestTicks = 0;
};

struct ClassCount {
    std::string name;
    std::uint64_t deletions = 0;
    std::uint64_t waits = 0;
};

[[nodiscard]] bool Install(const pe::Image& image, std::uint32_t mainThreadId, WaitFn wait,
                           std::wstring& error);
// Main thread, at cEngine::Run entry: the thread whose deletions are guarded.
void SetMainThread();
// Main thread: guarded deletions call `wait` only while armed.
void Arm(bool armed);
// Main thread, before every guarded deletion while armed (the render thread
// arms the guard at its install, for good), with the object.
using DeletedFn = void (*)(std::uintptr_t object);
void SetDeletionObserver(DeletedFn observer);
[[nodiscard]] Stats Read();
// Classes with deletions seen while armed, most first.
[[nodiscard]] std::vector<ClassCount> ReadClasses();

} // namespace soma::lifetimes
