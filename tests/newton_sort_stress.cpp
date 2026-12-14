// Parallel ray casts through the game's own newton.dll, as SOMA's physics
// query jobs do, with and without the sort fix.
//
//   newton_sort_stress <newton.dll> stock|fixed [rounds] [threads]
//
// Each round moves bodies (their cells' lists become unsorted), then every
// thread casts the same rays. Exit code: 0 all rounds done and every thread's
// hits equal a single-threaded cast's; 2 wrong hits; 3 stuck for 5 s
// (the game's freeze); 1 set-up failure.
#include "newton_sort_fix.h"

#include <Windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using World = void;
using Body = void;
using Filter = float (*)(const Body*, const float*, int, void*, float);
using Prefilter = unsigned (*)(const Body*, const void*, void*);

struct Api {
    World* (*create)();
    void (*setWorldSize)(World*, const float*, const float*);
    void* (*createBox)(World*, float, float, float, int, const float*);
    Body* (*createBody)(World*, const void*, const float*);
    void (*setMatrix)(Body*, const float*);
    void (*rayCast)(World*, const float*, const float*, Filter, void*, Prefilter);
};

float CountHit(const Body*, const float*, int, void* data, float) {
    ++*static_cast<int*>(data);
    return 1.0F; // go on: count every body on the ray
}

void Place(float* matrix, const float x, const float y, const float z) {
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1};
    std::memcpy(matrix, identity, sizeof(identity));
}

std::uint32_t g_seed = 1;
float Random(const float low, const float high) {
    g_seed = g_seed * 1664525U + 1013904223U;
    return low + (high - low) * static_cast<float>(g_seed >> 8) / 16777216.0F;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 1;
    const bool fixed = std::strcmp(argv[2], "fixed") == 0;
    const int rounds = argc > 3 ? std::atoi(argv[3]) : 20000;
    const int threads = argc > 4 ? std::atoi(argv[4]) : 6;
    const HMODULE newton = LoadLibraryExA(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (newton == nullptr) {
        std::printf("cannot load %s (%lu)\n", argv[1], GetLastError());
        return 1;
    }
    Api api{};
    const auto get = [newton](const char* name, auto& function) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(
            GetProcAddress(newton, name));
        return function != nullptr;
    };
    if (!get("NewtonCreate", api.create) || !get("NewtonSetWorldSize", api.setWorldSize) ||
        !get("NewtonCreateBox", api.createBox) || !get("NewtonCreateBody", api.createBody) ||
        !get("NewtonBodySetMatrix", api.setMatrix) || !get("NewtonWorldRayCast", api.rayCast)) {
        std::printf("missing exports\n");
        return 1;
    }
    if (fixed) {
        std::wstring error;
        if (!soma::newtonfix::Install(newton, error)) {
            std::printf("fix not installed: %ls\n", error.c_str());
            return 1;
        }
    }

    World* const world = api.create();
    const float low[4] = {-100, -100, -100, 0};
    const float high[4] = {100, 100, 100, 0};
    api.setWorldSize(world, low, high);
    const void* const box = api.createBox(world, 0.5F, 0.5F, 0.5F, 0, nullptr);
    constexpr int kBodies = 60;
    std::vector<Body*> bodies;
    float matrix[16];
    for (int index = 0; index < kBodies; ++index) {
        Place(matrix, Random(1, 7), Random(1, 7), Random(1, 7));
        bodies.push_back(api.createBody(world, box, matrix));
    }

    constexpr int kRays = 8;
    float rays[kRays][2][4]{};
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<int> wrong{0};
    std::atomic<bool> quit{false};
    std::vector<std::vector<int>> hits(static_cast<std::size_t>(threads), std::vector<int>(kRays));
    const auto cast = [&](std::vector<int>& out) {
        for (int ray = 0; ray < kRays; ++ray) {
            out[ray] = 0;
            api.rayCast(world, rays[ray][0], rays[ray][1], &CountHit, &out[ray], nullptr);
        }
    };
    std::vector<std::thread> pool;
    for (int index = 0; index < threads; ++index) {
        pool.emplace_back([&, index] {
            int seen = 0;
            for (;;) {
                while (started.load(std::memory_order_acquire) == seen) {
                    if (quit.load(std::memory_order_relaxed)) return;
                    YieldProcessor();
                }
                ++seen;
                cast(hits[static_cast<std::size_t>(index)]);
                finished.fetch_add(1, std::memory_order_acq_rel);
            }
        });
    }

    for (int round = 0; round < rounds; ++round) {
        for (Body* const body : bodies) {
            Place(matrix, Random(1, 7), Random(1, 7), Random(1, 7));
            api.setMatrix(body, matrix);
        }
        for (auto& ray : rays) {
            for (int axis = 0; axis < 3; ++axis) {
                ray[0][axis] = Random(0, 8);
                ray[1][axis] = Random(0, 8);
            }
        }
        finished.store(0, std::memory_order_relaxed);
        started.fetch_add(1, std::memory_order_acq_rel);
        const ULONGLONG begin = GetTickCount64();
        while (finished.load(std::memory_order_acquire) < threads) {
            YieldProcessor();
            if (GetTickCount64() - begin > 5000) {
                std::printf("%s: STUCK in round %d (%d of %d threads finished)\n", argv[2], round,
                            finished.load(), threads);
                std::fflush(stdout);
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
        // The lists are sorted now: a single-threaded reference.
        std::vector<int> reference(kRays);
        cast(reference);
        for (const std::vector<int>& result : hits) {
            if (result != reference) wrong.fetch_add(1, std::memory_order_relaxed);
        }
    }
    quit.store(true);
    for (std::thread& thread : pool) thread.join();
    const soma::newtonfix::Stats stats = soma::newtonfix::Read();
    std::printf("%s: %d rounds done, %d wrong thread results, %llu sorts, %llu double sorts averted\n",
                argv[2], rounds, wrong.load(), static_cast<unsigned long long>(stats.sorts),
                static_cast<unsigned long long>(stats.averted));
    return wrong.load() == 0 ? 0 : 2;
}
