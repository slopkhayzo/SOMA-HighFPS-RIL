#include "session.h"

#include "census.h"
#include "logger.h"
#include "session_track.h"

#include <Windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <TlHelp32.h>
#include <MinHook.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace soma::session {
namespace {

// ---- GOG Soma.exe (SHA-256 395CD548...0A6A) RVAs, see MAPPING.md ----------
constexpr std::uintptr_t kBaseGlobalRva = 0x7925E0;      // cLuxBase* gpBase
constexpr std::uintptr_t kExitFlagRva = 0x793390;        // cEngine::Run quits when set
constexpr std::uintptr_t kExitCheckRva = 0x2334C0;       // CMP byte [exit flag],0 in cEngine::Run
constexpr std::uintptr_t kLoadGameRva = 0x18EA60;        // cLuxSaveHandler::LoadGameFromFile
constexpr std::uintptr_t kSaveGameRva = 0x18E3A0;        // cLuxSaveHandler::SaveGameToFile
constexpr std::uintptr_t kGetEffectHandlerRva = 0x0CC880; // script cLux GetEffectHandler (gpBase+0xD0)
constexpr std::uintptr_t kGetGuiHandlerRva = 0x0CC8F0;    // script cLux GetGuiHandler (gpBase+0xE8)
constexpr std::uintptr_t kFadeInRva = 0x0A45E0;           // cLuxEffectHandler::FadeIn(float)
constexpr std::uintptr_t kSetHudInputFocusRva = 0x0F65C0; // cLuxGuiHandler::SetGameHudInputFocus(bool)
constexpr std::uintptr_t kWStringAssignRva = 0x0096C0;   // std::wstring::assign(ptr, len)
constexpr std::uintptr_t kDebugHandlerVtableRva = 0x665328;
constexpr std::uintptr_t kDebugPendingUpdateRva = 0x078FB0; // its slot 7
constexpr std::uintptr_t kSaveHandlerVtableRva = 0x68E178; // primary (0x68E068 is the secondary base)
constexpr std::uintptr_t kInputVtableRva = 0x6BBA18;      // hpl::cLowLevelInputSDL
constexpr std::uintptr_t kStopRecordingRva = 0x4341A0;    // its slot 12
constexpr std::uintptr_t kStopPlaybackRva = 0x432CD0;     // its slot 15
constexpr std::uintptr_t kSetGamePausedScriptRva = 0x0CCC70; // cLux_SetGamePaused (script thunk)
constexpr std::uintptr_t kSetGamePausedRva = 0x072120;    // cLuxDebugHandler::SetGamePaused
constexpr std::uintptr_t kContinueLoadingRva = 0x182470;  // cLuxSaveHandler::ContinueLoading(bool)

constexpr std::size_t kBaseEngine = 0x00;
constexpr std::size_t kBaseDebugHandler = 0xC8;  // gpBase[0x19]
constexpr std::size_t kBaseSaveHandler = 0x128;  // gpBase[0x25]
constexpr std::size_t kBaseLoadHandler = 0x138;  // gpBase[0x27]
constexpr std::size_t kBaseSaveFolder = 0x3F8;   // tWString
constexpr std::size_t kBaseMapHandler = 0x148;   // ->+0x90 the current map
constexpr std::size_t kBaseEffectHandler = 0xD0;
constexpr std::size_t kBaseGuiHandler = 0xE8;
constexpr std::size_t kGuiHudInputFocus = 0x192;  // set while a menu has the input
constexpr std::size_t kEffectFading = 0x180;
constexpr std::size_t kEffectFadeGoal = 0x184;    // float, 1 = black
constexpr std::size_t kEffectFadeAlpha = 0x188;   // float, current
constexpr std::size_t kMapHandlerCurrentMap = 0x90;
constexpr std::size_t kEngineInput = 0xB8;
constexpr std::size_t kInputLowLevel = 0xD8;
constexpr std::size_t kEnginePauseUnfocused = 0x82;
constexpr std::size_t kLoadHandlerBusyA = 0x79;
constexpr std::size_t kLoadHandlerBusyB = 0x7B;
constexpr std::size_t kSaveBusy = 0x2C0;
constexpr std::size_t kSaveLoadJob = 0x2D0;
constexpr std::size_t kSaveLoadState = 0x2C4;
// Wait after header / wait after load (2 bytes). Set by DelayedLoadGameFromFile,
// cleared by ContinueLoading(true); LoadGameFromFile leaves them, and before the
// first delayed load they hold whatever was there, so a load stops after the
// header waiting for the menu's "Last time on SOMA" screen.
constexpr std::size_t kSaveWaitFlags = 0x270;
constexpr std::size_t kDebugGamePaused = 0x2D4;  // cLux_GetGamePaused
constexpr std::size_t kDebugWidget = 0x168;       // never initialised (trap)
constexpr std::size_t kDebugPausedBox = 0x22A;    // never initialised (trap)
constexpr std::size_t kDebugArmed = 0x389;
constexpr std::size_t kDebugPendingRecord = 0x38A;
constexpr std::size_t kDebugPendingPlayback = 0x38B;
constexpr std::size_t kDebugInputPath = 0x390;    // tWString
constexpr std::size_t kDebugRecordFlag = 0x429;
constexpr std::size_t kInputPlaying = 0x3C;
constexpr std::size_t kInputRecording = 0x3D;
constexpr std::size_t kInputPaused = 0x3F;
constexpr std::size_t kInputRemaining = 0x60;     // size_t
constexpr std::size_t kInputTotal = 0x70;         // int
constexpr std::size_t kInputWindowOwner = 0x48;   // ->+0x30 SDL_Window*
// Window state the input pump keeps from SDL window events (ignored while
// recording or playing): minimized, mouse inside, keyboard focus, shown.
constexpr std::size_t kInputMinimized = 0x50;
constexpr std::size_t kInputMouseInside = 0x51;
constexpr std::size_t kInputKeyboardFocus = 0x52;
constexpr std::size_t kInputShown = 0x53;
constexpr std::size_t kWindowSdl = 0x30;

constexpr double kStallSeconds = 10.0;
constexpr std::size_t kTrackCapacity = 60 * 60 * 120; // two hours at 60 Hz

// MSVC 2010 std::wstring.
struct GameWString {
    union {
        wchar_t buffer[8];
        wchar_t* pointer;
    };
    std::size_t size;
    std::size_t capacity;
};
static_assert(sizeof(GameWString) == 0x20);

using AssignFn = void*(__fastcall*)(void* string, const wchar_t* text, std::size_t length);
using LoadGameFn = void(__fastcall*)(void* saveHandler, const GameWString* path);
using SaveGameFn = void(__fastcall*)(void* saveHandler, const GameWString* path, bool checkpoint);
using FadeInFn = void(__fastcall*)(void* effectHandler, float seconds);
using SetHudInputFocusFn = void(__fastcall*)(void* guiHandler, bool focus);
using InputFn = void(__fastcall*)(void* input);
using SetGamePausedFn = void(__fastcall*)(void* debugHandler, bool paused);
using SdlPushEventFn = int(__cdecl*)(void* event);
using SdlGetWindowIdFn = std::uint32_t(__cdecl*)(void* window);
using SdlGetWindowFlagsFn = std::uint32_t(__cdecl*)(void* window);
using SdlGetFocusFn = void*(__cdecl*)();

constexpr std::uint32_t kSdlWindowHidden = 0x8;
constexpr std::uint32_t kSdlWindowMinimized = 0x40;
constexpr std::uint32_t kSdlWindowInputFocus = 0x200;
constexpr std::uint32_t kSdlWindowMouseFocus = 0x400;

enum class State {
    waitingForMenu,
    preloading,  // first load, from the main menu
    settling,    // in game: close the menu, then reload in game
    loading,     // the in-game reload that starts the recorder
    running,
    finishing,
    done,
    failed,
};

const wchar_t* StateName(State state) {
    switch (state) {
    case State::waitingForMenu: return L"waiting for the main menu";
    case State::preloading: return L"loading from the main menu";
    case State::settling: return L"settling in game";
    case State::loading: return L"loading";
    case State::running: return L"running";
    case State::finishing: return L"finishing";
    case State::done: return L"done";
    case State::failed: return L"failed";
    }
    return L"?";
}

Options g_options{};
bool g_enabled = false;
std::uintptr_t g_base = 0;
AssignFn g_assign = nullptr;
LoadGameFn g_loadGame = nullptr;
SaveGameFn g_saveGame = nullptr;
FadeInFn g_fadeIn = nullptr;
SetHudInputFocusFn g_setHudInputFocus = nullptr;
SetGamePausedFn g_setGamePaused = nullptr;
SdlPushEventFn g_sdlPushEvent = nullptr;
SdlGetWindowIdFn g_sdlGetWindowId = nullptr;
SdlGetWindowFlagsFn g_originalGetWindowFlags = nullptr;
SdlGetFocusFn g_originalGetKeyboardFocus = nullptr;
SdlGetFocusFn g_originalGetMouseFocus = nullptr;
// Unattended sessions: the game window counts as focused (the game ignores
// input to a background window, and a queued run's window is often behind).
bool g_forceFocus = false;
std::atomic<void*> g_forcedWindow{nullptr};

std::uint32_t __cdecl GetWindowFlagsDetour(void* window) {
    std::uint32_t flags = g_originalGetWindowFlags(window);
    void* const forced = g_forcedWindow.load(std::memory_order_relaxed);
    if (forced != nullptr && window == forced) {
        flags |= kSdlWindowInputFocus | kSdlWindowMouseFocus;
        flags &= ~(kSdlWindowHidden | kSdlWindowMinimized);
    }
    return flags;
}

void* __cdecl GetKeyboardFocusDetour() {
    void* const forced = g_forcedWindow.load(std::memory_order_relaxed);
    return forced != nullptr ? forced : g_originalGetKeyboardFocus();
}

void* __cdecl GetMouseFocusDetour() {
    void* const forced = g_forcedWindow.load(std::memory_order_relaxed);
    return forced != nullptr ? forced : g_originalGetMouseFocus();
}

State g_state = State::waitingForMenu;
LARGE_INTEGER g_frequency{};
double g_firstFrame = -1.0;
double g_stateSince = 0.0;
double g_finishAt = 0.0;
double g_runningSince = 0.0;
std::int32_t g_tick = 0;
std::uint32_t g_markers = 0;
bool g_f9Down = false;
bool g_f11Down = false;
std::wstring g_originalFolder;
bool g_folderChanged = false;
std::uint8_t g_originalPauseUnfocused = 0;
bool g_pauseChanged = false;
std::size_t g_lastRemaining = 0;
double g_lastProgress = 0.0;
std::uint64_t g_cameraMisses = 0;
std::vector<TrackSample> g_track;
TrackComparison g_comparison;
std::vector<KeyHold> g_holds;
std::vector<std::uint8_t> g_holdDown;
std::wstring g_result = L"incomplete";

double Now() {
    // The probes run without a session too (free play), before or without
    // Install: the frequency is read on first use.
    if (g_frequency.QuadPart == 0) QueryPerformanceFrequency(&g_frequency);
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(g_frequency.QuadPart);
}

template <typename T>
T& Field(std::uintptr_t object, std::size_t offset) {
    return *reinterpret_cast<T*>(object + offset);
}

bool Matches(std::uintptr_t address, std::initializer_list<int> bytes) {
    const auto* code = reinterpret_cast<const std::uint8_t*>(address);
    std::size_t index = 0;
    for (const int expected : bytes) {
        if (expected >= 0 && code[index] != static_cast<std::uint8_t>(expected)) return false;
        ++index;
    }
    return true;
}

std::uintptr_t RipTarget(std::uintptr_t displacement, std::uintptr_t next) {
    std::int32_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(displacement), sizeof(value));
    return next + static_cast<std::intptr_t>(value);
}

