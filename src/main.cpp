/*
 * MixedInputFix - RED4ext plugin (temporary 2.51 build without writer hook)
 */

#include <RED4ext/RED4ext.hpp>
#include <RED4ext/Api/v1/EMainReason.hpp>
#include <RED4ext/Api/v1/PluginHandle.hpp>
#include <RED4ext/Api/v1/PluginInfo.hpp>
#include <RED4ext/Api/v1/Runtime.hpp>
#include <RED4ext/Api/v1/Sdk.hpp>
#include <RED4ext/Api/v1/Version.hpp>
#include <RED4ext/Api/ApiVersion.hpp>
#include <RED4ext/Relocation.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <Windows.h>
#include <winver.h>

namespace
{
// ---------------------------------------------------------------------------
// Version (single source for Query() and the startup banner)
// ---------------------------------------------------------------------------
constexpr std::uint8_t VerMajor = 1;
constexpr std::uint16_t VerMinor = 1;
constexpr std::uint32_t VerPatch = 0;
constexpr const char* VersionStr = "1.1.0-2.51";

// ---------------------------------------------------------------------------
// Game binding: address-library hashes and struct offsets.
// ---------------------------------------------------------------------------
constexpr std::uint32_t InkSystemInstance_Hash = 2635337807u;    // &InkSystem*
constexpr std::uint32_t HintRefresh_Hash = 4042789608u;          // 2.31: 0x1404a3090
constexpr std::uint32_t ProcessInputEvents_Hash = 673454961u;    // 2.31: 0x14039bb18
constexpr std::uint32_t DeviceWriter_Hash = 3719303744u;         // missing in 2.51
constexpr std::uint32_t LastUsedKBMThunk_Hash = 1037639234u;     // 2.31: 0x1404d70e8
constexpr std::uint32_t LastUsedPadThunk_Hash = 1291656829u;     // 2.31: 0x14188e878
constexpr std::uint32_t LastUsedPS5PadThunk_Hash = 2647269205u;  // 2.31: 0x141cad8d0

struct GameBinding
{
    RED4ext::v1::FileVer version;   // game executable file version
    const char* label;              // patch name, for logs
    std::size_t hintManager;        // InkSystem -> manager ptr
    std::size_t hintDevice;         // manager -> input::EInputDevice
    std::size_t deviceProvider;     // InkSystem -> device state provider
    std::size_t vtblGetDeviceValue; // provider vfunc: current EInputDevice
};

const GameBinding kBindings[] = {
    {RED4EXT_V1_RUNTIME_VERSION_2_31, "2.31", 0x210, 0x1E0, 0x300, 0x218},
    {RED4EXT_V1_RUNTIME_VERSION_2_50, "2.5", 0x210, 0x1F8, 0x300, 0x228},
    {{3, 0, 88, 65183}, "2.51", 0x210, 0x1F8, 0x300, 0x228},
};
constexpr std::size_t BindingCount = sizeof(kBindings) / sizeof(kBindings[0]);

const GameBinding* g_binding = nullptr;
bool g_bindingExact = false;
std::size_t g_offHintManager = 0;
std::size_t g_offHintDevice = 0;
std::size_t g_offDeviceProvider = 0;
std::size_t g_vtblGetDeviceValue = 0;

constexpr std::uint32_t EInputDevice_KBD_MOUSE = 1;
constexpr std::uint32_t EInputDevice_PROSPERO = 9;
constexpr std::uint32_t EInputDevice_Max = 9;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
using HintRefresh_t = void (*)(void* aController);
using ProcessInputEvents_t = void (*)(void* aInkSystem, std::uint64_t aArg2, void* aBuffer);
using DeviceWriter_t = void (*)(void* aInkSystem);
using NativeHandler_t = void (*)(void* aContext, void* aFrame, void* aRet, std::int64_t aRtti);

HintRefresh_t g_refreshOriginal = nullptr;
void* g_refreshTarget = nullptr;

ProcessInputEvents_t g_pieOriginal = nullptr;
void* g_pieTarget = nullptr;

DeviceWriter_t g_writerOriginal = nullptr;
void* g_writerTarget = nullptr;

NativeHandler_t g_lastKBMOriginal = nullptr;
void* g_lastKBMTarget = nullptr;

NativeHandler_t g_lastPadOriginal = nullptr;
void* g_lastPadTarget = nullptr;

NativeHandler_t g_lastPS5PadOriginal = nullptr;
void* g_lastPS5PadTarget = nullptr;

void** g_inkSystemPtr = nullptr;

RED4ext::v1::PluginHandle g_handle = nullptr;
const RED4ext::v1::Sdk* g_sdk = nullptr;

std::atomic<std::uint32_t> g_lastPadDevice{0};
std::atomic<bool> g_padAnnounced{false};
std::atomic<std::uint32_t> g_writerLastVal{0xFFFFFFFFu};
std::atomic<std::uint64_t> g_writerTransitions{0};
std::atomic<std::uint64_t> g_suppressed{0};
std::atomic<std::uint64_t> g_restores{0};
std::atomic<std::uint64_t> g_kbmOverrides{0};
std::atomic<std::uint64_t> g_padOverrides{0};
std::atomic<std::uint64_t> g_ps5PadOverrides{0};
std::atomic<DWORD> g_writerThread{0};

enum class BindingCheck
{
    Trusted,
    Sampling,
    Failed,
};
std::atomic<BindingCheck> g_bindingCheck{BindingCheck::Trusted};
std::atomic<int> g_bindingSamples{0};
std::atomic<int> g_bindingInRange{0};
std::atomic<int> g_bindingMatches{0};
constexpr int BindingSamplesNeeded = 10;

// ---------------------------------------------------------------------------
// Config: MixedInputFix.ini next to the DLL (missing file = defaults)
// ---------------------------------------------------------------------------
enum class StickyMode : std::uint8_t
{
    Inhibited = 0,
    Controller = 1,
    KBM = 2,
};

const char* ModeName(StickyMode aMode)
{
    constexpr const char* names[] = {"inhibited", "controller", "kbm"};
    return names[static_cast<std::uint8_t>(aMode)];
}

bool g_cfgEnabled = true;
StickyMode g_cfgMode = StickyMode::Controller;
bool g_cfgVerbose = false;

bool ParseBool(const char* aValue, bool aDefault)
{
    if (_stricmp(aValue, "true") == 0 || strcmp(aValue, "1") == 0 || _stricmp(aValue, "yes") == 0 ||
        _stricmp(aValue, "on") == 0)
    {
        return true;
    }
    if (_stricmp(aValue, "false") == 0 || strcmp(aValue, "0") == 0 || _stricmp(aValue, "no") == 0 ||
        _stricmp(aValue, "off") == 0)
    {
        return false;
    }
    return aDefault;
}

void LoadConfig(const wchar_t* aDir)
{
    wchar_t path[MAX_PATH]{};
    swprintf_s(path, L"%sMixedInputFix.ini", aDir);
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"r") != 0 || !file)
    {
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), file))
    {
        char key[64]{};
        char value[64]{};
        if (sscanf_s(line, " %63[A-Za-z_] = %63[A-Za-z0-9]", key, static_cast<unsigned>(sizeof(key)), value,
                     static_cast<unsigned>(sizeof(value))) != 2)
        {
            continue;
        }
        if (_stricmp(key, "enabled") == 0)
        {
            g_cfgEnabled = ParseBool(value, g_cfgEnabled);
        }
        else if (_stricmp(key, "mode") == 0)
        {
            if (_stricmp(value, "kbm") == 0 || _stricmp(value, "keyboard") == 0)
            {
                g_cfgMode = StickyMode::KBM;
            }
            else if (_stricmp(value, "controller") == 0 || _stricmp(value, "gamepad") == 0 ||
                     _stricmp(value, "pad") == 0)
            {
                g_cfgMode = StickyMode::Controller;
            }
            else if (_stricmp(value, "inhibited") == 0)
            {
                g_cfgMode = StickyMode::Inhibited;
            }
        }
        else if (_stricmp(key, "verbose") == 0)
        {
            g_cfgVerbose = ParseBool(value, g_cfgVerbose);
        }
    }
    fclose(file);
}

