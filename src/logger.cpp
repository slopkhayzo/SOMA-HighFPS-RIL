#include "logger.h"

#include <Windows.h>

#include <array>
#include <string>

namespace soma::log {
namespace {

HANDLE g_file = INVALID_HANDLE_VALUE;
SRWLOCK g_lock = SRWLOCK_INIT;
bool g_diagnosticsEnabled = true;

const wchar_t* LevelName(const Level level) noexcept {
    switch (level) {
    case Level::debug:
        return L"DEBUG";
    case Level::info:
        return L"INFO";
    case Level::warning:
        return L"WARN";
    case Level::error:
        return L"ERROR";
    }
    return L"UNKNOWN";
}

std::string ToUtf8(const std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(length), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                              utf8.data(), length, nullptr, nullptr);
    return utf8;
}

} // namespace

bool Initialize(const std::wstring& path) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) {
        ReleaseSRWLockExclusive(&g_lock);
        return true;
    }

    // Each launch starts a fresh log so it cannot grow without bound; the
    // previous session is kept once for troubleshooting.
    std::wstring previous = path;
    const std::size_t extension = previous.rfind(L'.');
    if (extension != std::wstring::npos) {
        previous.insert(extension, L".previous");
        (void)MoveFileExW(path.c_str(), previous.c_str(),
                          MOVEFILE_REPLACE_EXISTING);
    }
    g_file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool opened = g_file != INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&g_lock);
    return opened;
}

void SetDiagnosticsEnabled(const bool enabled) {
    AcquireSRWLockExclusive(&g_lock);
    g_diagnosticsEnabled = enabled;
    ReleaseSRWLockExclusive(&g_lock);
}

void Write(const Level level, const std::wstring_view message) {
    // Formatted outside the lock. Nothing that can block for long runs under
    // it: no flush to disk per line (the OS has the data once WriteFile
    // returns, a crash of the game loses nothing), and debug output only to
    // an attached debugger (OutputDebugString can wait seconds for another
    // program that listens to it).
    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::array<wchar_t, 64> prefix{};
    _snwprintf_s(prefix.data(), prefix.size(), _TRUNCATE,
                 L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] ",
                 time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                 time.wSecond, time.wMilliseconds, LevelName(level));
    std::wstring line(prefix.data());
    line.append(message);
    line.append(L"\r\n");
    const std::string utf8 = ToUtf8(line);

    AcquireSRWLockExclusive(&g_lock);
    if (level == Level::debug && !g_diagnosticsEnabled) {
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    if (g_file != INVALID_HANDLE_VALUE && !utf8.empty()) {
        DWORD written = 0;
        (void)WriteFile(g_file, utf8.data(), static_cast<DWORD>(utf8.size()), &written,
                        nullptr);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (IsDebuggerPresent()) OutputDebugStringW(line.c_str());
}

} // namespace soma::log

