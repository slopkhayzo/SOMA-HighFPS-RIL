#include "config.h"

#include <Windows.h>

#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string_view>

namespace soma::config {
namespace {

constexpr wchar_t kMissingValue[] = L"{2837B6A0-2E52-45E6-9B86-MISSING}";

std::wstring TrimAndLower(std::wstring value) {
    const auto isNotSpace = [](const wchar_t ch) { return std::iswspace(ch) == 0; };
    const auto first = std::find_if(value.begin(), value.end(), isNotSpace);
    const auto last = std::find_if(value.rbegin(), value.rend(), isNotSpace).base();
    if (first >= last) {
        return {};
    }
    std::wstring normalized(first, last);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](const wchar_t ch) {
                       return static_cast<wchar_t>(std::towlower(ch));
                   });
    return normalized;
}

bool ReadValue(const std::wstring& path, const wchar_t* section,
               const wchar_t* key, std::wstring& value) {
    wchar_t buffer[128]{};
    const DWORD copied = GetPrivateProfileStringW(
        section, key, kMissingValue, buffer, static_cast<DWORD>(std::size(buffer)),
        path.c_str());
    if (copied == 0 || std::wstring_view(buffer) == kMissingValue) {
        return false;
    }
    value.assign(buffer, copied);
    return true;
}

// Paths and schedules: longer than the other values, case kept.
bool ReadText(const std::wstring& path, const wchar_t* section, const wchar_t* key,
              std::wstring& value) {
    wchar_t buffer[1024]{};
    const DWORD copied = GetPrivateProfileStringW(
        section, key, kMissingValue, buffer, static_cast<DWORD>(std::size(buffer)),
        path.c_str());
    if (copied == 0 || std::wstring_view(buffer) == kMissingValue) {
        return false;
    }
    std::wstring text(buffer, copied);
    const auto isNotSpace = [](const wchar_t ch) { return std::iswspace(ch) == 0; };
    const auto first = std::find_if(text.begin(), text.end(), isNotSpace);
    const auto last = std::find_if(text.rbegin(), text.rend(), isNotSpace).base();
    value = first >= last ? std::wstring{} : std::wstring(first, last);
    return true;
}

bool ParseBool(const std::wstring& raw, bool& value) {
    const std::wstring normalized = TrimAndLower(raw);
    if (normalized == L"1" || normalized == L"true" || normalized == L"yes" ||
        normalized == L"on") {
        value = true;
        return true;
    }
    if (normalized == L"0" || normalized == L"false" || normalized == L"no" ||
        normalized == L"off") {
        value = false;
        return true;
    }
    return false;
}

bool ReadBool(const std::wstring& path, const wchar_t* section,
              const wchar_t* key, const bool defaultValue, bool& value,
              std::wstring& error) {
    std::wstring raw;
    if (!ReadValue(path, section, key, raw)) {
        value = defaultValue;
        return true;
    }
    if (ParseBool(raw, value)) {
        return true;
    }
    error = L"Invalid boolean value for [" + std::wstring(section) + L"] " + key +
            L": " + raw;
    return false;
}

bool ReadBoundedUnsigned(const std::wstring& path, const wchar_t* section,
                         const wchar_t* key, const unsigned int defaultValue,
                         const unsigned int minimum, const unsigned int maximum,
                         unsigned int& value, std::wstring& error) {
    std::wstring raw;
    if (!ReadValue(path, section, key, raw)) {
        value = defaultValue;
        return true;
    }
    const std::wstring normalized = TrimAndLower(raw);
    if (normalized.empty() || normalized.front() == L'-') {
        error = L"Invalid unsigned value for [" + std::wstring(section) + L"] " +
                key + L": " + raw;
        return false;
    }

    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(normalized.c_str(), &end, 10);
    if (errno == ERANGE || end == normalized.c_str() || *end != L'\0' ||
        parsed < minimum || parsed > maximum) {
        error = L"Out-of-range value for [" + std::wstring(section) + L"] " + key +
                L" (expected " + std::to_wstring(minimum) + L".." +
                std::to_wstring(maximum) + L"): " + raw;
        return false;
    }
    value = static_cast<unsigned int>(parsed);
    return true;
}

} // namespace

