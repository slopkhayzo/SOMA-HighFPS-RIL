#include "frame_trace.h"

#include "logger.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <new>

namespace soma::frame_trace {
namespace {

constexpr std::size_t kCapacity = 600'000; // ~28 min at 360 FPS, 38 MB
constexpr int kMessages = 8;

struct Record {
    double swapEndUs = 0.0;      // since the trace started
    float messageUs[kMessages]{}; // time inside each updater message this frame
    float drawEndToSwapUs = 0.0F; // OnDraw end -> swap begin (scene render, PostRender, flush)
    float swapUs = 0.0F;
    double shownTicks = -1.0;    // older serial + alpha
    std::int32_t sessionTick = -1;
    std::uint16_t ticks = 0;     // PostUpdate messages (completed ticks) in the frame
    std::uint16_t pad = 0;
    float waitUs = 0.0F;         // main thread waiting for the frame in flight
    float sceneUs = 0.0F;        // cScene::Render, on whichever thread ran it
    float mainFrameUs = 0.0F;    // main thread: since its previous FrameEnd (render thread only)
};

bool g_enabled = false;
std::wstring g_path;
std::unique_ptr<Record[]> g_records;
std::size_t g_count = 0;
std::size_t g_dropped = 0;
Record g_current{};
double g_frequencyPerUs = 0.0;
std::int64_t g_origin = 0;
std::int64_t g_messageStart[kMessages]{};
std::int64_t g_drawEnd = 0;
std::int64_t g_swapStart = 0;
std::atomic<std::int64_t> g_lastSceneTicks{0}; // the thread that ran cScene::Render
std::int64_t g_lastFrameEnd = 0;                // main thread

// Frames closed by FrameEnd (main thread) and not yet swapped: single
// producer, single consumer.
struct Closed {
    Record record{};
    std::int64_t drawEnd = 0;
};
constexpr std::size_t kClosed = 8;
std::array<Closed, kClosed> g_closed{};
std::atomic<std::uint64_t> g_closedHead{0}; // next to write
std::atomic<std::uint64_t> g_closedTail{0}; // next to swap
// The swap side's frame (from the ring, or the main thread's g_current
// when nothing was closed: no render thread).
Record* g_swapping = nullptr;
std::int64_t g_swappingDrawEnd = 0;

std::int64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

float Us(std::int64_t ticks) noexcept {
    return static_cast<float>(static_cast<double>(ticks) / g_frequencyPerUs);
}

} // namespace

bool Install(const std::wstring& csvPath) noexcept {
    if (csvPath.empty()) return true;
    g_records.reset(new (std::nothrow) Record[kCapacity]);
    if (!g_records) return false;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_frequencyPerUs = static_cast<double>(frequency.QuadPart) / 1'000'000.0;
    g_origin = Now();
    g_path = csvPath;
    g_enabled = true;
    log::Write(log::Level::info, L"Frame trace on: " + csvPath);
    return true;
}

bool Enabled() noexcept { return g_enabled; }

void MessageBegin(int message) noexcept {
    if (!g_enabled || message < 0 || message >= kMessages) return;
    g_messageStart[message] = Now();
}

void MessageEnd(int message) noexcept {
    if (!g_enabled || message < 0 || message >= kMessages) return;
    const std::int64_t now = Now();
    g_current.messageUs[message] += Us(now - g_messageStart[message]);
    if (message == 5) ++g_current.ticks;
    if (message == 2) g_drawEnd = now;
}

void Shown(std::uint64_t olderSerial, double alpha, bool valid) noexcept {
    if (!g_enabled) return;
    g_current.shownTicks = valid ? static_cast<double>(olderSerial) + alpha : -1.0;
}

void AddWait(std::int64_t ticks) noexcept {
    if (!g_enabled) return;
    g_current.waitUs += Us(ticks);
}

void SceneDone(std::int64_t ticks) noexcept {
    if (!g_enabled) return;
    g_lastSceneTicks.store(ticks, std::memory_order_relaxed);
}

void FrameEnd() noexcept {
    if (!g_enabled) return;
    const std::int64_t now = Now();
    g_current.mainFrameUs = g_lastFrameEnd != 0 ? Us(now - g_lastFrameEnd) : 0.0F;
    g_lastFrameEnd = now;
    const std::uint64_t head = g_closedHead.load(std::memory_order_relaxed);
    if (head - g_closedTail.load(std::memory_order_acquire) >= kClosed) {
        ++g_dropped; // the swap side is far behind: drop this frame's record
    } else {
        g_closed[head % kClosed].record = g_current;
        g_closed[head % kClosed].drawEnd = g_drawEnd;
        g_closedHead.store(head + 1, std::memory_order_release);
    }
    g_current = Record{};
    g_drawEnd = 0;
}

void SwapBegin() noexcept {
    if (!g_enabled) return;
    g_swapStart = Now();
    const std::uint64_t tail = g_closedTail.load(std::memory_order_relaxed);
    if (tail != g_closedHead.load(std::memory_order_acquire)) {
        g_swapping = &g_closed[tail % kClosed].record;
        g_swappingDrawEnd = g_closed[tail % kClosed].drawEnd;
    } else {
        g_swapping = &g_current;
        g_swappingDrawEnd = g_drawEnd;
    }
    g_swapping->drawEndToSwapUs =
        g_swappingDrawEnd != 0 ? Us(g_swapStart - g_swappingDrawEnd) : 0.0F;
    g_swapping->sceneUs = Us(g_lastSceneTicks.exchange(0, std::memory_order_relaxed));
}

void SwapEnd(std::int32_t sessionTick) noexcept {
    if (!g_enabled || g_swapping == nullptr) return;
    const std::int64_t now = Now();
    Record& record = *g_swapping;
    record.swapUs = g_swapStart != 0 ? Us(now - g_swapStart) : 0.0F;
    record.swapEndUs = static_cast<double>(now - g_origin) / g_frequencyPerUs;
    record.sessionTick = sessionTick;
    if (g_count < kCapacity) {
        g_records[g_count++] = record;
    } else {
        ++g_dropped;
    }
    if (g_swapping == &g_current) {
        g_current = Record{};
        g_drawEnd = 0;
    } else {
        g_closedTail.store(g_closedTail.load(std::memory_order_relaxed) + 1,
                           std::memory_order_release);
    }
    g_swapping = nullptr;
    g_swapStart = 0;
}

void Write() noexcept {
    if (!g_enabled) return;
    g_enabled = false;
    FILE* file = nullptr;
    if (_wfopen_s(&file, g_path.c_str(), L"wb") != 0 || file == nullptr) {
        log::Write(log::Level::error, L"Frame trace: could not write " + g_path);
        return;
    }
    std::fputs("swap_end_us,ticks,session_tick,shown_ticks,draw_end_to_swap_us,swap_us", file);
    for (int message = 0; message < kMessages; ++message) std::fprintf(file, ",msg%d_us", message);
    std::fputs(",wait_us,scene_us,main_frame_us\n", file);
    for (std::size_t index = 0; index < g_count; ++index) {
        const Record& r = g_records[index];
        std::fprintf(file, "%.1f,%u,%d,%.5f,%.1f,%.1f", r.swapEndUs, r.ticks, r.sessionTick,
                     r.shownTicks, r.drawEndToSwapUs, r.swapUs);
        for (int message = 0; message < kMessages; ++message) {
            std::fprintf(file, ",%.1f", r.messageUs[message]);
        }
        std::fprintf(file, ",%.1f,%.1f,%.1f\n", r.waitUs, r.sceneUs, r.mainFrameUs);
    }
    std::fclose(file);
    log::Write(log::Level::info, L"Frame trace: wrote " + std::to_wstring(g_count) +
                                     L" frames (" + std::to_wstring(g_dropped) + L" dropped) to " +
                                     g_path);
}

} // namespace soma::frame_trace
