#include "bootstrap.h"

#include <Windows.h>

namespace {

// The bootstrap thread holds its own reference to the plugin and drops it as
// its very last action, so a host that unloads the plugin early (the
// incompatible-host test does) cannot unmap code the thread still runs.
DWORD WINAPI BootstrapEntry(void* moduleParameter) {
    const DWORD result = soma::BootstrapThread(moduleParameter);
    FreeLibraryAndExitThread(static_cast<HMODULE>(moduleParameter), result);
}

} // namespace

BOOL WINAPI DllMain(const HINSTANCE instance, const DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) {
        return TRUE;
    }

    DisableThreadLibraryCalls(instance);
    HMODULE reference = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&DllMain), &reference)) {
        OutputDebugStringW(
            L"[SOMA.FPSFix] Could not reference the plugin module; "
            L"no hooks were installed.\n");
        return TRUE;
    }
    const HANDLE bootstrap =
        CreateThread(nullptr, 0, BootstrapEntry, reference, 0, nullptr);
    if (bootstrap == nullptr) {
        // The extra reference stays (FreeLibrary is not allowed in DllMain).
        OutputDebugStringW(
            L"[SOMA.FPSFix] Could not create deferred bootstrap thread; "
            L"no hooks were installed.\n");
        return TRUE;
    }
    CloseHandle(bootstrap);
    return TRUE;
}
