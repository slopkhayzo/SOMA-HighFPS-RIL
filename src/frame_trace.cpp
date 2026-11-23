#include "frame_trace.h"

#include "logger.h"

#include <Windows.h>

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

void SwapBegin() noexcept {
    if (!g_enabled) return;
    g_swapStart = Now();
    g_current.drawEndToSwapUs = g_drawEnd != 0 ? Us(g_swapStart - g_drawEnd) : 0.0F;
}

void SwapEnd(std::int32_t sessionTick) noexcept {
    if (!g_enabled) return;
    const std::int64_t now = Now();
    g_current.swapUs = g_swapStart != 0 ? Us(now - g_swapStart) : 0.0F;
    g_current.swapEndUs = static_cast<double>(now - g_origin) / g_frequencyPerUs;
    g_current.sessionTick = sessionTick;
    if (g_count < kCapacity) {
        g_records[g_count++] = g_current;
    } else {
        ++g_dropped;
    }
    g_current = Record{};
    g_drawEnd = 0;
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
    std::fputc('\n', file);
    for (std::size_t index = 0; index < g_count; ++index) {
        const Record& r = g_records[index];
        std::fprintf(file, "%.1f,%u,%d,%.5f,%.1f,%.1f", r.swapEndUs, r.ticks, r.sessionTick,
                     r.shownTicks, r.drawEndToSwapUs, r.swapUs);
        for (int message = 0; message < kMessages; ++message) {
            std::fprintf(file, ",%.1f", r.messageUs[message]);
        }
        std::fputc('\n', file);
    }
    std::fclose(file);
    log::Write(log::Level::info, L"Frame trace: wrote " + std::to_wstring(g_count) +
                                     L" frames (" + std::to_wstring(g_dropped) + L" dropped) to " +
                                     g_path);
}

} // namespace soma::frame_trace
