#pragma once

// Visibility checks that read the render frame counter (plan, Phase 7 input).
//
// cScene::Render increments a global frame counter (RVA 0x792710) first
// thing, and culling marks what it draws with it (+0x1C of a renderable).
// Simulation code tests "drawn in the current frame" as mark == counter:
//   0x2047D9, 0x202683  cMeshEntity per-tick update (tick): animate only if a
//                       renderable of the entity was drawn (Bunker: Lambert)
//   0x004040            a Lux entity loop (tick): an action for seen entities
//   0x0F6574            a Lux "rendered last frame" test (VariableUpdate)
// (Particle emitters, 0x40FA1B, keep updating for 10 ticks after their last
// sighting: one miss does nothing, so they stay as they are.)
//
// Serially the tick runs after the last frame's culling and the test is
// right. Once culling overlaps the next tick, the counter has moved on before
// culling reaches an entity, and a visible entity fails the test. The patch
// accepts the previous frame's mark too (mark == counter or counter - 1):
// what serial frames see, plus one tick for an entity that just left the view.
//
// Each site's compare-and-branch (6 or 8 bytes) becomes a jump to a stub near
// the image that does the wider test and jumps to the original targets.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace soma::visibility {

enum class Kind : std::uint8_t {
    // cmp [rax+disp8], r32 (REX 0x44, opcode 0x39); je rel8: the counter in a
    // register (r8d..r15d), the mark in memory.
    registerCounter,
    // cmp [rip+disp32], eax; je rel8: the counter in memory, the mark in eax.
    memoryCounter,
};

struct Site {
    std::uintptr_t rva = 0;
    Kind kind = Kind::registerCounter;
    std::size_t size = 0; // bytes replaced: the compare and the je
};

// The stub for a site at `site`, placed at `stub`. `original` holds the
// site's bytes. counter: the frame counter's address (memoryCounter).
// Empty if the bytes are not the expected shape.
[[nodiscard]] std::vector<std::uint8_t> BuildStub(Kind kind, const std::uint8_t* original,
                                                  std::size_t size, std::uintptr_t site,
                                                  std::uintptr_t counter);

// Patches the given sites of the module at `base` (code must not be running
// there yet, or must tolerate a torn 8-byte write; done at startup).
// `stubs` is near the module (rel32 reach), executable. counter: absolute.
[[nodiscard]] bool PatchSites(std::uintptr_t base, const Site* sites, std::size_t count,
                              std::uintptr_t counter, std::wstring& error);

// Soma.exe's sites, checked byte by byte before any is patched.
[[nodiscard]] bool Install(std::wstring& error);

} // namespace soma::visibility