std::uintptr_t VtableSlot(std::uintptr_t vtableRva, std::size_t slot) {
    return *reinterpret_cast<const std::uintptr_t*>(g_base + vtableRva + slot * 8);
}

// Reads a live game object that may have been freed; never faults.
// RtlVirtualUnwind on a copied stack: a frame register that points outside
// the copy faults instead of being read.
bool SafeUnwind(DWORD64 imageBase, PRUNTIME_FUNCTION function, CONTEXT& context,
                PVOID& handlerData, DWORD64& establisher) noexcept {
    __try {
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, function, &context,
                         &handlerData, &establisher, nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCopy(void* destination, const void* source, std::size_t size) noexcept {
    __try {
        std::memcpy(destination, source, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::wstring ReadGameString(std::uintptr_t address) {
    const auto& string = *reinterpret_cast<const GameWString*>(address);
    if (string.size > 4096) return {};
    const wchar_t* text = string.capacity >= 8 ? string.pointer : string.buffer;
    return std::wstring(text, string.size);
}

void AssignGameString(std::uintptr_t address, const std::wstring& text) {
    g_assign(reinterpret_cast<void*>(address), text.c_str(), text.size());
}

// A read-only argument string pointing at our own storage.
GameWString MakeArgument(const std::wstring& text) {
    GameWString string{};
    string.size = text.size();
    if (text.size() < 8) {
        std::memcpy(string.buffer, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        string.capacity = 7;
    } else {
        string.pointer = const_cast<wchar_t*>(text.c_str());
        string.capacity = text.size();
    }
    return string;
}

struct Objects {
    std::uintptr_t base = 0;
    std::uintptr_t engine = 0;
    std::uintptr_t debug = 0;
    std::uintptr_t save = 0;
    std::uintptr_t load = 0;
    std::uintptr_t input = 0;
};

double g_lastDiagnostic = 0.0;

std::wstring Rva(std::uintptr_t address) {
    std::wostringstream text;
    text << L"0x" << std::hex << std::uppercase
         << (address >= g_base ? address - g_base : address);
    return text.str();
}

// Why the session is not moving on: logged when the reason changes, and at
// most once a minute while it stays (each log line is flushed to disk on the
// game's main thread).
std::wstring g_lastDiagnosticText;
void Diagnose(const std::wstring& message) {
    const double now = Now();
    if (message == g_lastDiagnosticText && now - g_lastDiagnostic < 60.0) return;
    if (message != g_lastDiagnosticText && now - g_lastDiagnostic < 1.0) return;
    g_lastDiagnostic = now;
    g_lastDiagnosticText = message;
    log::Write(log::Level::info, L"Session: waiting: " + message);
}

// The game objects, each checked against its class's vtable.
bool ResolveObjects(Objects& objects) {
    objects.base = *reinterpret_cast<const std::uintptr_t*>(g_base + kBaseGlobalRva);
    if (objects.base == 0) {
        Diagnose(L"gpBase is null");
        return false;
    }
    objects.engine = Field<std::uintptr_t>(objects.base, kBaseEngine);
    objects.debug = Field<std::uintptr_t>(objects.base, kBaseDebugHandler);
    objects.save = Field<std::uintptr_t>(objects.base, kBaseSaveHandler);
    objects.load = Field<std::uintptr_t>(objects.base, kBaseLoadHandler);
    if (objects.engine == 0 || objects.debug == 0 || objects.save == 0 || objects.load == 0) {
        Diagnose(L"a handler is null");
        return false;
    }
    const std::uintptr_t engineInput = Field<std::uintptr_t>(objects.engine, kEngineInput);
    if (engineInput == 0) {
        Diagnose(L"cEngine input is null");
        return false;
    }
    objects.input = Field<std::uintptr_t>(engineInput, kInputLowLevel);
    const std::uintptr_t debugVtable = Field<std::uintptr_t>(objects.debug, 0);
    const std::uintptr_t saveVtable = Field<std::uintptr_t>(objects.save, 0);
    const std::uintptr_t inputVtable =
        objects.input == 0 ? 0 : Field<std::uintptr_t>(objects.input, 0);
    if (debugVtable != g_base + kDebugHandlerVtableRva ||
        saveVtable != g_base + kSaveHandlerVtableRva ||
        inputVtable != g_base + kInputVtableRva) {
        Diagnose(L"vtables debug=" + Rva(debugVtable) + L" save=" + Rva(saveVtable) +
                 L" input=" + Rva(inputVtable));
        return false;
    }
    return true;
}

void SetState(State state) {
    g_state = state;
    g_stateSince = Now();
    log::Write(log::Level::info, std::wstring(L"Session: ") + StateName(state) + L".");
}

void Fail(const std::wstring& reason) {
    log::Write(log::Level::error, L"Session failed: " + reason);
    g_result = L"failed: " + reason;
    g_finishAt = Now() + g_options.exitDelaySeconds;
    SetState(State::failed);
}

bool GameHasFocus() {
    const HWND foreground = GetForegroundWindow();
    DWORD process = 0;
    if (foreground != nullptr) GetWindowThreadProcessId(foreground, &process);
    return process == GetCurrentProcessId();
}

bool WriteFileText(const std::wstring& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(file);
}

bool ReadFileText(const std::wstring& path, std::string& text) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    std::ostringstream buffer;
    buffer << file.rdbuf();
    text = buffer.str();
    return true;
}

std::wstring RedirectFolder(const std::wstring& original) {
    wchar_t temp[MAX_PATH]{};
    const DWORD length = GetTempPathW(MAX_PATH, temp);
    if (length == 0 || length >= MAX_PATH) return {};
    std::wstring folder = std::wstring(temp, length) + L"SOMA.FPSFix\\saves\\";
    CreateDirectoryW((std::wstring(temp, length) + L"SOMA.FPSFix").c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    // Keep the original's separator style; the game joins folder and file name.
    if (original.find(L'/') != std::wstring::npos) {
        for (wchar_t& ch : folder) {
            if (ch == L'\\') ch = L'/';
        }
    }
    return folder;
}

void PushKey(const Objects& objects, const KeyHold& hold, bool down) {
    if (g_sdlPushEvent == nullptr || g_sdlGetWindowId == nullptr) return;
    const std::uintptr_t owner = Field<std::uintptr_t>(objects.input, kInputWindowOwner);
    void* const window = owner == 0 ? nullptr : Field<void*>(owner, kWindowSdl);
    std::array<std::uint8_t, 56> event{};
    const std::uint32_t type = down ? 0x300U : 0x301U; // SDL_KEYDOWN / SDL_KEYUP
    const std::uint32_t timestamp = GetTickCount();
    const std::uint32_t windowId = window == nullptr ? 0U : g_sdlGetWindowId(window);
    std::memcpy(event.data() + 0, &type, 4);
    std::memcpy(event.data() + 4, &timestamp, 4);
    std::memcpy(event.data() + 8, &windowId, 4);
    event[12] = down ? 1 : 0; // state
    std::memcpy(event.data() + 16, &hold.scancode, 4);
    std::memcpy(event.data() + 20, &hold.keycode, 4);
    const std::uint16_t modifier = down ? hold.modifier : 0;
    std::memcpy(event.data() + 24, &modifier, 2);
    g_sdlPushEvent(event.data());
}

// What a real focus change delivers: SDL window events (shown, mouse entered,
// keyboard focus gained). Game modules react to them, not only to the flags.
void PushFocusEvents(const Objects& objects) {
    if (g_sdlPushEvent == nullptr || g_sdlGetWindowId == nullptr) return;
    const std::uintptr_t owner = Field<std::uintptr_t>(objects.input, kInputWindowOwner);
    void* const window = owner == 0 ? nullptr : Field<void*>(owner, kWindowSdl);
    if (window == nullptr) return;
    const std::uint32_t windowId = g_sdlGetWindowId(window);
    for (const std::uint8_t id : {std::uint8_t{1}, std::uint8_t{10}, std::uint8_t{12}}) {
        std::array<std::uint8_t, 56> event{};
        const std::uint32_t type = 0x200; // SDL_WINDOWEVENT
        const std::uint32_t timestamp = GetTickCount();
        std::memcpy(event.data() + 0, &type, 4);
        std::memcpy(event.data() + 4, &timestamp, 4);
        std::memcpy(event.data() + 8, &windowId, 4);
        event[12] = id; // SHOWN, ENTER, FOCUS_GAINED
        g_sdlPushEvent(event.data());
    }
}

void RestoreFolderAndPause(const Objects& objects, bool keepRedirect) {
    if (g_folderChanged && !keepRedirect) {
        AssignGameString(objects.base + kBaseSaveFolder, g_originalFolder);
        g_folderChanged = false;
    }
    if (g_pauseChanged) {
        Field<std::uint8_t>(objects.engine, kEnginePauseUnfocused) = g_originalPauseUnfocused;
        g_pauseChanged = false;
    }
}

// Two loads: the first from the main menu (which leaves the menu script's
// menu open and the player without input; see MAPPING.md), the second in
// game, as the developers' QuickRecord did, with the recorder pending.
void StartLoad(const Objects& objects, bool final, bool saveJustQueued = false) {
    const auto busy = [&]() {
        return Field<std::uint8_t>(objects.save, kSaveBusy) != 0 ||
               Field<std::uintptr_t>(objects.save, kSaveLoadJob) != 0;
    };
    if (busy()) {
        Diagnose(L"the save handler is busy");
        return; // try again next frame
    }
    const std::wstring save = g_options.base + L".sav";
    if (!saveJustQueued && GetFileAttributesW(save.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Fail(L"save not found: " + save);
        return;
    }

    if (g_forceFocus) PushFocusEvents(objects);

    // Keep the game ticking while its window is in the background; the
    // recorder itself counts as focused once it runs.
    if (!g_pauseChanged) {
        g_originalPauseUnfocused = Field<std::uint8_t>(objects.engine, kEnginePauseUnfocused);
        g_pauseChanged = true;
    }
    Field<std::uint8_t>(objects.engine, kEnginePauseUnfocused) = 0;

    // Two uninitialised debug-menu fields the dev builds' debug GUI sets.
    Field<std::uintptr_t>(objects.debug, kDebugWidget) = 0;
    Field<std::uint8_t>(objects.debug, kDebugPausedBox) = 0;
    Field<std::uint8_t>(objects.debug, kDebugRecordFlag) = 0;
    AssignGameString(objects.debug + kDebugInputPath, g_options.base + L".input");

    // The save handler prefixes its folder; load by full path with an empty
    // folder until the load has finished, as the debug handler does.
    if (!g_folderChanged) {
        g_originalFolder = ReadGameString(objects.base + kBaseSaveFolder);
        g_folderChanged = true;
        log::Write(log::Level::info, L"Session: save folder was '" + g_originalFolder + L"'.");
    }
    AssignGameString(objects.base + kBaseSaveFolder, L"");

    const GameWString argument = MakeArgument(save);
    Field<std::uint16_t>(objects.save, kSaveWaitFlags) = 0; // ContinueLoading(true)
    g_loadGame(reinterpret_cast<void*>(objects.save), &argument);
    if (!busy()) {
        RestoreFolderAndPause(objects, false);
        Fail(L"LoadGameFromFile refused " + save + L" (see the game's log)");
        return;
    }
    // The main menu pauses the game (cLux_SetGamePaused), which holds the
    // load; the menu's own StartSavedGameLoad unpauses it the same way.
    if (Field<std::uint8_t>(objects.debug, kDebugGamePaused) != 0) {
        g_setGamePaused(reinterpret_cast<void*>(objects.debug), false);
        log::Write(log::Level::info, L"Session: game unpaused for the load.");
    }
    if (final) {
        Field<std::uint8_t>(objects.debug, g_options.mode == Mode::record
                                               ? kDebugPendingRecord
                                               : kDebugPendingPlayback) = 1;
    }
    log::Write(log::Level::info, L"Session: loading " + save + L".");
    SetState(final ? State::loading : State::preloading);
}

// StartInGame: the player pressed F11 in the running game. As the debug
// handler's QuickRecord: save to <base>.sav, load it again (the save thread
// runs the two in order), record from the end of that load. The save is the
// recording's starting point for every replay.
void StartFromGame(const Objects& objects) {
    const std::uintptr_t mapHandler = Field<std::uintptr_t>(objects.base, kBaseMapHandler);
    const bool inMap =
        mapHandler != 0 && Field<std::uintptr_t>(mapHandler, kMapHandlerCurrentMap) != 0;
    const bool idle = Field<int>(objects.save, kSaveLoadState) == 0 &&
                      Field<std::uint8_t>(objects.save, kSaveBusy) == 0 &&
                      Field<std::uintptr_t>(objects.save, kSaveLoadJob) == 0;
    if (!inMap || !idle || Field<std::uint8_t>(objects.debug, kDebugGamePaused) != 0) {
        log::Write(log::Level::warning,
                   L"Session: F11 ignored: not in a running game (in a menu, paused or loading).");
        return;
    }
    const std::wstring save = g_options.base + L".sav";
    DeleteFileW(save.c_str());
    if (!g_folderChanged) {
        g_originalFolder = ReadGameString(objects.base + kBaseSaveFolder);
        g_folderChanged = true;
    }
    AssignGameString(objects.base + kBaseSaveFolder, L"");
    const GameWString argument = MakeArgument(save);
    g_saveGame(reinterpret_cast<void*>(objects.save), &argument, false);
    log::Write(log::Level::info, L"Session: F11: saving the game to " + save +
                                     L"; it is loaded again and recording starts after the load.");
    StartLoad(objects, true, true);
}

void WriteOutputs() {
    const bool record = g_options.mode == Mode::record;
    const std::wstring trackPath = record ? g_options.base + L".track" : g_options.outputTrack;
    if (!trackPath.empty()) {
        if (WriteFileText(trackPath, FormatTrack(g_track))) {
            log::Write(log::Level::info, L"Session: wrote " + std::to_wstring(g_track.size()) +
                                             L" ticks to " + trackPath + L".");
        } else {
            log::Write(log::Level::error, L"Session: could not write " + trackPath + L".");
        }
    }
    std::wostringstream summary;
    summary << std::fixed << std::setprecision(4) << L"Session result: " << g_result
            << L", mode=" << (record ? L"record" : L"playback") << L", ticks=" << g_tick
            << L", markers=" << g_markers << L", cameraMisses=" << g_cameraMisses;
    if (!record) {
        summary << L", compared=" << g_comparison.Compared()
                << L", exact=" << g_comparison.ExactTicks()
                << L", camera vs recording: max " << g_comparison.MaxDistance() << L" m at tick "
                << g_comparison.MaxDistanceTick() << L", mean " << g_comparison.MeanDistance()
                << L" m, first tick over 0.25 m: " << g_comparison.FirstDivergedTick();
    }
    log::Write(log::Level::info, summary.str());
}

void Finish(const Objects& objects, const std::wstring& result) {
    g_result = result;
    if (g_options.mode == Mode::record) {
        reinterpret_cast<InputFn>(VtableSlot(kInputVtableRva, 12))(
            reinterpret_cast<void*>(objects.input));
    } else {
        reinterpret_cast<InputFn>(VtableSlot(kInputVtableRva, 15))(
            reinterpret_cast<void*>(objects.input));
    }
    WriteOutputs();
    if (!g_options.censusDir.empty()) census::WriteReport(g_options.censusDir);
    g_finishAt = Now() + g_options.exitDelaySeconds;
    SetState(State::finishing);
}

void Quit(const Objects& objects) {
    g_forcedWindow.store(nullptr, std::memory_order_relaxed);
    const bool quit = g_options.mode == Mode::playback || g_options.quitAfterRecord;
    RestoreFolderAndPause(objects, quit && g_options.redirectSaves);
    if (quit) {
        log::Write(log::Level::info, L"Session: quitting the game.");
        *reinterpret_cast<volatile std::uint8_t*>(g_base + kExitFlagRva) = 1;
    }
    SetState(State::done);
}

// ---- frame captures (diagnostics) ----------------------------------------
using GlGetIntegervFn = void(__stdcall*)(std::uint32_t name, std::int32_t* values);
using GlReadPixelsFn = void(__stdcall*)(std::int32_t x, std::int32_t y, std::int32_t width,
                                        std::int32_t height, std::uint32_t format,
                                        std::uint32_t type, void* pixels);
GlGetIntegervFn g_glGetIntegerv = nullptr;
GlReadPixelsFn g_glReadPixels = nullptr;
double g_nextCapture = 0.0;
std::vector<std::uint8_t> g_capturePixels;

void WriteBmp(const std::wstring& path, int width, int height, const std::uint8_t* bgra) {
    // Bottom-up 32-bit BMP: glReadPixels rows are bottom-up too.
    const std::uint32_t imageSize = static_cast<std::uint32_t>(width * height * 4);
    std::uint8_t header[54]{};
    const std::uint32_t fileSize = 54 + imageSize;
    header[0] = 'B';
    header[1] = 'M';
    std::memcpy(header + 2, &fileSize, 4);
    const std::uint32_t offset = 54, infoSize = 40;
    std::memcpy(header + 10, &offset, 4);
    std::memcpy(header + 14, &infoSize, 4);
    std::memcpy(header + 18, &width, 4);
    std::memcpy(header + 22, &height, 4);
    const std::uint16_t planes = 1, bits = 32;
    std::memcpy(header + 26, &planes, 2);
    std::memcpy(header + 28, &bits, 2);
    std::memcpy(header + 34, &imageSize, 4);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(header), sizeof(header));
    file.write(reinterpret_cast<const char*>(bgra), imageSize);
}

// ---- watchdog: a running session whose game stops ticking ---------------
// Logs every thread's stack (module+offset, unwound with the modules' own
// unwind data), the engine's main thread first, then ends the game so the
// queue job finishes.
constexpr double kHangSeconds = 20.0;
// Any state (menus, loads): no OnDraw at all for this long.
constexpr double kFrozenSeconds = 60.0;
std::atomic<std::int32_t> g_watchTick{-1};
std::atomic<std::uint64_t> g_watchFrames{0};
std::atomic<DWORD> g_mainThread{0};
HANDLE g_watchdog = nullptr;

std::wstring Frame(DWORD64 address) {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH]{};
    std::wostringstream text;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module) &&
        GetModuleFileNameW(module, path, MAX_PATH) != 0) {
        const wchar_t* name = wcsrchr(path, L'\\');
        text << (name != nullptr ? name + 1 : path) << L"+0x" << std::hex << std::uppercase
             << (address - reinterpret_cast<DWORD64>(module));
    } else {
        text << L"0x" << std::hex << std::uppercase << address;
    }
    return text.str();
}

// While the thread is suspended only its registers and the top of its stack
// are copied (no allocation, no loader call: the thread may hold the heap or
// loader lock, and waiting for it would hang the game). The unwinding runs on
// the copy after the thread is resumed.
void LogStack(DWORD threadId, const wchar_t* label) {
    constexpr std::size_t kCopy = 64 * 1024;
    constexpr std::size_t kPage = 4096;
    constexpr int kDepth = 40;
    std::vector<std::uint8_t> copy(kCopy);
    std::array<DWORD64, kDepth> frames{};
    int count = 0;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                   THREAD_QUERY_INFORMATION, FALSE, threadId);
    if (thread == nullptr) return;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    DWORD64 low = 0;
    std::size_t copied = 0;
    bool captured = false;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        if (GetThreadContext(thread, &context)) {
            captured = true;
            low = context.Rsp;
            // Page by page up to the first unreadable one (the stack's end).
            while (copied < kCopy) {
                const std::size_t chunk =
                    std::min<std::size_t>(kPage - ((low + copied) % kPage), kCopy - copied);
                if (!SafeCopy(copy.data() + copied,
                              reinterpret_cast<const void*>(low + copied), chunk)) {
                    break;
                }
                copied += chunk;
            }
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    if (captured) {
        const auto base = reinterpret_cast<DWORD64>(copy.data());
        const auto toCopy = [&](DWORD64& value) {
            if (value >= low && value < low + copied) value = base + (value - low);
        };
        const auto inCopy = [&](DWORD64 value, std::size_t size) {
            return value >= base && value + size <= base + copied;
        };
        toCopy(context.Rsp);
        while (count < kDepth && context.Rip != 0) {
            frames[count++] = context.Rip;
            toCopy(context.Rbp);
            if (!inCopy(context.Rsp, 8)) break;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
            if (function == nullptr) {
                context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
                context.Rsp += 8;
            } else {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                if (!SafeUnwind(imageBase, function, context, handlerData, establisher)) break;
            }
            toCopy(context.Rsp);
        }
    }
    std::wostringstream line;
    line << L"Watchdog: " << label << L" thread " << threadId << L":";
    for (int index = 0; index < count; ++index) line << L" " << Frame(frames[index]);
    log::Write(log::Level::error, line.str());
}

// ---- stall probe ----------------------------------------------------------
std::atomic<std::uint64_t> g_stallFrames{0};
std::atomic<DWORD> g_stallMainThread{0};
DWORD g_stallRenderThread = 0;
unsigned int g_stallThresholdMs = 0;

DWORD WINAPI StallMain(void*) {
    std::uint64_t lastFrames = 0;
    double lastChange = Now();
    bool logged = false;
    int reports = 0;
    for (;;) {
        Sleep(10);
        const double now = Now();
        const std::uint64_t frames = g_stallFrames.load(std::memory_order_relaxed);
        if (frames != lastFrames) {
            lastFrames = frames;
            lastChange = now;
            logged = false;
            continue;
        }
        const DWORD main = g_stallMainThread.load(std::memory_order_relaxed);
        if (logged || main == 0 || frames == 0 || reports >= 40 ||
            (now - lastChange) * 1000.0 < g_stallThresholdMs) {
            continue;
        }
        logged = true;
        ++reports;
        log::Write(log::Level::warning,
                   L"Stall probe: no frame for " +
                       std::to_wstring(static_cast<int>((now - lastChange) * 1000.0)) +
                       L" ms (session tick " + std::to_wstring(g_tick) + L"); stacks follow");
        LogStack(main, L"main (stall)");
        if (g_stallRenderThread != 0) LogStack(g_stallRenderThread, L"render (stall)");
    }
}

// ---- slow-message probe ----------------------------------------------------
std::atomic<int> g_slowMessage{-1};          // message the main thread is in, -1: none
std::atomic<std::uint64_t> g_slowMessageSerial{0};
std::atomic<double> g_slowMessageStart{0.0};
unsigned int g_slowThresholdMs = 0;

DWORD WINAPI SlowMessageMain(void*) {
    timeBeginPeriod(1);
    std::uint64_t sampledSerial = 0;
    int samples = 0;
    for (;;) {
        Sleep(1);
        if (samples >= 80) continue;
        const int message = g_slowMessage.load(std::memory_order_acquire);
        if (message < 0) continue;
        const std::uint64_t serial = g_slowMessageSerial.load(std::memory_order_acquire);
        if (serial == sampledSerial) continue;
        const double elapsed =
            (Now() - g_slowMessageStart.load(std::memory_order_relaxed)) * 1000.0;
        if (elapsed < g_slowThresholdMs) continue;
        const DWORD main = g_stallMainThread.load(std::memory_order_relaxed);
        if (main == 0) continue;
        sampledSerial = serial;
        ++samples;
        log::Write(log::Level::warning,
                   L"Slow message: updater message " + std::to_wstring(message) + L" running " +
                       std::to_wstring(static_cast<int>(elapsed)) + L" ms; main stack follows");
        LogStack(main, L"main (slow message)");
    }
}

DWORD WINAPI WatchdogMain(void*) {
    std::int32_t lastTick = -2;
    double lastChange = 0.0;
    std::uint64_t lastFrames = 0;
    double lastFrame = Now();
    for (;;) {
        Sleep(1000);
        if (g_state == State::done || g_state == State::failed) return 0;
        const double now = Now();
        const std::uint64_t frames = g_watchFrames.load(std::memory_order_relaxed);
        if (frames != lastFrames) {
            lastFrames = frames;
            lastFrame = now;
        }
        const bool frozen = now - lastFrame >= kFrozenSeconds;
        const std::int32_t tick = g_watchTick.load(std::memory_order_relaxed);
        if (!frozen && (g_state != State::running || tick != lastTick)) {
            lastTick = tick;
            lastChange = now;
            continue;
        }
        if (!frozen && now - lastChange < kHangSeconds) continue;
        log::Write(log::Level::error,
                   frozen ? L"Watchdog: no frame for " +
                                std::to_wstring(static_cast<int>(kFrozenSeconds)) +
                                L" s (state " + std::to_wstring(static_cast<int>(g_state)) +
                                L"); thread stacks follow, then the game is ended."
                          : L"Watchdog: the session has not ticked for " +
                                std::to_wstring(static_cast<int>(kHangSeconds)) + L" s (tick " +
                                std::to_wstring(tick) +
                                L"); thread stacks follow, then the game is ended.");
        const DWORD main = g_mainThread.load(std::memory_order_relaxed);
        if (main != 0) LogStack(main, L"main");
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot != INVALID_HANDLE_VALUE) {
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            for (BOOL more = Thread32First(snapshot, &entry); more;
                 more = Thread32Next(snapshot, &entry)) {
                if (entry.th32OwnerProcessID == GetCurrentProcessId() &&
                    entry.th32ThreadID != GetCurrentThreadId() && entry.th32ThreadID != main) {
                    LogStack(entry.th32ThreadID, L"other");
                }
            }
            CloseHandle(snapshot);
        }
        TerminateProcess(GetCurrentProcess(), 3);
        return 0;
    }
}

} // namespace

void BeforePresent() noexcept {
    if (!g_enabled || g_options.captureSeconds == 0 || g_options.captureDir.empty() ||
        g_glReadPixels == nullptr || g_firstFrame < 0.0) {
        return;
    }
    const double now = Now();
    if (now < g_nextCapture) return;
    g_nextCapture = now + g_options.captureSeconds;
    std::int32_t viewport[4]{};
    std::int32_t packBuffer = 0;
    g_glGetIntegerv(0x0BA2, viewport);    // GL_VIEWPORT
    g_glGetIntegerv(0x88ED, &packBuffer); // GL_PIXEL_PACK_BUFFER_BINDING
    const int width = viewport[2];
    const int height = viewport[3];
    if (packBuffer != 0 || width <= 0 || height <= 0 || width > 8192 || height > 8192) return;
    g_capturePixels.resize(static_cast<std::size_t>(width) * height * 4);
    g_glReadPixels(0, 0, width, height, 0x80E1 /* GL_BGRA */, 0x1401 /* GL_UNSIGNED_BYTE */,
                   g_capturePixels.data());
    for (std::size_t index = 3; index < g_capturePixels.size(); index += 4) {
        g_capturePixels[index] = 255;
    }
    wchar_t name[96]{};
    swprintf_s(name, L"\\frame-%05.1fs-%s-tick%d.bmp", now - g_firstFrame,
               g_state == State::running ? L"running" : StateName(g_state), g_tick);
    std::wstring file = g_options.captureDir + name;
    for (wchar_t& ch : file) {
        if (ch == L' ') ch = L'_';
    }
    // The file is written on a thread of its own: a synchronous 8 MB write
    // stalled frames by up to 0.9 s and showed up in every frame trace that
    // took captures.
    std::thread([file, width, height, pixels = std::move(g_capturePixels)]() {
        WriteBmp(file, width, height, pixels.data());
    }).detach();
    g_capturePixels = {};
}

bool Install(const Options& options, std::wstring& error) {
    g_options = options;
    if (options.mode == Mode::off) return true;
    if (options.base.empty()) {
        error = L"[Session] Base is empty";
        return false;
    }
    g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));

    // Code and data this session relies on, as mapped for the GOG build.
    const std::uintptr_t load = g_base + kLoadGameRva;
    const std::uintptr_t assign = g_base + kWStringAssignRva;
    const std::uintptr_t exitCheck = g_base + kExitCheckRva;
    if (!Matches(load, {0x48, 0x89, 0x5C, 0x24, 0x18, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00,
                        0x00, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x8B,
                        0xFA}) ||
        RipTarget(load + 0x13, load + 0x17) != g_base + kBaseGlobalRva) {
        error = L"LoadGameFromFile does not match the GOG build at RVA 0x18EA60";
        return false;
    }
    if (!Matches(assign, {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
                          0x48, 0x83, 0xEC, 0x20, 0x49, 0x8B, 0xF8, 0x48, 0x8B, 0xF2, 0x48,
                          0x8B, 0xD9, 0x48, 0x85, 0xD2, 0x74, 0x61, 0x4C, 0x8B, 0x41, 0x18,
                          0x49, 0x83, 0xF8, 0x08})) {
        error = L"std::wstring::assign does not match the GOG build at RVA 0x96C0";
        return false;
    }
    if (!Matches(exitCheck, {0x80, 0x3D, -1, -1, -1, -1, 0x00}) ||
        RipTarget(exitCheck + 2, exitCheck + 7) != g_base + kExitFlagRva) {
        error = L"cEngine::Run's exit check does not match the GOG build at RVA 0x2334C0";
        return false;
    }
    if (VtableSlot(kDebugHandlerVtableRva, 7) != g_base + kDebugPendingUpdateRva ||
        VtableSlot(kInputVtableRva, 12) != g_base + kStopRecordingRva ||
        VtableSlot(kInputVtableRva, 15) != g_base + kStopPlaybackRva) {
        error = L"debug handler or input vtables do not match the GOG build";
        return false;
    }
    const std::uintptr_t pauseThunk = g_base + kSetGamePausedScriptRva;
    if (!Matches(pauseThunk, {0x0F, 0xB6, 0xD1, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x8B,
                              0x89, 0xC8, 0x00, 0x00, 0x00, 0xE9}) ||
        RipTarget(pauseThunk + 6, pauseThunk + 10) != g_base + kBaseGlobalRva ||
        RipTarget(pauseThunk + 18, pauseThunk + 22) != g_base + kSetGamePausedRva) {
        error = L"cLux_SetGamePaused does not match the GOG build at RVA 0xCCC70";
        return false;
    }
    g_setGamePaused = reinterpret_cast<SetGamePausedFn>(g_base + kSetGamePausedRva);
    if (!Matches(g_base + kContinueLoadingRva,
                 {0x84, 0xD2, 0x75, 0x08, 0xC6, 0x81, 0xCA, 0x02, 0x00, 0x00, 0x01, 0xC3, 0x66,
                  0xC7, 0x81, 0x70, 0x02, 0x00, 0x00, 0x00, 0x00, 0xC3})) {
        error = L"ContinueLoading does not match the GOG build at RVA 0x182470";
        return false;
    }
    if (options.startInGame) {
        if (options.mode != Mode::record) {
            error = L"[Session] StartInGame is for recording";
            return false;
        }
        const std::uintptr_t saveGame = g_base + kSaveGameRva;
        if (!Matches(saveGame, {0x40, 0x55, 0x56, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8D, 0x6C,
                                0x24, 0xB8, 0x48, 0x81, 0xEC, 0x48, 0x01, 0x00, 0x00, 0x48,
                                0x8B, 0xF1, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x45, 0x0F,
                                0xB6, 0xF8}) ||
            RipTarget(saveGame + 0x19, saveGame + 0x1D) != g_base + kBaseGlobalRva) {
            error = L"SaveGameToFile does not match the GOG build at RVA 0x18E3A0";
            return false;
        }
        g_saveGame = reinterpret_cast<SaveGameFn>(saveGame);
    }
    const std::uintptr_t getEffect = g_base + kGetEffectHandlerRva;
    const std::uintptr_t getGui = g_base + kGetGuiHandlerRva;
    if (!Matches(getEffect, {0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x8B, 0x80, 0xD0, 0x00,
                             0x00, 0x00, 0xC3}) ||
        RipTarget(getEffect + 3, getEffect + 7) != g_base + kBaseGlobalRva ||
        !Matches(getGui, {0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x8B, 0x80, 0xE8, 0x00, 0x00,
                          0x00, 0xC3}) ||
        RipTarget(getGui + 3, getGui + 7) != g_base + kBaseGlobalRva ||
        !Matches(g_base + kFadeInRva, {0x33, 0xC0, 0x0F, 0x2F, 0x0D, -1, -1, -1, -1, 0xC6, 0x81,
                                       0x80, 0x01, 0x00, 0x00, 0x01, 0x89, 0x81, 0x84, 0x01,
                                       0x00, 0x00}) ||
        !Matches(g_base + kSetHudInputFocusRva,
                 {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9,
                  0x88, 0x91, 0x92, 0x01, 0x00, 0x00})) {
        error = L"effect or GUI handler functions do not match the GOG build";
        return false;
    }
    g_fadeIn = reinterpret_cast<FadeInFn>(g_base + kFadeInRva);
    g_setHudInputFocus = reinterpret_cast<SetHudInputFocusFn>(g_base + kSetHudInputFocusRva);
    g_assign = reinterpret_cast<AssignFn>(assign);
    g_loadGame = reinterpret_cast<LoadGameFn>(load);

    if (const HMODULE sdl = GetModuleHandleW(L"SDL2.dll"); sdl != nullptr) {
        g_sdlPushEvent = reinterpret_cast<SdlPushEventFn>(GetProcAddress(sdl, "SDL_PushEvent"));
        g_sdlGetWindowId =
            reinterpret_cast<SdlGetWindowIdFn>(GetProcAddress(sdl, "SDL_GetWindowID"));
    }
    g_forceFocus = options.mode == Mode::playback || options.recordSeconds != 0 ||
                   !options.autoInput.empty();
    if (g_forceFocus) {
        const HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
        const auto proc = [sdl](const char* name) {
            return sdl == nullptr ? nullptr : reinterpret_cast<void*>(GetProcAddress(sdl, name));
        };
        void* const flags = proc("SDL_GetWindowFlags");
        void* const keyboard = proc("SDL_GetKeyboardFocus");
        void* const mouse = proc("SDL_GetMouseFocus");
        if (flags == nullptr || keyboard == nullptr || mouse == nullptr ||
            MH_CreateHook(flags, reinterpret_cast<void*>(&GetWindowFlagsDetour),
                          reinterpret_cast<void**>(&g_originalGetWindowFlags)) != MH_OK ||
            MH_CreateHook(keyboard, reinterpret_cast<void*>(&GetKeyboardFocusDetour),
                          reinterpret_cast<void**>(&g_originalGetKeyboardFocus)) != MH_OK ||
            MH_CreateHook(mouse, reinterpret_cast<void*>(&GetMouseFocusDetour),
                          reinterpret_cast<void**>(&g_originalGetMouseFocus)) != MH_OK) {
            if (flags != nullptr) (void)MH_RemoveHook(flags);
            if (keyboard != nullptr) (void)MH_RemoveHook(keyboard);
            if (mouse != nullptr) (void)MH_RemoveHook(mouse);
            error = L"could not hook SDL's focus functions";
            return false;
        }
    }
    if (options.mode == Mode::record) {
        // Key injection (AutoInput, closing the menu before the reload).
        if (g_sdlPushEvent == nullptr || g_sdlGetWindowId == nullptr) {
            error = L"recording needs SDL_PushEvent and SDL_GetWindowID";
            return false;
        }
    }
    if (!options.autoInput.empty()) {
        std::string error8;
        std::string schedule;
        for (const wchar_t ch : options.autoInput) {
            schedule.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        }
        std::vector<KeyHold> scheduled;
        if (!ParseKeySchedule(schedule, scheduled, error8)) {
            error = L"[Session] AutoInput: " + std::wstring(error8.begin(), error8.end());
            return false;
        }
        if (g_sdlPushEvent == nullptr || g_sdlGetWindowId == nullptr) {
            error = L"[Session] AutoInput needs SDL_PushEvent and SDL_GetWindowID";
            return false;
        }
        g_holds.insert(g_holds.end(), scheduled.begin(), scheduled.end());
    }

    if (options.mode == Mode::playback) {
        std::string text;
        std::vector<TrackSample> reference;
        if (ReadFileText(options.base + L".track", text) && ParseTrack(text, reference)) {
            log::Write(log::Level::info, L"Session: reference track has " +
                                             std::to_wstring(reference.size()) + L" ticks.");
            g_comparison.SetReference(std::move(reference));
        } else {
            log::Write(log::Level::warning,
                       L"Session: no readable " + options.base +
                           L".track; the camera is not compared.");
        }
    }
    g_holdDown.assign(g_holds.size(), 0);
    if (options.captureSeconds != 0) {
        if (const HMODULE gl = GetModuleHandleW(L"opengl32.dll"); gl != nullptr) {
            g_glGetIntegerv = reinterpret_cast<GlGetIntegervFn>(GetProcAddress(gl, "glGetIntegerv"));
            g_glReadPixels = reinterpret_cast<GlReadPixelsFn>(GetProcAddress(gl, "glReadPixels"));
        }
        if (g_glGetIntegerv == nullptr || g_glReadPixels == nullptr) g_glReadPixels = nullptr;
    }
    g_track.reserve(kTrackCapacity);
    QueryPerformanceFrequency(&g_frequency);
    g_state = State::waitingForMenu;
    g_enabled = true;
    log::Write(log::Level::info,
               std::wstring(L"Session installed: ") +
                   (options.mode == Mode::record ? L"record " : L"playback ") + options.base);
    return true;
}