LoadResult Load(const std::wstring& path) {
    LoadResult result{};
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        result.error = L"Configuration file not found: " + path;
        return result;
    }

    auto& settings = result.settings;
    auto& f = settings.features;
    if (!ReadBool(path, L"General", L"Enabled", true, settings.enabled, result.error) ||
        !ReadBool(path, L"General", L"Diagnostics", true, settings.diagnostics,
                  result.error) ||
        !ReadBool(path, L"Logging", L"HealthReports", true,
                  settings.healthReports, result.error) ||
        !ReadBoundedUnsigned(path, L"Logging", L"ReportIntervalSeconds", 5, 1, 60,
                             settings.reportIntervalSeconds, result.error) ||
        !ReadBool(path, L"Logging", L"DetailedReports", false,
                  settings.detailedReports, result.error) ||
        !ReadBool(path, L"Features", L"RenderUnlock", false, f.renderUnlock,
                  result.error) ||
        !ReadBool(path, L"Features", L"PresentationLimiter", false,
                  f.presentationLimiter, result.error) ||
        !ReadBool(path, L"Features", L"CameraInterpolation", false,
                  f.cameraInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"HandsRootInterpolation", false,
                  f.handsRootInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"HandsPoseInterpolation", false,
                  f.handsPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"ToolInterpolation", false,
                  f.toolInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"WorldRootInterpolation", false,
                  f.worldRootInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"WorldPoseInterpolation", false,
                  f.worldPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"AgentRootInterpolation", false,
                  f.agentRootInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"AgentPoseInterpolation", false,
                  f.agentPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"RagdollPoseInterpolation", false,
                  f.ragdollPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"ParticleInterpolation", false,
                  f.particleInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"ImageTrailTiming", false,
                  f.imageTrailTiming, result.error) ||
        !ReadBool(path, L"Features", L"MouseOverlay", false, f.mouseOverlay,
                  result.error) ||
        !ReadBool(path, L"Features", L"GuiMouseOverlay", false, f.guiMouseOverlay,
                  result.error) ||
        !ReadBoundedUnsigned(path, L"Timing", L"TargetFPS", 0, 0, 1000,
                             settings.targetFps, result.error)) {
        return result;
    }

    session::Options& sessionOptions = settings.session;
    std::wstring mode;
    if (ReadValue(path, L"Session", L"Mode", mode)) {
        mode = TrimAndLower(mode);
        if (mode == L"off" || mode.empty()) {
            sessionOptions.mode = session::Mode::off;
        } else if (mode == L"record") {
            sessionOptions.mode = session::Mode::record;
        } else if (mode == L"playback") {
            sessionOptions.mode = session::Mode::playback;
        } else {
            result.error = L"Invalid value for [Session] Mode: " + mode;
            return result;
        }
    }
    (void)ReadText(path, L"Session", L"Base", sessionOptions.base);
    (void)ReadText(path, L"Session", L"OutputTrack", sessionOptions.outputTrack);
    (void)ReadText(path, L"Session", L"AutoInput", sessionOptions.autoInput);
    (void)ReadText(path, L"Session", L"CaptureDir", sessionOptions.captureDir);
    (void)ReadText(path, L"Probe", L"FrameTraceFile", settings.frameTraceFile);
    (void)ReadText(path, L"Probe", L"CensusExclude", settings.censusExclude);
    (void)ReadText(path, L"Probe", L"CensusDir", settings.session.censusDir);
    (void)ReadText(path, L"Probe", L"DataWatch", settings.dataWatch);
    (void)ReadText(path, L"Probe", L"TimeFunctions", settings.timeFunctions);
    if (!ReadBoundedUnsigned(path, L"Probe", L"StallStacksMs", 0, 0, 60000,
                             settings.stallStacksMs, result.error) ||
        !ReadBoundedUnsigned(path, L"Probe", L"SlowMessageMs", 0, 0, 60000,
                             settings.slowMessageMs, result.error)) {
        return result;
    }
    if (!ReadBool(path, L"Features", L"PhysicsFreezeFix", true, settings.physicsFreezeFix,
                  result.error) ||
        !ReadBool(path, L"Probe", L"Census", false, settings.census, result.error) ||
        !ReadBool(path, L"RenderThread", L"Enabled", false, settings.renderThread,
                  result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"MainSpinMicroseconds", 50, 0, 20000,
                             settings.renderThreadMainSpin, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"RenderSpinMicroseconds", 50, 0, 20000,
                             settings.renderThreadRenderSpin, result.error) ||
        !ReadBool(path, L"RenderThread", L"Jobs", true, settings.renderThreadJobs,
                  result.error) ||
        !ReadBool(path, L"RenderThread", L"CameraCopies", false,
                  settings.renderThreadCameraCopies, result.error) ||
        !ReadBool(path, L"RenderThread", L"CameraCopiesVerify", false,
                  settings.renderThreadCameraCopiesVerify, result.error) ||
        !ReadBool(path, L"RenderThread", L"Overlap", false, settings.renderThreadOverlap,
                  result.error) ||
        !ReadBool(path, L"RenderThread", L"OverlapCulling", false,
                  settings.renderThreadOverlapCulling, result.error) ||
        !ReadBool(path, L"RenderThread", L"LifetimeGuard", true,
                  settings.renderThreadLifetimeGuard, result.error) ||
        !ReadBool(path, L"RenderThread", L"PostRenderOnMain", true,
                  settings.renderThreadPostRenderOnMain, result.error) ||
        !ReadBool(path, L"RenderThread", L"SkipRenderScripts", true,
                  settings.renderThreadSkipRenderScripts, result.error) ||
        !ReadBool(path, L"RenderThread", L"VisibilityPatch", false,
                  settings.renderThreadVisibilityPatch, result.error) ||
        !ReadBool(path, L"RenderThread", L"PaletteCopies", false,
                  settings.renderThreadPaletteCopies, result.error) ||
        !ReadBool(path, L"RenderThread", L"PaletteCopiesVerify", false,
                  settings.renderThreadPaletteCopiesVerify, result.error)) {
        return result;
    }
    if (!ReadBoundedUnsigned(path, L"Session", L"StartDelaySeconds", 5, 0, 600,
                             sessionOptions.startDelaySeconds, result.error) ||
        !ReadBoundedUnsigned(path, L"Session", L"ExitDelaySeconds", 3, 0, 600,
                             sessionOptions.exitDelaySeconds, result.error) ||
        !ReadBoundedUnsigned(path, L"Session", L"StartTimeoutSeconds", 180, 10, 3600,
                             sessionOptions.startTimeoutSeconds, result.error) ||
        !ReadBoundedUnsigned(path, L"Session", L"RecordSeconds", 0, 0, 86400,
                             sessionOptions.recordSeconds, result.error) ||
        !ReadBoundedUnsigned(path, L"Session", L"PlayTicks", 0, 0, 100000000,
                             sessionOptions.playTicks, result.error) ||
        !ReadBoundedUnsigned(path, L"Session", L"CaptureSeconds", 0, 0, 3600,
                             sessionOptions.captureSeconds, result.error) ||
        !ReadBool(path, L"Session", L"RedirectSaves", true, sessionOptions.redirectSaves,
                  result.error) ||
        !ReadBool(path, L"Session", L"QuitAfterRecord", true, sessionOptions.quitAfterRecord,
                  result.error) ||
        !ReadBool(path, L"Session", L"StartInGame", false, sessionOptions.startInGame,
                  result.error)) {
        return result;
    }
    if (sessionOptions.mode != session::Mode::off && sessionOptions.base.empty()) {
        result.error = L"[Session] Mode needs [Session] Base";
        return result;
    }

    result.ok = true;
    return result;
}

bool AnyBehavioralFeatureEnabled(const Features& f) noexcept {
    return f.renderUnlock || f.presentationLimiter || f.cameraInterpolation ||
           f.handsRootInterpolation || f.handsPoseInterpolation ||
           f.toolInterpolation || f.worldRootInterpolation ||
           f.worldPoseInterpolation || f.agentRootInterpolation ||
           f.agentPoseInterpolation ||
           f.ragdollPoseInterpolation ||
           f.particleInterpolation || f.imageTrailTiming || f.mouseOverlay ||
           f.guiMouseOverlay;
}

bool AnySmoothingFeatureEnabled(const Features& f) noexcept {
    Features withoutUnlock = f;
    withoutUnlock.renderUnlock = false;
    return AnyBehavioralFeatureEnabled(withoutUnlock);
}

bool AnyRuntimeWorkEnabled(const Settings& settings) noexcept {
    return AnyBehavioralFeatureEnabled(settings.features);
}

} // namespace soma::config