// ---------------------------------------------------------------------------
// Game build detection
// ---------------------------------------------------------------------------
bool GetGameFileVersion(RED4ext::v1::FileVer& aOut)
{
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(GetModuleHandleW(nullptr), path, MAX_PATH))
    {
        return false;
    }

    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
    unsigned char buffer[8192];
    if (size == 0 || size > sizeof(buffer) || !GetFileVersionInfoW(path, 0, size, buffer))
    {
        return false;
    }

    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buffer, L"\\", reinterpret_cast<void**>(&info), &len) || !info ||
        len < sizeof(VS_FIXEDFILEINFO) || info->dwSignature != 0xFEEF04BDu)
    {
        return false;
    }

    aOut.major = static_cast<std::uint16_t>(HIWORD(info->dwFileVersionMS));
    aOut.minor = static_cast<std::uint16_t>(LOWORD(info->dwFileVersionMS));
    aOut.build = static_cast<std::uint16_t>(HIWORD(info->dwFileVersionLS));
    aOut.revision = static_cast<std::uint16_t>(LOWORD(info->dwFileVersionLS));
    return true;
}

// ---------------------------------------------------------------------------
// Guarded memory access
// ---------------------------------------------------------------------------
bool SafeReadPtr(const void* aAddr, void** aOut)
{
    __try
    {
        *aOut = *static_cast<void* const*>(aAddr);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeReadU32(const void* aAddr, std::uint32_t* aOut)
{
    __try
    {
        *aOut = *static_cast<const std::uint32_t*>(aAddr);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool SafeWriteU32(void* aAddr, std::uint32_t aVal)
{
    __try
    {
        *static_cast<std::uint32_t*>(aAddr) = aVal;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool PlausibleAddress(const void* aPtr)
{
    const auto value = reinterpret_cast<std::uintptr_t>(aPtr);
    return value >= 0x10000 && value < 0x7FFFFFFFFFFFull;
}

bool PlausiblePointer(const void* aPtr)
{
    return PlausibleAddress(aPtr) && (reinterpret_cast<std::uintptr_t>(aPtr) & 7) == 0;
}

constexpr std::uint64_t LogHead = 20;
constexpr std::uint64_t LogEvery = 1000;

bool ShouldLog(std::uint64_t aCount)
{
    return aCount <= LogHead || aCount % LogEvery == 0;
}

void NotePadDevice(std::uint32_t aDevice)
{
    g_lastPadDevice.store(aDevice);
    if (!g_padAnnounced.exchange(true))
    {
        g_sdk->logger->InfoF(g_handle, "gamepad detected (device %u)", aDevice);
    }
}

// ---------------------------------------------------------------------------
// Runtime mode
// ---------------------------------------------------------------------------
constexpr std::uint8_t ModeEngagedBit = 0x80;
std::atomic<std::uint8_t> g_modeState{0};

struct ModeState
{
    StickyMode mode;
    bool engaged;
};

ModeState LoadMode()
{
    const auto state = g_modeState.load(std::memory_order_relaxed);
    return {static_cast<StickyMode>(state & ~ModeEngagedBit), (state & ModeEngagedBit) != 0};
}

void SetMode(StickyMode aMode, const char* aSource)
{
    const auto prev = LoadMode().mode;
    if (prev == aMode)
    {
        return;
    }
    g_modeState.store(static_cast<std::uint8_t>(aMode));
    g_sdk->logger->InfoF(g_handle, "mode %s -> %s (%s)", ModeName(prev), ModeName(aMode), aSource);
}

bool IsPad(std::uint32_t aDevice)
{
    return aDevice > EInputDevice_KBD_MOUSE && aDevice <= EInputDevice_Max;
}

bool IsPinnedDevice(StickyMode aMode, std::uint32_t aDevice)
{
    return aMode == StickyMode::Controller ? IsPad(aDevice)
                                           : aMode == StickyMode::KBM && aDevice == EInputDevice_KBD_MOUSE;
}

bool IsOpposingDevice(StickyMode aMode, std::uint32_t aDevice)
{
    return aMode == StickyMode::Controller ? aDevice == EInputDevice_KBD_MOUSE
                                           : aMode == StickyMode::KBM && IsPad(aDevice);
}

void EngageMode(StickyMode aMode, std::uint32_t aDevice)
{
    auto expected = static_cast<std::uint8_t>(aMode);
    if (g_modeState.compare_exchange_strong(expected, static_cast<std::uint8_t>(expected | ModeEngagedBit)))
    {
        g_sdk->logger->InfoF(g_handle, "%s mode engaged: UI device locked to %s (device %u)", ModeName(aMode),
                             aMode == StickyMode::Controller ? "gamepad" : "keyboard/mouse", aDevice);
    }
}

// ---------------------------------------------------------------------------
// Opt-in diagnostic: hardware watchpoint to find the field's writer.
// ---------------------------------------------------------------------------
bool g_diagEnabled = false;
std::uintptr_t g_ownBase = 0;
std::uintptr_t g_ownEnd = 0;
std::uintptr_t g_exeBase = 0;

struct WriterHit
{
    std::atomic<std::uintptr_t> rip{0};
    std::atomic<std::uint64_t> count{0};
    std::atomic<bool> logged{false};
};
constexpr int MaxWriterHits = 16;
WriterHit g_writerHits[MaxWriterHits];
std::atomic<std::uint64_t> g_watchEvents{0};
std::atomic<std::uintptr_t> g_watchAddr{0};
constexpr std::uint64_t WatchEventCap = 400;

LONG CALLBACK WatchpointVeh(PEXCEPTION_POINTERS aInfo)
{
    if (aInfo->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    auto* ctx = aInfo->ContextRecord;
    if (!(ctx->Dr6 & 0x1))
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    ctx->Dr6 &= ~std::uint64_t{0x1};

    const auto rip = reinterpret_cast<std::uintptr_t>(aInfo->ExceptionRecord->ExceptionAddress);
    const bool ours = rip >= g_ownBase && rip < g_ownEnd;

    if (!ours)
    {
        for (int i = 0; i < MaxWriterHits; ++i)
        {
            std::uintptr_t expected = 0;
            if (g_writerHits[i].rip.compare_exchange_strong(expected, rip) || expected == rip)
            {
                ++g_writerHits[i].count;
                break;
            }
        }
    }

    if (++g_watchEvents >= WatchEventCap)
    {
        ctx->Dr7 &= ~std::uint64_t{0xF0003};
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

void ArmWatchpointOnCurrentThread()
{
    thread_local bool armed = false;
    if (armed || g_watchEvents.load() >= WatchEventCap)
    {
        return;
    }
    const auto addr = g_watchAddr.load();
    if (!addr)
    {
        return;
    }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(GetCurrentThread(), &ctx))
    {
        ctx.Dr0 = addr;
        ctx.Dr7 = (ctx.Dr7 & ~std::uint64_t{0xF0003})
                  | 0x1
                  | (std::uint64_t{0b01} << 16)
                  | (std::uint64_t{0b11} << 18);
        if (SetThreadContext(GetCurrentThread(), &ctx))
        {
            armed = true;
        }
    }
}

void ReportWriterHits()
{
    for (auto& hit : g_writerHits)
    {
        const auto rip = hit.rip.load();
        if (rip && !hit.logged.exchange(true))
        {
            g_sdk->logger->InfoF(g_handle,
                                 "[diag] field written from RIP %p (exe+0x%llx, next-insn after write), hits so far=%llu",
                                 reinterpret_cast<void*>(rip),
                                 static_cast<unsigned long long>(rip - g_exeBase),
                                 static_cast<unsigned long long>(hit.count.load()));
        }
    }
}

// ---------------------------------------------------------------------------
// Fallback binding validation
// ---------------------------------------------------------------------------
std::uint32_t* HintDeviceField();

void SampleBinding(std::uint32_t aGetterValue)
{
    bool inRange = aGetterValue <= EInputDevice_Max;
    bool match = false;

    auto* field = HintDeviceField();
    std::uint32_t device = 0;
    if (field && SafeReadU32(field, &device))
    {
        inRange = inRange && device <= EInputDevice_Max;
        match = device == aGetterValue;
    }
    else
    {
        inRange = false;
    }

    if (inRange)
    {
        ++g_bindingInRange;
    }
    if (match)
    {
        ++g_bindingMatches;
    }

    if (++g_bindingSamples != BindingSamplesNeeded)
    {
        return;
    }

    const auto inRangeTotal = g_bindingInRange.load();
    const auto matchTotal = g_bindingMatches.load();
    const bool ok = inRangeTotal == BindingSamplesNeeded && matchTotal > 0;
    g_bindingCheck.store(ok ? BindingCheck::Trusted : BindingCheck::Failed);

    if (ok)
    {
        g_sdk->logger->InfoF(g_handle, "fallback offsets verified over %d samples - fix engaged",
                             BindingSamplesNeeded);
    }
    else
    {
        g_sdk->logger->WarnF(g_handle,
                             "fallback offsets FAILED verification (%d/%d samples in range, %d matches) - the fix "
                             "stays DISABLED for safety (game runs vanilla). Check for a MixedInputFix update "
                             "built for this game version.",
                             inRangeTotal, BindingSamplesNeeded, matchTotal);
    }
}

// ---------------------------------------------------------------------------
// Layer 1: writer suppression
// ---------------------------------------------------------------------------
void DeviceWriter_Detour(void* aInkSystem)
{
    g_writerThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const auto check = g_bindingCheck.load(std::memory_order_relaxed);
    if (check == BindingCheck::Failed)
    {
        g_writerOriginal(aInkSystem);
        return;
    }
    const bool unverified = check != BindingCheck::Trusted;

    void* provider = nullptr;
    if (!SafeReadPtr(static_cast<std::uint8_t*>(aInkSystem) + g_offDeviceProvider, &provider) || !provider ||
        (unverified && !PlausiblePointer(provider)))
    {
        g_writerOriginal(aInkSystem);
        return;
    }

    void* vtbl = nullptr;
    void* getter = nullptr;
    if (!SafeReadPtr(provider, &vtbl) || !vtbl || (unverified && !PlausiblePointer(vtbl)) ||
        !SafeReadPtr(static_cast<std::uint8_t*>(vtbl) + g_vtblGetDeviceValue, &getter) || !getter ||
        (unverified && !PlausibleAddress(getter)))
    {
        g_writerOriginal(aInkSystem);
        return;
    }

    const auto newVal = reinterpret_cast<std::uint32_t (*)(void*)>(getter)(provider);

    if (unverified)
    {
        g_writerOriginal(aInkSystem);
        SampleBinding(newVal);
        return;
    }

    if (g_cfgVerbose)
    {
        const auto prev = g_writerLastVal.exchange(newVal);
        if (prev != newVal)
        {
            const auto t = ++g_writerTransitions;
            if (ShouldLog(t))
            {
                g_sdk->logger->InfoF(g_handle, "[writer] device %u -> %u (count=%llu)", prev, newVal,
                                     static_cast<unsigned long long>(t));
            }
        }
    }

    if (IsPad(newVal))
    {
        NotePadDevice(newVal);
    }

    const auto state = LoadMode();
    if (!state.engaged)
    {
        if (IsPinnedDevice(state.mode, newVal))
        {
            EngageMode(state.mode, newVal);
        }
    }
    else if (IsOpposingDevice(state.mode, newVal))
    {
        const auto n = ++g_suppressed;
        if (g_cfgVerbose && ShouldLog(n))
        {
            g_sdk->logger->InfoF(g_handle, "[writer] suppressed switch to %s (count=%llu)",
                                 IsPad(newVal) ? "gamepad" : "KBM", static_cast<unsigned long long>(n));
        }
        return;
    }

    g_writerOriginal(aInkSystem);
}

// ---------------------------------------------------------------------------
// Layer 2: script-side stickiness
// ---------------------------------------------------------------------------
void ForceBoolResult(void* aRet, std::uint8_t aDesired, std::atomic<std::uint64_t>& aCounter, const char* aName)
{
    *static_cast<std::uint8_t*>(aRet) = aDesired;
    const auto n = ++aCounter;
    if (g_cfgVerbose && ShouldLog(n))
    {
        g_sdk->logger->InfoF(g_handle, "[script] %s forced to %u (count=%llu)", aName, aDesired,
                             static_cast<unsigned long long>(n));
    }
}

bool ScriptDesired(std::uint8_t& aKBM, std::uint8_t& aPad, std::uint8_t& aPS5)
{
    const auto state = LoadMode();
    if (!state.engaged)
    {
        return false;
    }
    const bool kbm = state.mode == StickyMode::KBM;
    aKBM = kbm ? 1 : 0;
    aPad = kbm ? 0 : 1;
    aPS5 = !kbm && g_lastPadDevice.load() == EInputDevice_PROSPERO ? 1 : 0;
    return true;
}

void LastUsedKBM_Detour(void* aContext, void* aFrame, void* aRet, std::int64_t aRtti)
{
    g_lastKBMOriginal(aContext, aFrame, aRet, aRtti);

    std::uint8_t kbm, pad, ps5;
    if (aRet && ScriptDesired(kbm, pad, ps5) && *static_cast<std::uint8_t*>(aRet) != kbm)
    {
        ForceBoolResult(aRet, kbm, g_kbmOverrides, "PlayerLastUsedKBM");
    }
}

void LastUsedPad_Detour(void* aContext, void* aFrame, void* aRet, std::int64_t aRtti)
{
    g_lastPadOriginal(aContext, aFrame, aRet, aRtti);

    std::uint8_t kbm, pad, ps5;
    if (aRet && ScriptDesired(kbm, pad, ps5) && *static_cast<std::uint8_t*>(aRet) != pad)
    {
        ForceBoolResult(aRet, pad, g_padOverrides, "PlayerLastUsedPad");
    }
}

void LastUsedPS5Pad_Detour(void* aContext, void* aFrame, void* aRet, std::int64_t aRtti)
{
    g_lastPS5PadOriginal(aContext, aFrame, aRet, aRtti);

    std::uint8_t kbm, pad, ps5;
    if (aRet && ScriptDesired(kbm, pad, ps5) && *static_cast<std::uint8_t*>(aRet) != ps5)
    {
        ForceBoolResult(aRet, ps5, g_ps5PadOverrides, "PlayerLastUsedPS5Pad");
    }
}

// ---------------------------------------------------------------------------
// Layer 3: fallback latch (watchdog)
// ---------------------------------------------------------------------------
std::uint32_t* HintDeviceField()
{
    if (!g_inkSystemPtr)
    {
        return nullptr;
    }
    void* inkSystem = nullptr;
    if (!SafeReadPtr(g_inkSystemPtr, &inkSystem) || !inkSystem)
    {
        return nullptr;
    }
    void* manager = nullptr;
    if (!SafeReadPtr(reinterpret_cast<const std::uint8_t*>(inkSystem) + g_offHintManager, &manager) || !manager ||
        !PlausiblePointer(manager))
    {
        return nullptr;
    }
    return reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::uint8_t*>(manager) + g_offHintDevice);
}

void LatchDevice(const char* aWhere)
{
    if (g_bindingCheck.load(std::memory_order_relaxed) != BindingCheck::Trusted)
    {
        return;
    }

    auto* field = HintDeviceField();
    if (!field)
    {
        return;
    }

    if (g_diagEnabled)
    {
        g_watchAddr.store(reinterpret_cast<std::uintptr_t>(field));
        ArmWatchpointOnCurrentThread();
        ReportWriterHits();
    }

    std::uint32_t device = 0;
    if (!SafeReadU32(field, &device) || device > EInputDevice_Max)
    {
        return;
    }

    if (IsPad(device))
    {
        NotePadDevice(device);
    }

    const auto state = LoadMode();
    if (!state.engaged)
    {
        if (IsPinnedDevice(state.mode, device))
        {
            EngageMode(state.mode, device);
        }
        return;
    }
    if (!IsOpposingDevice(state.mode, device))
    {
        return;
    }

    const auto restore = state.mode == StickyMode::Controller ? g_lastPadDevice.load() : EInputDevice_KBD_MOUSE;
    if (SafeWriteU32(field, restore))
    {
        const auto n = ++g_restores;
        if (ShouldLog(n))
        {
            g_sdk->logger->WarnF(g_handle, "[fallback:%s] restored device %u over %u (count=%llu)", aWhere, restore,
                                 device, static_cast<unsigned long long>(n));
        }
    }
}

void HintRefresh_Detour(void* aController)
{
    LatchDevice("refresh");
    g_refreshOriginal(aController);
}

void ProcessInputEvents_Detour(void* aInkSystem, std::uint64_t aArg2, void* aBuffer)
{
    g_pieOriginal(aInkSystem, aArg2, aBuffer);
    LatchDevice("frame");

    const auto state = LoadMode();
    if (g_writerTarget && !state.engaged && state.mode != StickyMode::Inhibited &&
        g_bindingCheck.load(std::memory_order_relaxed) == BindingCheck::Trusted &&
        GetCurrentThreadId() == g_writerThread.load(std::memory_order_relaxed))
    {
        void* inkSystem = nullptr;
        if (SafeReadPtr(g_inkSystemPtr, &inkSystem) && inkSystem)
        {
            DeviceWriter_Detour(inkSystem);
        }
    }
}

// ---------------------------------------------------------------------------
// Script API
// ---------------------------------------------------------------------------
constexpr std::int32_t ScriptModeDisabled = 3;

void Api_SetMode(RED4ext::IScriptable* aContext, RED4ext::CStackFrame* aFrame, bool* aOut, std::int64_t aRtti)
{
    RED4EXT_UNUSED_PARAMETER(aContext);
    RED4EXT_UNUSED_PARAMETER(aRtti);
    std::int32_t mode = 0;
    RED4ext::GetParameter(aFrame, &mode);
    aFrame->code++;

    const bool valid = mode >= static_cast<std::int32_t>(StickyMode::Inhibited) &&
                       mode <= static_cast<std::int32_t>(StickyMode::KBM);
    if (!valid)
    {
        g_sdk->logger->WarnF(g_handle, "script API: SetMode(%d) rejected - not a settable mode", mode);
    }
    const bool ok = g_cfgEnabled && valid;
    if (ok)
    {
        SetMode(static_cast<StickyMode>(mode), "script");
    }
    if (aOut)
    {
        *aOut = ok;
    }
}

void Api_GetMode(RED4ext::IScriptable* aContext, RED4ext::CStackFrame* aFrame, std::int32_t* aOut,
                 std::int64_t aRtti)
{
    RED4EXT_UNUSED_PARAMETER(aContext);
    RED4EXT_UNUSED_PARAMETER(aRtti);
    aFrame->code++;
    if (aOut)
    {
        *aOut = g_cfgEnabled ? static_cast<std::int32_t>(LoadMode().mode) : ScriptModeDisabled;
    }
}

void Api_ResetMode(RED4ext::IScriptable* aContext, RED4ext::CStackFrame* aFrame, bool* aOut, std::int64_t aRtti)
{
    RED4EXT_UNUSED_PARAMETER(aContext);
    RED4EXT_UNUSED_PARAMETER(aRtti);
    aFrame->code++;
    if (g_cfgEnabled)
    {
        SetMode(g_cfgMode, "reset to ini mode");
    }
    if (aOut)
    {
        *aOut = g_cfgEnabled;
    }
}

void RegisterScriptApi()
{
    auto* rtti = RED4ext::CRTTISystem::Get();
    const RED4ext::CBaseFunction::Flags flags = {.isNative = true, .isStatic = true};

    auto* setMode = RED4ext::CGlobalFunction::Create("MixedInputFix_SetMode", "MixedInputFix_SetMode", &Api_SetMode);
    setMode->flags = flags;
    setMode->AddParam("Int32", "mode");
    setMode->SetReturnType("Bool");
    rtti->RegisterFunction(setMode);

    auto* getMode = RED4ext::CGlobalFunction::Create("MixedInputFix_GetMode", "MixedInputFix_GetMode", &Api_GetMode);
    getMode->flags = flags;
    getMode->SetReturnType("Int32");
    rtti->RegisterFunction(getMode);

    auto* resetMode =
        RED4ext::CGlobalFunction::Create("MixedInputFix_ResetMode", "MixedInputFix_ResetMode", &Api_ResetMode);
    resetMode->flags = flags;
    resetMode->SetReturnType("Bool");
    rtti->RegisterFunction(resetMode);
}

// ---------------------------------------------------------------------------
// Plugin entry
// ---------------------------------------------------------------------------
void* AttachHook(std::uint32_t aHash, void* aDetour, void** aOriginalOut, const char* aName)
{
    auto* target = reinterpret_cast<void*>(RED4ext::UniversalRelocBase::Resolve(aHash));
    if (!g_sdk->hooking->Attach(g_handle, target, aDetour, aOriginalOut))
    {
        g_sdk->logger->ErrorF(g_handle, "failed to attach %s hook (hash %u)", aName, aHash);
        return nullptr;
    }
    return target;
}
} // namespace

RED4EXT_C_EXPORT bool RED4EXT_CALL Main(RED4ext::v1::PluginHandle aHandle, RED4ext::v1::EMainReason aReason,
                                        const RED4ext::v1::Sdk* aSdk)
{
    switch (aReason)
    {
    case RED4ext::v1::EMainReason::Load:
    {
        g_handle = aHandle;
        g_sdk = aSdk;

        wchar_t dir[MAX_PATH]{};
        {
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                               reinterpret_cast<LPCWSTR>(&Main), &self);
            if (self && GetModuleFileNameW(self, dir, MAX_PATH))
            {
                g_ownBase = reinterpret_cast<std::uintptr_t>(self);
                auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
                auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                    reinterpret_cast<const std::uint8_t*>(self) + dos->e_lfanew);
                g_ownEnd = g_ownBase + nt->OptionalHeader.SizeOfImage;

                if (auto* slash = wcsrchr(dir, L'\\'))
                {
                    slash[1] = 0;
                }
            }
            g_exeBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        }

        LoadConfig(dir);

        /* Script API disabled for 2.51 (outdated RED4ext.SDK hash 4201325776)
        RED4ext::CRTTISystem::Get()->AddPostRegisterCallback(&RegisterScriptApi);
        {
            wchar_t scripts[MAX_PATH]{};
            swprintf_s(scripts, L"%sscripts", dir);
            if (!aSdk->scripts->Add(aHandle, scripts))
            {
                aSdk->logger->WarnF(aHandle, "could not add %ls to the redscript compilation - the script API is "
                                             "unavailable (the fix itself is unaffected)",
                                    scripts);
            }
        }
        */

        if (!g_cfgEnabled)
        {
            aSdk->logger->InfoF(aHandle, "MixedInputFix %s DISABLED via MixedInputFix.ini - game runs vanilla",
                                VersionStr);
            return true;
        }
        g_modeState.store(static_cast<std::uint8_t>(g_cfgMode));

        RED4ext::v1::FileVer gameVer{};
        const bool gameVerKnown = GetGameFileVersion(gameVer);
        char gameVerStr[64];
        if (gameVerKnown)
        {
            sprintf_s(gameVerStr, "%u.%u.%u.%u", static_cast<unsigned>(gameVer.major),
                      static_cast<unsigned>(gameVer.minor), static_cast<unsigned>(gameVer.build),
                      static_cast<unsigned>(gameVer.revision));
        }
        else
        {
            strcpy_s(gameVerStr, "unknown");
        }

        g_binding = &kBindings[BindingCount - 1];
        if (gameVerKnown)
        {
            for (const auto& binding : kBindings)
            {
                if (binding.version == gameVer)
                {
                    g_binding = &binding;
                    g_bindingExact = true;
                    break;
                }
            }
        }
        g_offHintManager = g_binding->hintManager;
        g_offHintDevice = g_binding->hintDevice;
        g_offDeviceProvider = g_binding->deviceProvider;
        g_vtblGetDeviceValue = g_binding->vtblGetDeviceValue;
        if (!g_bindingExact)
        {
            g_bindingCheck.store(BindingCheck::Sampling);
        }

        {
            wchar_t marker[MAX_PATH]{};
            swprintf_s(marker, L"%sMixedInputFix.diag", dir);
            g_diagEnabled = GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES;
            if (g_diagEnabled)
            {
                AddVectoredExceptionHandler(1, &WatchpointVeh);
                aSdk->logger->Warn(aHandle, "[diag] writer watchpoint diagnostic ARMED - this is a debugging aid; "
                                            "delete MixedInputFix.diag next to the DLL for normal play");
            }
        }

        g_inkSystemPtr = reinterpret_cast<void**>(RED4ext::UniversalRelocBase::Resolve(InkSystemInstance_Hash));

        // Disabled for 2.51: hash 3719303744 is missing from 2.51 address library.
        // Fallback latch + script hooks handle pinning until the new writer hash is found.
        // g_writerTarget = AttachHook(DeviceWriter_Hash, reinterpret_cast<void*>(&DeviceWriter_Detour),
        //                             reinterpret_cast<void**>(&g_writerOriginal), "device writer");
        g_lastKBMTarget = AttachHook(LastUsedKBMThunk_Hash, reinterpret_cast<void*>(&LastUsedKBM_Detour),
                                     reinterpret_cast<void**>(&g_lastKBMOriginal), "PlayerLastUsedKBM");
        g_lastPadTarget = AttachHook(LastUsedPadThunk_Hash, reinterpret_cast<void*>(&LastUsedPad_Detour),
                                     reinterpret_cast<void**>(&g_lastPadOriginal), "PlayerLastUsedPad");
        g_lastPS5PadTarget = AttachHook(LastUsedPS5PadThunk_Hash, reinterpret_cast<void*>(&LastUsedPS5Pad_Detour),
                                        reinterpret_cast<void**>(&g_lastPS5PadOriginal), "PlayerLastUsedPS5Pad");
        g_refreshTarget = AttachHook(HintRefresh_Hash, reinterpret_cast<void*>(&HintRefresh_Detour),
                                     reinterpret_cast<void**>(&g_refreshOriginal), "hint refresh (latch)");
        g_pieTarget = AttachHook(ProcessInputEvents_Hash, reinterpret_cast<void*>(&ProcessInputEvents_Detour),
                                 reinterpret_cast<void**>(&g_pieOriginal), "ProcessInputEvents (latch)");

        if (!g_writerTarget && !g_refreshTarget && !g_pieTarget)
        {
            aSdk->logger->Error(aHandle, "no field-level hook attached - plugin cannot function");
            return false;
        }

        aSdk->logger->InfoF(aHandle,
                            "MixedInputFix %s active (mode:%s game:%s offsets:%s/%s writer:%s scriptKBM:%s "
                            "scriptPad:%s scriptPS5:%s latch:%s+%s%s)",
                            VersionStr, ModeName(g_cfgMode), gameVerStr,
                            g_binding->label, g_bindingExact ? "exact" : "fallback",
                            g_writerTarget ? "on" : "OFF", g_lastKBMTarget ? "on" : "OFF",
                            g_lastPadTarget ? "on" : "OFF", g_lastPS5PadTarget ? "on" : "OFF",
                            g_refreshTarget ? "on" : "OFF", g_pieTarget ? "on" : "OFF",
                            g_cfgVerbose ? " verbose" : "");
        if (!g_bindingExact)
        {
            aSdk->logger->WarnF(aHandle,
                                "game build %s is not in the offset table - trying the newest known offsets (%s) "
                                "and verifying them over the first %d device updates; nothing is suppressed or "
                                "written until they check out",
                                gameVerStr, g_binding->label, BindingSamplesNeeded);
        }
        if (g_cfgVerbose)
        {
            aSdk->logger->InfoF(aHandle, "targets: writer=%p lastKBM=%p lastPad=%p lastPS5=%p refresh=%p pie=%p "
                                         "inkSystemPtr=%p",
                                g_writerTarget, g_lastKBMTarget, g_lastPadTarget, g_lastPS5PadTarget,
                                g_refreshTarget, g_pieTarget, g_inkSystemPtr);
        }
        break;
    }
    case RED4ext::v1::EMainReason::Unload:
    {
        for (void* target : {g_refreshTarget, g_pieTarget, g_writerTarget, g_lastKBMTarget, g_lastPadTarget,
                             g_lastPS5PadTarget})
        {
            if (target)
            {
                aSdk->hooking->Detach(aHandle, target);
            }
        }
        if (g_cfgEnabled)
        {
            aSdk->logger->InfoF(aHandle,
                                "session summary: suppressed=%llu scriptKBM=%llu scriptPad=%llu scriptPS5=%llu "
                                "fallbackRestores=%llu",
                                static_cast<unsigned long long>(g_suppressed.load()),
                                static_cast<unsigned long long>(g_kbmOverrides.load()),
                                static_cast<unsigned long long>(g_padOverrides.load()),
                                static_cast<unsigned long long>(g_ps5PadOverrides.load()),
                                static_cast<unsigned long long>(g_restores.load()));
        }
        break;
    }
    }

    return true;
}

RED4EXT_C_EXPORT void RED4EXT_CALL Query(RED4ext::v1::PluginInfo* aInfo)
{
    aInfo->name = L"MixedInputFix";
    aInfo->author = L"Havner";
    aInfo->version = RED4EXT_V1_SEMVER(VerMajor, VerMinor, VerPatch);
    aInfo->runtime = RED4EXT_V1_RUNTIME_VERSION_INDEPENDENT;
    aInfo->sdk = RED4EXT_V1_SDK_VERSION_CURRENT;
}

RED4EXT_C_EXPORT std::uint32_t RED4EXT_CALL Supports()
{
    return RED4EXT_API_VERSION_1_COMPAT_0;
}