bool Enabled() noexcept { return g_enabled; }

std::int32_t CurrentTick() noexcept {
    return g_enabled && g_state == State::running ? g_tick : -1;
}

void OnFrame() noexcept {
    if (!g_enabled || g_state == State::done) return;
    g_watchFrames.fetch_add(1, std::memory_order_relaxed);
    static bool announced = false;
    if (!announced) {
        announced = true;
        g_mainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_watchdog = CreateThread(nullptr, 0, &WatchdogMain, nullptr, 0, nullptr);
        log::Write(log::Level::info, L"Session: first OnDraw message.");
    }
    Objects objects{};
    if (!ResolveObjects(objects)) return;
    const double now = Now();
    if (g_forceFocus && g_forcedWindow.load(std::memory_order_relaxed) == nullptr) {
        const std::uintptr_t owner = Field<std::uintptr_t>(objects.input, kInputWindowOwner);
        void* const window = owner == 0 ? nullptr : Field<void*>(owner, kWindowSdl);
        if (window != nullptr) {
            g_forcedWindow.store(window, std::memory_order_relaxed);
            PushFocusEvents(objects);
            log::Write(log::Level::info, L"Session: the game window counts as focused.");
        }
    }
    if (g_forceFocus && g_state != State::done) {
        // As a focused, visible window would have it: without keyboard focus
        // the game takes no player input (the GUI still gets keys).
        Field<std::uint8_t>(objects.input, kInputMinimized) = 0;
        Field<std::uint8_t>(objects.input, kInputMouseInside) = 1;
        Field<std::uint8_t>(objects.input, kInputKeyboardFocus) = 1;
        Field<std::uint8_t>(objects.input, kInputShown) = 1;
    }
    if (g_firstFrame < 0.0) {
        g_firstFrame = now;
        g_stateSince = now;
    }

    switch (g_state) {
    case State::waitingForMenu: {
        if (g_options.startInGame) {
            const bool f11 = GameHasFocus() && (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            if (f11 && !g_f11Down) StartFromGame(objects);
            g_f11Down = f11;
            if (g_state == State::waitingForMenu) {
                Diagnose(L"for F11 in game (load a save, go where the route starts)");
            }
            break;
        }
        const std::uint8_t busyA = Field<std::uint8_t>(objects.load, kLoadHandlerBusyA);
        const std::uint8_t busyB = Field<std::uint8_t>(objects.load, kLoadHandlerBusyB);
        if (now - g_firstFrame < g_options.startDelaySeconds) break;
        if (busyA == 0 && busyB == 0) {
            StartLoad(objects, false);
        } else {
            Diagnose(L"load handler +0x79=" + std::to_wstring(busyA) + L" +0x7B=" +
                     std::to_wstring(busyB) + L", save handler busy=" +
                     std::to_wstring(Field<std::uint8_t>(objects.save, kSaveBusy)));
        }
        break;
    }
    case State::preloading: {
        Field<std::uint16_t>(objects.save, kSaveWaitFlags) = 0;
        const bool idle = Field<int>(objects.save, kSaveLoadState) == 0 &&
                          Field<std::uint8_t>(objects.save, kSaveBusy) == 0 &&
                          Field<std::uintptr_t>(objects.save, kSaveLoadJob) == 0;
        if (idle && now - g_stateSince > 2.0) {
            SetState(State::settling);
        } else if (now - g_stateSince > g_options.startTimeoutSeconds) {
            RestoreFolderAndPause(objects, false);
            Fail(L"the first load did not finish");
        }
        break;
    }
    case State::settling: {
        // The main menu's menu is still open over the game: its focused
        // button is "Return to the game". Return closes it (a no-op when it is
        // not open), then the save is loaded again in game.
        static int step = 0;
        const double since = now - g_stateSince;
        if (step == 0 && since >= 1.5) {
            KeyHold enter{};
            enter.scancode = 40; // SDL_SCANCODE_RETURN
            enter.keycode = 13;  // SDLK_RETURN
            PushKey(objects, enter, true);
            step = 1;
        } else if (step == 1 && since >= 1.7) {
            KeyHold enter{};
            enter.scancode = 40;
            enter.keycode = 13;
            PushKey(objects, enter, false);
            step = 2;
        } else if (step == 2 && since >= 3.5) {
            StartLoad(objects, true);
        }
        break;
    }
    case State::loading:
        // No prompts on the way (what ContinueLoading(true) does).
        Field<std::uint16_t>(objects.save, kSaveWaitFlags) = 0;
        Diagnose(L"load state=" + std::to_wstring(Field<int>(objects.save, kSaveLoadState)) +
                 L" saveBusy=" + std::to_wstring(Field<std::uint8_t>(objects.save, kSaveBusy)) +
                 L" paused=" + std::to_wstring(Field<std::uint8_t>(objects.debug, kDebugGamePaused)) +
                 L" armed=" + std::to_wstring(Field<std::uint8_t>(objects.debug, kDebugArmed)) +
                 L" loadHandler=" + std::to_wstring(Field<std::uint8_t>(objects.load, kLoadHandlerBusyA)) +
                 L"/" + std::to_wstring(Field<std::uint8_t>(objects.load, kLoadHandlerBusyB)));
        if (now - g_stateSince > g_options.startTimeoutSeconds) {
            RestoreFolderAndPause(objects, false);
            Fail(L"the recorder did not start within " +
                 std::to_wstring(g_options.startTimeoutSeconds) + L" s");
        }
        break;
    case State::running: {
        if (g_options.captureSeconds != 0) {
            // Diagnostics: the keyboard's key bitmap (cKeyboardSDL, found by its
            // interface vtable among the cInput object's pointers).
            static double nextKeys = 0.0;
            if (now >= nextKeys) {
                nextKeys = now + 1.0;
                const std::uintptr_t cinput = Field<std::uintptr_t>(objects.engine, kEngineInput);
                std::wostringstream text;
                text << L"Session: keys at tick " << g_tick << L":";
                bool found = false;
                for (std::size_t offset = 8; offset < 0x200 && !found; offset += 8) {
                    std::uintptr_t candidate = 0;
                    if (!SafeCopy(&candidate, reinterpret_cast<const void*>(cinput + offset), 8) ||
                        candidate == 0) {
                        continue;
                    }
                    std::uintptr_t vtable = 0;
                    if (!SafeCopy(&vtable, reinterpret_cast<const void*>(candidate), 8)) continue;
                    if (vtable != g_base + 0x6F3478 && vtable != g_base + 0x6F3438) continue;
                    const std::uintptr_t keyboard =
                        vtable == g_base + 0x6F3478 ? candidate : candidate + 8;
                    std::uintptr_t bits = 0;
                    std::uint32_t words[16]{};
                    if (SafeCopy(&bits, reinterpret_cast<const void*>(keyboard + 0x48), 8) &&
                        SafeCopy(words, reinterpret_cast<const void*>(bits), sizeof(words))) {
                        found = true;
                        text << L" cInput+0x" << std::hex << offset << L" =";
                        for (const std::uint32_t word : words) text << L" " << word;
                    }
                }
                if (!found) text << L" keyboard not found";
                log::Write(log::Level::info, text.str());
            }
        }
        const bool focus = GameHasFocus();
        const bool f9 = focus && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (f9 && !g_f9Down) {
            ++g_markers;
            log::Write(log::Level::info,
                       L"Session: marker " + std::to_wstring(g_markers) + L" at tick " +
                           std::to_wstring(g_tick) + L".");
        }
        g_f9Down = f9;
        if (g_options.mode == Mode::record) {
            const bool f11 = focus && (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
            const double elapsed = now - g_runningSince;
            for (std::size_t index = 0; index < g_holds.size(); ++index) {
                const bool want = elapsed >= g_holds[index].start && elapsed < g_holds[index].end;
                if (want != (g_holdDown[index] != 0)) {
                    PushKey(objects, g_holds[index], want);
                    g_holdDown[index] = want ? 1 : 0;
                }
            }
            if ((f11 && !g_f11Down) ||
                (g_options.recordSeconds != 0 && elapsed >= g_options.recordSeconds)) {
                for (std::size_t index = 0; index < g_holds.size(); ++index) {
                    if (g_holdDown[index] != 0) PushKey(objects, g_holds[index], false);
                }
                Finish(objects, L"recorded");
            }
            g_f11Down = f11;
        } else {
            const std::size_t remaining = Field<std::size_t>(objects.input, kInputRemaining);
            if (Field<std::uint8_t>(objects.input, kInputPlaying) == 0) {
                Finish(objects, L"playback stopped by the game");
            } else if (remaining == 0) {
                Finish(objects, L"played");
            } else if (g_options.playTicks != 0 &&
                       g_tick >= static_cast<std::int32_t>(g_options.playTicks)) {
                Finish(objects, L"played (cut at " + std::to_wstring(g_options.playTicks) +
                                    L" ticks)");
            } else if (remaining != g_lastRemaining) {
                g_lastRemaining = remaining;
                g_lastProgress = now;
            } else if (Field<std::uint8_t>(objects.input, kInputPaused) == 0 &&
                       now - g_lastProgress > kStallSeconds) {
                Finish(objects, L"failed: playback stalled");
            }
        }
        break;
    }
    case State::finishing:
    case State::failed:
        if (now >= g_finishAt) Quit(objects);
        break;
    case State::done:
        break;
    }
}

void OnTickEnd(const void* camera) noexcept {
    if (!g_enabled) return;
    if (g_state != State::loading && g_state != State::running) return;
    Objects objects{};
    if (!ResolveObjects(objects)) return;

    if (g_state == State::loading) {
        const bool started = g_options.mode == Mode::record
                                 ? Field<std::uint8_t>(objects.input, kInputRecording) != 0
                                 : Field<std::uint8_t>(objects.input, kInputPlaying) != 0;
        if (!started) return;
        // The load has finished: saves the game makes from now on go to the
        // scratch folder (or back to the player's folder).
        if (g_folderChanged) {
            if (g_options.redirectSaves) {
                const std::wstring folder = RedirectFolder(g_originalFolder);
                if (!folder.empty()) {
                    AssignGameString(objects.base + kBaseSaveFolder, folder);
                    log::Write(log::Level::info, L"Session: game saves go to " + folder + L".");
                } else {
                    AssignGameString(objects.base + kBaseSaveFolder, g_originalFolder);
                    g_folderChanged = false;
                }
            } else {
                AssignGameString(objects.base + kBaseSaveFolder, g_originalFolder);
                g_folderChanged = false;
            }
        }
        if (g_pauseChanged) {
            Field<std::uint8_t>(objects.engine, kEnginePauseUnfocused) = g_originalPauseUnfocused;
            g_pauseChanged = false;
        }
        // After a load the game leaves two things to whoever loaded: the
        // screen stays faded out (GameOverHandler's reload fades it in; the
        // menu's load screen does it too), and a menu that had the input
        // keeps it (no player movement; SetMenuActive(false) clears it).
        // Done at the same tick in record and playback.
        const std::uintptr_t gui = Field<std::uintptr_t>(objects.base, kBaseGuiHandler);
        const std::uintptr_t effect = Field<std::uintptr_t>(objects.base, kBaseEffectHandler);
        std::wostringstream state;
        state << std::fixed << std::setprecision(3) << L"Session: at recorder start: hudInputFocus="
              << (gui == 0 ? -1 : Field<std::uint8_t>(gui, kGuiHudInputFocus));
        if (effect != 0) {
            state << L", fade alpha=" << Field<float>(effect, kEffectFadeAlpha)
                  << L" goal=" << Field<float>(effect, kEffectFadeGoal)
                  << L" fading=" << Field<std::uint8_t>(effect, kEffectFading);
        }
        log::Write(log::Level::info, state.str());
        if (gui != 0 && Field<std::uint8_t>(gui, kGuiHudInputFocus) != 0) {
            g_setHudInputFocus(reinterpret_cast<void*>(gui), false);
        }
        // FadeIn(t > 0) only sets the goal and speed; after these loads the
        // current alpha (+0x188) can hold garbage (seen: 4.6e28), so a timed
        // fade never clears. FadeIn(0) sets the alpha to 0 at once.
        if (effect != 0) g_fadeIn(reinterpret_cast<void*>(effect), 0.0F);
        census::Mark();
        g_runningSince = Now();
        g_lastProgress = g_runningSince;
        g_lastRemaining = Field<std::size_t>(objects.input, kInputRemaining);
        if (g_options.mode == Mode::playback) {
            log::Write(log::Level::info,
                       L"Session: playback of " +
                           std::to_wstring(Field<std::int32_t>(objects.input, kInputTotal)) +
                           L" ticks started.");
        } else {
            log::Write(log::Level::info, L"Session: recording started (F9 marker, F11 stop).");
        }
        SetState(State::running);
    }

    TrackSample sample{};
    sample.tick = g_tick;
    sample.markers = g_markers;
    struct {
        float position[3];
    } position{};
    float angles[2]{};
    if (camera != nullptr &&
        SafeCopy(&position, static_cast<const std::uint8_t*>(camera) + 0x10, sizeof(position)) &&
        SafeCopy(angles, static_cast<const std::uint8_t*>(camera) + 0x44, sizeof(angles))) {
        std::memcpy(sample.position, position.position, sizeof(sample.position));
        sample.pitch = angles[0];
        sample.yaw = angles[1];
    } else {
        ++g_cameraMisses;
    }
    if (g_track.size() < g_track.capacity()) g_track.push_back(sample);
    g_watchTick.store(g_tick, std::memory_order_relaxed);
    if (g_options.mode == Mode::playback) g_comparison.Add(sample);
    ++g_tick;
}

void StartStallProbe(const unsigned int thresholdMs, const std::uint32_t renderThreadId) noexcept {
    if (thresholdMs == 0) return;
    g_stallThresholdMs = thresholdMs;
    g_stallRenderThread = renderThreadId;
    const HANDLE thread = CreateThread(nullptr, 0, &StallMain, nullptr, 0, nullptr);
    if (thread != nullptr) CloseHandle(thread);
    log::Write(log::Level::info, L"Stall probe on: stacks after " +
                                     std::to_wstring(thresholdMs) + L" ms without a frame");
}

void NoteFrame() noexcept {
    if (g_stallMainThread.load(std::memory_order_relaxed) == 0) {
        g_stallMainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    }
    g_stallFrames.fetch_add(1, std::memory_order_relaxed);
}

void NoteMessage(const int message, const bool begin) noexcept {
    if (g_slowThresholdMs == 0) return;
    if (begin) {
        g_slowMessageStart.store(Now(), std::memory_order_relaxed);
        g_slowMessageSerial.fetch_add(1, std::memory_order_release);
        g_slowMessage.store(message, std::memory_order_release);
    } else {
        g_slowMessage.store(-1, std::memory_order_release);
    }
}

void StartSlowMessageProbe(const unsigned int thresholdMs) noexcept {
    if (thresholdMs == 0) return;
    g_slowThresholdMs = thresholdMs;
    const HANDLE thread = CreateThread(nullptr, 0, &SlowMessageMain, nullptr, 0, nullptr);
    if (thread != nullptr) CloseHandle(thread);
    log::Write(log::Level::info, L"Slow-message probe on: main stack when an updater message "
                                 L"runs over " + std::to_wstring(thresholdMs) + L" ms");
}

} // namespace soma::session
