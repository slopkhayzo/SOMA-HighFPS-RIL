#pragma once

// A freeze of the game's own, in newton.dll (the same file on GOG and Steam).
//
// SOMA runs its queued physics queries as NewtonWorldRayCast calls on several
// job threads at once. A ray cast is not read-only: the first one to enter a
// broadphase cell whose list is unsorted sorts that linked list in place
// (0x1C824..0x1C889). Newton locks the sort only when its own thread count is
// above 1, and does not look at the "sorted" flag again once it has the lock.
// Two jobs can so relink one list together; the list gets a cycle and every
// later ray cast through the cell walks it forever (the freeze: main thread
// and workers in 0x191A5..0x191E7).
//
// The fix redirects the ray cast's call of the sort: take a lock, look at the
// flag again, sort only if the list still needs it. Newton sets the flag as
// the sort's last write to the list, so a ray cast that sees it set reads a
// finished list. The ray cast's results are those of an undisturbed sort.
//
// Only that call is redirected, not the sort itself: its other caller (the
// world update, one thread) relies on the sort leaving xmm4/xmm5 alone.

#include <Windows.h>

#include <cstdint>
#include <string>

namespace soma::newtonfix {

struct Stats {
    std::uint64_t sorts = 0;    // lists sorted by ray casts
    std::uint64_t averted = 0;  // a second thread had come to sort the same list
};

// Before any physics runs. Checks the code first; nothing is changed on failure.
[[nodiscard]] bool Install(HMODULE newton, std::wstring& error);
[[nodiscard]] Stats Read() noexcept;

} // namespace soma::newtonfix
