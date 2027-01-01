// Native x64 Standalone Full-Array HDR Ambiglow v5.0 Engine for Philips Evnia Monitors
// Zero-dependency distribution build: native Windows WinUSB (zero proprietary DLLs).
//
// Features:
//   - /SUBSYSTEM:WINDOWS native windowless daemon (no console box flash).
//   - Locks working directory to its own .exe folder so HKCU\...\Run cold-boot works cleanly.
//   - Loads defaults from hdr_ambiglow.ini + per-game profiles\*.ini (2s hot-reload, 3-tier HUD masks).
//   - Native WinUSB EP0 transport (VID 0x0CF2): supports 0xC450 Static, 0xE100 Capture, and legacy 7-zone.
//   - Multi-model 0xE0A0 zone-table discovery + per-model ColorOrder + clean OSD snapshot/restore on exit.
//   - Double-buffered non-blocking WGC FP16 capture (D3D11_MAP_FLAG_DO_NOT_WAIT) + DXGI fallback.
//   - Rational refresh-rate subdivision (e.g. 160 Hz / 4 = 40 FPS, 175 Hz / 5 = 35 FPS) for VRR safety.
//   - Hidden message window for WM_ENDSESSION (lights out on shutdown), WM_DISPLAYCHANGE,
//     and GUID_CONSOLE_DISPLAY_STATE (instant monitor sleep/wake recovery).
//   - Precomputed 64K FP16 LUT + precomputed per-LED spatial tap tables (zero expf/powf in hot loop).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <fcntl.h>
#include <io.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <physicalmonitorenumerationapi.h>
#include <lowlevelmonitorconfigurationapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <initializer_list>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "wgc_capture.h"
#include "winusb_ene.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dxva2.lib")

using Microsoft::WRL::ComPtr;

// GUID_CONSOLE_DISPLAY_STATE: {6fe69556-704a-47a0-8f24-c28d936fda47}
static const GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

// ----------------- Cross-Privilege Named Event / Mutex Handoff -----------------
static constexpr const char* kStopEventName = "Local\\Evnia34M2C8600_HdrAmbiglow_Stop";
static constexpr const char* kInstanceMutex = "Local\\Evnia34M2C8600_HdrAmbiglow_Active";

// ----------------- Global State & Sync Primitives -----------------
static std::atomic<bool> g_running{ true };
static std::atomic<bool> g_shutdownRequested{ false };
static std::atomic<bool> g_displayChanged{ false };
static std::atomic<bool> g_monitorWoke{ false };
static std::atomic<int>  g_consoleDisplayState{ 1 }; // 0=Off, 1=On, 2=Dimmed
static HANDLE            g_hWakeEvent = nullptr;
static HANDLE            g_hShutdownDoneEvent = nullptr;
static HWND              g_msgHwnd = nullptr;

// ----------------- Precomputed 64K FP16 -> float LUT -----------------
static float g_fp16Lut[65536]{};

static void InitFp16Lut() {
    for (uint32_t h = 0; h < 65536u; ++h) {
        if (h & 0x8000u) {
            // Clamp negative scRGB values straight to 0.0f
            g_fp16Lut[h] = 0.0f;
            continue;
        }
        uint32_t e = (h >> 10) & 0x1Fu;
        uint32_t m = h & 0x03FFu;
        if (e == 0) {
            g_fp16Lut[h] = (m == 0) ? 0.0f : ldexpf((float)m, -24);
        } else if (e == 31) {
            g_fp16Lut[h] = 0.0f; // NaN / Inf clamped safely
        } else {
            uint32_t f = ((e + 112u) << 23) | (m << 13);
            float v = 0.0f;
            memcpy(&v, &f, sizeof(v));
            g_fp16Lut[h] = v;
        }
    }
}

// ----------------- Configuration (hdr_ambiglow.ini + CLI overrides) -----------------
struct AppConfig {
    std::string monitorMatch        = "34M2C8600,PHLC29F,Evnia,PHL";
    std::string captureBackend      = "wgc";
    int         fps                 = 0;     // 0 = auto-subdivide live monitor refresh rate
    int         refreshDivisor      = 0;     // 0 = auto pick divisor for [targetMinFps..targetMaxFps]
    int         targetMinFps        = 30;
    int         targetMaxFps        = 42;
    int         gridW               = 96;
    int         gridH               = 40;
    float       brightness          = 1.00f;
    float       saturation          = 1.45f;
    float       linearGamma         = 1.25f;
    float       blackFloorNits      = 1.60f;
    float       smooth              = 0.40f;
    float       trackStrength       = 0.80f;
    bool        enableCenter        = true;
    bool        enableBottom        = true;
    bool        mirrorHorizontal    = true;
    uint16_t    usbPid              = 0;        // 0 = auto-detect any VID_0CF2 WinUSB device
    std::string transportMode       = "auto";   // auto | static_c450 | capture_e100 | legacy_7zone
    std::string colorOrder          = "auto";   // auto | RGB | RBG | GRB | GBR | BRG | BGR
    int         applyDeltaThreshold = 4;
    bool        panelPowerGuard     = true;
    int         panelPowerPollMs    = 5000;
    bool        killEvniaOnStart    = true;
    bool        direct46            = true;
    float       centerGain          = 1.35f;
    float       bottomGain          = 0.95f;
    float       spatialBlend        = 0.15f;
    int         logIntervalMs       = 3000;
};

static std::string ToLowerAscii(std::string s) {
    for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

static std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) ch = (wchar_t)std::towlower(ch);
    return s;
}

static std::string TrimAscii(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return "";
    std::string out((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], n, nullptr, nullptr);
    return out;
}

static float ReadIniFloat(const char* path, const char* sec, const char* key, float defVal) {
    char buf[64]{};
    char defBuf[64]{};
    snprintf(defBuf, sizeof(defBuf), "%.4f", defVal);
    GetPrivateProfileStringA(sec, key, defBuf, buf, sizeof(buf), path);
    char* endp = nullptr;
    float v = strtof(buf, &endp);
    return (endp != buf) ? v : defVal;
}

static void LoadConfigFromIni(AppConfig& cfg, const char* iniPath) {
    char buf[512]{};
    if (GetPrivateProfileStringA("Monitor", "Match", cfg.monitorMatch.c_str(), buf, sizeof(buf), iniPath) > 0)
        cfg.monitorMatch = TrimAscii(buf);

    if (GetPrivateProfileStringA("Capture", "Backend", cfg.captureBackend.c_str(), buf, sizeof(buf), iniPath) > 0)
        cfg.captureBackend = ToLowerAscii(TrimAscii(buf));

    cfg.fps            = (int)GetPrivateProfileIntA("Capture", "Fps", cfg.fps, iniPath);
    cfg.refreshDivisor = (int)GetPrivateProfileIntA("Capture", "RefreshDivisor", cfg.refreshDivisor, iniPath);
    cfg.targetMinFps   = std::clamp((int)GetPrivateProfileIntA("Capture", "TargetMinFps", cfg.targetMinFps, iniPath), 10, 60);
    cfg.targetMaxFps   = std::clamp((int)GetPrivateProfileIntA("Capture", "TargetMaxFps", cfg.targetMaxFps, iniPath), cfg.targetMinFps, 60);
    cfg.gridW          = std::clamp((int)GetPrivateProfileIntA("Capture", "GridWidth", cfg.gridW, iniPath), 32, 256);
    cfg.gridH          = std::clamp((int)GetPrivateProfileIntA("Capture", "GridHeight", cfg.gridH, iniPath), 16, 128);

    cfg.brightness     = std::clamp(ReadIniFloat(iniPath, "Color", "Brightness", cfg.brightness), 0.05f, 1.50f);
    cfg.saturation     = std::clamp(ReadIniFloat(iniPath, "Color", "Saturation", cfg.saturation), 0.50f, 2.50f);
    cfg.linearGamma    = std::clamp(ReadIniFloat(iniPath, "Color", "Gamma", cfg.linearGamma), 0.70f, 2.50f);
    cfg.blackFloorNits = std::clamp(ReadIniFloat(iniPath, "Color", "BlackFloorNits", cfg.blackFloorNits), 0.10f, 15.0f);
    cfg.smooth         = std::clamp(ReadIniFloat(iniPath, "Color", "Smooth", cfg.smooth), 0.05f, 1.00f);
    cfg.trackStrength  = std::clamp(ReadIniFloat(iniPath, "Color", "Track", cfg.trackStrength), 0.00f, 1.00f);

    cfg.enableCenter        = GetPrivateProfileIntA("Hardware", "EnableCenterSpine", cfg.enableCenter ? 1 : 0, iniPath) != 0;
    cfg.enableBottom        = GetPrivateProfileIntA("Hardware", "EnableBottomBar", cfg.enableBottom ? 1 : 0, iniPath) != 0;
    cfg.mirrorHorizontal    = GetPrivateProfileIntA("Hardware", "MirrorHorizontal", cfg.mirrorHorizontal ? 1 : 0, iniPath) != 0;
    if (GetPrivateProfileStringA("Hardware", "UsbPid", "0", buf, sizeof(buf), iniPath) > 0) {
        std::string pidStr = TrimAscii(buf);
        char* endp = nullptr;
        unsigned long pv = strtoul(pidStr.c_str(), &endp, 0);
        if (endp != pidStr.c_str() && pv <= 0xFFFFul) cfg.usbPid = (uint16_t)pv;
    }
    if (GetPrivateProfileStringA("Hardware", "TransportMode", cfg.transportMode.c_str(), buf, sizeof(buf), iniPath) > 0)
        cfg.transportMode = ToLowerAscii(TrimAscii(buf));
    if (GetPrivateProfileStringA("Hardware", "ColorOrder", cfg.colorOrder.c_str(), buf, sizeof(buf), iniPath) > 0)
        cfg.colorOrder = TrimAscii(buf);
    cfg.applyDeltaThreshold = std::clamp((int)GetPrivateProfileIntA("Hardware", "ApplyDeltaThreshold", cfg.applyDeltaThreshold, iniPath), 1, 32);
    cfg.panelPowerGuard     = GetPrivateProfileIntA("Hardware", "PanelPowerGuard", cfg.panelPowerGuard ? 1 : 0, iniPath) != 0;
    cfg.panelPowerPollMs    = std::clamp((int)GetPrivateProfileIntA("Hardware", "PanelPowerPollMs", cfg.panelPowerPollMs, iniPath), 1000, 60000);
    cfg.killEvniaOnStart    = GetPrivateProfileIntA("Hardware", "KillEvniaOnStart", cfg.killEvniaOnStart ? 1 : 0, iniPath) != 0;
    cfg.direct46            = GetPrivateProfileIntA("Hardware", "Direct46", cfg.direct46 ? 1 : 0, iniPath) != 0;
    cfg.centerGain          = std::clamp(ReadIniFloat(iniPath, "Hardware", "CenterGain", cfg.centerGain), 0.20f, 2.50f);
    cfg.bottomGain          = std::clamp(ReadIniFloat(iniPath, "Hardware", "BottomGain", cfg.bottomGain), 0.20f, 2.50f);
    cfg.spatialBlend        = std::clamp(ReadIniFloat(iniPath, "Hardware", "SpatialBlend", cfg.spatialBlend), 0.00f, 0.40f);

    cfg.logIntervalMs = std::max(0, (int)GetPrivateProfileIntA("Logging", "IntervalMs", cfg.logIntervalMs, iniPath));
}

// ----------------- Security / Single Instance -----------------
static void InitWorldSecurityAttr(SECURITY_ATTRIBUTES& sa, SECURITY_DESCRIPTOR& sd) {
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;
}

static HANDLE AcquireSingleInstanceAndStopPrevious() {
    SECURITY_ATTRIBUTES sa{};
    SECURITY_DESCRIPTOR sd{};
    InitWorldSecurityAttr(sa, sd);

    HANDLE hExistingEvt = OpenEventA(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, kStopEventName);
    if (hExistingEvt) {
        SetEvent(hExistingEvt);
        CloseHandle(hExistingEvt);
    }

    HANDLE hMtx = CreateMutexA(&sa, FALSE, kInstanceMutex);
    if (hMtx) {
        DWORD w = WaitForSingleObject(hMtx, 3000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            CloseHandle(hMtx);
            return nullptr;
        }
    }
    return hMtx;
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_running.store(false);
        if (g_hWakeEvent) SetEvent(g_hWakeEvent);
        return TRUE;
    }
    return FALSE;
}

// ----------------- Executable Directory & Smart Console/Pipe Binding -----------------
static void SetWorkingDirToExe() {
    wchar_t exePath[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t* slash = wcsrchr(exePath, L'\\');
        if (slash) {
            *slash = L'\0';
            SetCurrentDirectoryW(exePath);
        }
    }
}

static void EnsureStdioForStream(DWORD stdId, FILE* crtStream, const char* mode) {
    HANDLE h = GetStdHandle(stdId);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
    DWORD ft = GetFileType(h);
    if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK || ft == FILE_TYPE_CHAR) {
        if (_fileno(crtStream) < 0) {
            int fd = _open_osfhandle((intptr_t)h, _O_TEXT);
            if (fd >= 0) {
                _dup2(fd, (stdId == STD_OUTPUT_HANDLE) ? 1 : 2);
                setvbuf(crtStream, nullptr, _IONBF, 0);
            }
        }
        (void)mode;
    }
}

static void SetupConsoleIfNeeded(bool wantConsole) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD ft = (hOut && hOut != INVALID_HANDLE_VALUE) ? GetFileType(hOut) : FILE_TYPE_UNKNOWN;
    if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK) {
        // Parent redirected stdout/stderr (e.g. PowerShell/CI capture) — keep handles intact!
        EnsureStdioForStream(STD_OUTPUT_HANDLE, stdout, "w");
        EnsureStdioForStream(STD_ERROR_HANDLE, stderr, "w");
        return;
    }
    if (wantConsole) {
        if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
            FILE* fp = nullptr;
            freopen_s(&fp, "CONOUT$", "w", stdout);
            freopen_s(&fp, "CONOUT$", "w", stderr);
            setvbuf(stdout, nullptr, _IONBF, 0);
        }
    }
}

// ----------------- Hidden Message-Window Thread (Shutdown / Display / Power Wake) -----------------
static LRESULT CALLBACK HiddenMsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_QUERYENDSESSION:
        g_shutdownRequested.store(true);
        g_running.store(false);
        if (g_hWakeEvent) SetEvent(g_hWakeEvent);
        return TRUE;
    case WM_ENDSESSION:
        if (wp) {
            g_shutdownRequested.store(true);
            g_running.store(false);
            if (g_hWakeEvent) SetEvent(g_hWakeEvent);
            if (g_hShutdownDoneEvent) WaitForSingleObject(g_hShutdownDoneEvent, 400);
        }
        return 0;
    case WM_DISPLAYCHANGE:
        g_displayChanged.store(true);
        if (g_hWakeEvent) SetEvent(g_hWakeEvent);
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
            g_monitorWoke.store(true);
            g_displayChanged.store(true);
            if (g_hWakeEvent) SetEvent(g_hWakeEvent);
        } else if (wp == PBT_POWERSETTINGCHANGE && lp) {
            auto* pbs = reinterpret_cast<POWERBROADCAST_SETTING*>(lp);
            if (IsEqualGUID(pbs->PowerSetting, kGuidConsoleDisplayState) && pbs->DataLength >= sizeof(DWORD)) {
                DWORD newState = *reinterpret_cast<DWORD*>(pbs->Data);
                int prevState = g_consoleDisplayState.exchange((int)newState);
                if (newState == 1 && prevState != 1) {
                    g_monitorWoke.store(true);
                    g_displayChanged.store(true);
                    if (g_hWakeEvent) SetEvent(g_hWakeEvent);
                } else if (newState == 0 && prevState != 0) {
                    if (g_hWakeEvent) SetEvent(g_hWakeEvent);
                }
            }
        }
        return TRUE;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static void RunMessageThread(HANDLE hReadyEvt) {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HiddenMsgWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"EvniaHdrAmbiglowMsgWnd";
    RegisterClassExW(&wc);

    // Top-level hidden window (NOT HWND_MESSAGE) so it receives WM_QUERYENDSESSION / WM_DISPLAYCHANGE!
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    g_msgHwnd = hwnd;
    HPOWERNOTIFY hPwr = nullptr;
    if (hwnd) {
        hPwr = RegisterPowerSettingNotification(hwnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    if (hReadyEvt) SetEvent(hReadyEvt);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hPwr) UnregisterPowerSettingNotification(hPwr);
    g_msgHwnd = nullptr;
}

// ----------------- Native Conflicting Evnia Process Terminator -----------------
static int TerminateConflictingEvniaProcesses() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    int killed = 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"EvniaServe.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"Evnia Precision Center.exe") == 0) {
                HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (hProc) {
                    if (TerminateProcess(hProc, 0)) ++killed;
                    CloseHandle(hProc);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

// ----------------- Persistent Low-Churn Log Writer -----------------
struct LiveLogger {
    HANDLE hFile = INVALID_HANDLE_VALUE;

    void Open() {
        if (hFile != INVALID_HANDLE_VALUE) return;
        hFile = CreateFileA("ambiglow_live.log",
                            GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr,
                            OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL,
                            nullptr);
    }

    void WriteLine(const char* text) {
        if (!text) return;
        if (hFile == INVALID_HANDLE_VALUE) Open();
        if (hFile == INVALID_HANDLE_VALUE) return;
        DWORD len = (DWORD)strlen(text);
        DWORD written = 0;
        SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);
        WriteFile(hFile, text, len, &written, nullptr);
        SetEndOfFile(hFile);
    }

    void Close() {
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
    }
};

// ----------------- Unified Dynamic Monitor & Refresh-Rate Resolver -----------------
struct TargetMonitorInfo {
    HMONITOR    hMon = nullptr;
    wchar_t     gdiName[32]{};
    std::string friendlyName;
    std::string edidCode;
    int         width = 0;
    int         height = 0;
    double      refreshHz = 60.0;
    bool        hdrActive = true;
    bool        matchedActivePath = false;
    float       sdrNits = 160.0f;
};

struct DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2_LOCAL {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode; // 0 = SDR, 1 = WCG, 2 = HDR
};

static std::vector<std::string> SplitTokensLower(const std::string& csv) {
    std::vector<std::string> tokens;
    std::stringstream ss(csv);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = ToLowerAscii(TrimAscii(item));
        if (!item.empty()) tokens.push_back(item);
    }
    return tokens;
}

static std::string ExtractEdidCode(const wchar_t* devicePath) {
    if (!devicePath) return "";
    // Typical path: \\?\DISPLAY#PHLC29F#5&c97d42c&28&UID4353#{...}
    const wchar_t* p = wcsstr(devicePath, L"DISPLAY#");
    if (!p) p = wcsstr(devicePath, L"DISPLAY\\");
    if (!p) return "";
    p += 8;
    std::string out;
    while (*p && *p != L'#' && *p != L'\\' && out.size() < 16) {
        out.push_back((char)std::toupper((unsigned char)*p));
        ++p;
    }
    return out;
}

struct EnumMonCtx {
    const wchar_t* wantGdi = nullptr;
    HMONITOR       matched = nullptr;
    HMONITOR       primary = nullptr;
    wchar_t        primaryGdi[32]{};
};

static BOOL CALLBACK ResolveHMonitorProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumMonCtx*>(lp);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hm, &mi)) {
        if (mi.dwFlags & MONITORINFOF_PRIMARY) {
            ctx->primary = hm;
            wcsncpy_s(ctx->primaryGdi, mi.szDevice, _TRUNCATE);
        }
        if (ctx->wantGdi && ctx->wantGdi[0] && _wcsicmp(mi.szDevice, ctx->wantGdi) == 0) {
            ctx->matched = hm;
        }
    }
    return TRUE;
}

static TargetMonitorInfo ResolveTargetMonitor(const std::string& matchCsv) {
    TargetMonitorInfo out{};
    const auto tokens = SplitTokensLower(matchCsv);

    UINT32 np = 0, nm = 0;
    static std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    static std::vector<DISPLAYCONFIG_MODE_INFO> modes;

    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS && np > 0) {
        paths.resize(np);
        modes.resize(nm);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
            int chosenIdx = -1;
            int chosenScore = -1;
            std::wstring chosenGdi;
            std::string chosenFriendly, chosenEdid;

            for (UINT32 i = 0; i < np; ++i) {
                const auto& p = paths[i];
                DISPLAYCONFIG_TARGET_DEVICE_NAME dn{};
                dn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                dn.header.size = sizeof(dn);
                dn.header.adapterId = p.targetInfo.adapterId;
                dn.header.id = p.targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&dn.header) != ERROR_SUCCESS) continue;

                std::string friendly = WideToUtf8(dn.monitorFriendlyDeviceName);
                std::string edid     = ExtractEdidCode(dn.monitorDevicePath);
                std::string lowComb  = ToLowerAscii(friendly + " " + edid + " " + WideToUtf8(dn.monitorDevicePath));

                DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
                sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sn.header.size = sizeof(sn);
                sn.header.adapterId = p.sourceInfo.adapterId;
                sn.header.id = p.sourceInfo.id;
                std::wstring gdi;
                if (DisplayConfigGetDeviceInfo(&sn.header) == ERROR_SUCCESS) {
                    gdi = sn.viewGdiDeviceName;
                }

                // Prefer earlier token in matchCsv; fallback to first active path (score 0)
                int score = 0;
                for (size_t ti = 0; ti < tokens.size(); ++ti) {
                    if (lowComb.find(tokens[ti]) != std::string::npos) {
                        score = (int)(1000 - ti);
                        break;
                    }
                }
                if (score > chosenScore) {
                    chosenScore = score;
                    chosenIdx = (int)i;
                    chosenGdi = gdi;
                    chosenFriendly = friendly;
                    chosenEdid = edid;
                }
            }

            if (chosenIdx >= 0) {
                const auto& p = paths[(size_t)chosenIdx];
                out.matchedActivePath = tokens.empty() ? true : (chosenScore > 0);
                out.friendlyName = chosenFriendly;
                out.edidCode = chosenEdid;
                wcsncpy_s(out.gdiName, chosenGdi.c_str(), _TRUNCATE);

                if (p.targetInfo.refreshRate.Denominator > 0) {
                    out.refreshHz = (double)p.targetInfo.refreshRate.Numerator / (double)p.targetInfo.refreshRate.Denominator;
                }

                DISPLAYCONFIG_SDR_WHITE_LEVEL sdr{};
                sdr.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                sdr.header.size = sizeof(sdr);
                sdr.header.adapterId = p.targetInfo.adapterId;
                sdr.header.id = p.targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&sdr.header) == ERROR_SUCCESS && sdr.SDRWhiteLevel > 0)
                    out.sdrNits = (sdr.SDRWhiteLevel / 1000.0f) * 80.0f;

                DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2_LOCAL ac2{};
                ac2.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)15;
                ac2.header.size = sizeof(ac2);
                ac2.header.adapterId = p.targetInfo.adapterId;
                ac2.header.id = p.targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&ac2.header) == ERROR_SUCCESS) {
                    out.hdrActive = (ac2.activeColorMode == 2);
                } else {
                    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ac1{};
                    ac1.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                    ac1.header.size = sizeof(ac1);
                    ac1.header.adapterId = p.targetInfo.adapterId;
                    ac1.header.id = p.targetInfo.id;
                    if (DisplayConfigGetDeviceInfo(&ac1.header) == ERROR_SUCCESS)
                        out.hdrActive = (ac1.advancedColorEnabled != 0);
                }
            }
        }
    }

    EnumMonCtx ectx{};
    ectx.wantGdi = out.gdiName;
    EnumDisplayMonitors(nullptr, nullptr, ResolveHMonitorProc, reinterpret_cast<LPARAM>(&ectx));
    if (ectx.matched) {
        out.hMon = ectx.matched;
    } else if (ectx.primary) {
        out.hMon = ectx.primary;
        if (!out.gdiName[0]) wcsncpy_s(out.gdiName, ectx.primaryGdi, _TRUNCATE);
    }

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExW(out.gdiName[0] ? out.gdiName : nullptr, ENUM_CURRENT_SETTINGS, &dm, 0)) {
        out.width = (int)dm.dmPelsWidth;
        out.height = (int)dm.dmPelsHeight;
        if (dm.dmDisplayFrequency > 0 && (out.refreshHz < 20.0 || out.refreshHz > 1000.0)) {
            out.refreshHz = (double)dm.dmDisplayFrequency;
        }
    }
    if (out.refreshHz < 20.0 || out.refreshHz > 1000.0) out.refreshHz = 60.0;
    return out;
}

struct PacingPlan {
    int    divisor = 1;
    double effectiveHz = 35.0;
    int    effectiveFpsInt = 35;
    std::chrono::microseconds framePeriod{ 28571 };
};

static PacingPlan ComputeSubdividedPacing(const AppConfig& cfg, double refreshHz) {
    PacingPlan plan{};
    if (refreshHz < 20.0 || refreshHz > 1000.0) refreshHz = 60.0;
    if (cfg.fps > 0) {
        plan.effectiveHz = (double)std::clamp(cfg.fps, 10, 60);
        plan.divisor = std::max(1, (int)std::round(refreshHz / plan.effectiveHz));
    } else if (cfg.refreshDivisor > 0) {
        plan.divisor = std::clamp(cfg.refreshDivisor, 1, 16);
        plan.effectiveHz = std::clamp(refreshHz / (double)plan.divisor, 15.0, 60.0);
    } else {
        int bestDiv = 1;
        double bestDist = 1e9;
        bool foundInBand = false;
        const double bandMid = 0.5 * (cfg.targetMinFps + cfg.targetMaxFps);
        for (int div = 1; div <= 10; ++div) {
            double hz = refreshHz / (double)div;
            if (hz <= (double)cfg.targetMaxFps + 0.25 && hz >= (double)cfg.targetMinFps - 0.25) {
                bestDiv = div;
                foundInBand = true;
                break; // Smallest integer divisor inside [targetMinFps .. targetMaxFps]
            }
            if (!foundInBand && hz >= 15.0 && hz <= 60.0) {
                double d = fabs(hz - bandMid);
                if (d < bestDist) {
                    bestDist = d;
                    bestDiv = div;
                }
            }
        }
        plan.divisor = bestDiv;
        plan.effectiveHz = std::clamp(refreshHz / (double)bestDiv, 15.0, 60.0);
    }
    plan.effectiveFpsInt = std::max(1, (int)std::round(plan.effectiveHz));
    plan.framePeriod = std::chrono::microseconds((int64_t)std::llround(1000000.0 / plan.effectiveHz));
    return plan;
}

// ----------------- Async Panel Power Guard (VESA MCCS VCP 0xD6 via Dxva2.dll) -----------------
struct PanelPowerWatcher {
    std::atomic<bool>     stopFlag{ false };
    std::atomic<bool>     enabled{ true };
    std::atomic<int>      pollMs{ 5000 };
    std::atomic<bool>     ddcEverWorked{ false };
    std::atomic<bool>     panelOffByDdc{ false };
    std::atomic<uint32_t> lastVcpD6{ 1 };
    std::atomic<uint64_t> probeSeq{ 0 };
    std::atomic<int>      stateCode{ 0 }; // 0=N/A, 1=ON, 2=OFF, 3=MUTE

    std::mutex  monMtx;
    HMONITOR    targetHMon = nullptr;
    bool        monPathActive = false;

    HANDLE      hTriggerEvt = nullptr;
    HANDLE      hStopEvt = nullptr;
    std::thread worker;

    static void ReleasePhysMons(std::vector<PHYSICAL_MONITOR>& mons) {
        if (!mons.empty()) {
            DestroyPhysicalMonitors((DWORD)mons.size(), mons.data());
            mons.clear();
        }
    }

    static bool AcquirePhysMons(HMONITOR hMon, std::vector<PHYSICAL_MONITOR>& mons) {
        ReleasePhysMons(mons);
        if (!hMon) return false;
        DWORD cnt = 0;
        if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hMon, &cnt) || cnt == 0) return false;
        mons.resize(cnt);
        if (!GetPhysicalMonitorsFromHMONITOR(hMon, cnt, mons.data())) {
            mons.clear();
            return false;
        }
        return true;
    }

    static bool ReadD6(const std::vector<PHYSICAL_MONITOR>& mons, DWORD& curOut) {
        if (mons.empty() || mons[0].hPhysicalMonitor == INVALID_HANDLE_VALUE) return false;
        MC_VCP_CODE_TYPE vct = MC_MOMENTARY;
        DWORD cur = 0, mx = 0;
        if (!GetVCPFeatureAndVCPFeatureReply(mons[0].hPhysicalMonitor, 0xD6, &vct, &cur, &mx)) {
            return false;
        }
        curOut = cur;
        return true;
    }

    void Start(HMONITOR hMon, bool pathActive, bool enable, int intervalMs) {
        Stop();
        enabled.store(enable);
        pollMs.store(std::clamp(intervalMs, 1000, 60000));
        if (!enable) {
            stateCode.store(0);
            panelOffByDdc.store(false);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(monMtx);
            targetHMon = hMon;
            monPathActive = pathActive;
        }
        stopFlag.store(false);
        hTriggerEvt = CreateEventA(nullptr, FALSE, FALSE, nullptr); // auto-reset
        hStopEvt    = CreateEventA(nullptr, TRUE, FALSE, nullptr);  // manual-reset
        worker = std::thread([this]() { ThreadMain(); });
        SetThreadPriority(worker.native_handle(), THREAD_PRIORITY_BELOW_NORMAL);
    }

    void UpdateMonitor(HMONITOR hMon, bool pathActive) {
        std::lock_guard<std::mutex> lk(monMtx);
        bool changed = (targetHMon != hMon || monPathActive != pathActive);
        targetHMon = hMon;
        monPathActive = pathActive;
        if (changed && hTriggerEvt) SetEvent(hTriggerEvt);
    }

    void RequestImmediateCheck() {
        if (enabled.load() && hTriggerEvt) SetEvent(hTriggerEvt);
    }

    void ProbeSyncWait(int maxWaitMs) {
        if (!enabled.load() || !worker.joinable()) return;
        uint64_t before = probeSeq.load();
        RequestImmediateCheck();
        int waited = 0;
        while (waited < maxWaitMs && probeSeq.load() == before && !stopFlag.load() && g_running.load()) {
            Sleep(20);
            waited += 20;
        }
    }

    bool IsPanelOff() const {
        return enabled.load() && panelOffByDdc.load();
    }

    const char* StateName() const {
        switch (stateCode.load()) {
        case 1:  return "ON";
        case 2:  return "OFF";
        case 3:  return "MUTE";
        default: return "N/A";
        }
    }

    void Stop() {
        stopFlag.store(true);
        if (hStopEvt) SetEvent(hStopEvt);
        if (worker.joinable()) worker.join();
        if (hTriggerEvt) { CloseHandle(hTriggerEvt); hTriggerEvt = nullptr; }
        if (hStopEvt)    { CloseHandle(hStopEvt);    hStopEvt = nullptr; }
    }

    ~PanelPowerWatcher() {
        Stop();
    }

private:
    bool SleepStop(DWORD ms) const {
        if (!hStopEvt) return stopFlag.load();
        return WaitForSingleObject(hStopEvt, ms) == WAIT_OBJECT_0;
    }

    void ThreadMain() {
        HMONITOR cachedHMon = nullptr;
        std::vector<PHYSICAL_MONITOR> physMons;

        while (!stopFlag.load()) {
            HMONITOR hm = nullptr;
            bool pathActive = false;
            {
                std::lock_guard<std::mutex> lk(monMtx);
                hm = targetHMon;
                pathActive = monPathActive;
            }

            if (!pathActive || g_consoleDisplayState.load() == 0 || !hm) {
                ReleasePhysMons(physMons);
                cachedHMon = nullptr;
                probeSeq.fetch_add(1);
                if (SleepStop(1000)) break;
                continue;
            }

            if (hm != cachedHMon || physMons.empty()) {
                cachedHMon = hm;
                AcquirePhysMons(hm, physMons);
            }

            DWORD cur = 0;
            bool ok = ReadD6(physMons, cur);

            // Case 3: DDC read failed / NACKed — re-acquire handle once, wait 600 ms, retry
            if (!ok) {
                AcquirePhysMons(hm, physMons);
                if (SleepStop(600)) break;
                ok = ReadD6(physMons, cur);
            }

            if (ok && cur == 1) {
                // Case 1: Panel reports ON
                if (panelOffByDdc.load()) {
                    if (SleepStop(400)) break;
                    DWORD cur2 = 0;
                    bool ok2 = ReadD6(physMons, cur2);
                    if (ok2 && cur2 == 1) {
                        ddcEverWorked.store(true);
                        lastVcpD6.store(1);
                        stateCode.store(1);
                        if (panelOffByDdc.exchange(false) && g_hWakeEvent) SetEvent(g_hWakeEvent);
                    }
                } else {
                    ddcEverWorked.store(true);
                    lastVcpD6.store(1);
                    stateCode.store(1);
                }
            } else if (ok && cur != 1) {
                // Case 2: Panel reports Standby / Off (e.g. VCP 0xD6 == 4 or 5)
                if (SleepStop(300)) break;
                DWORD cur2 = 0;
                bool ok2 = ReadD6(physMons, cur2);
                if ((ok2 && cur2 != 1) || !ok2) {
                    ddcEverWorked.store(true);
                    lastVcpD6.store(ok2 ? cur2 : cur);
                    stateCode.store(2);
                    if (!panelOffByDdc.exchange(true) && g_hWakeEvent) SetEvent(g_hWakeEvent);
                } else {
                    ddcEverWorked.store(true);
                    lastVcpD6.store(1);
                    stateCode.store(1);
                }
            } else {
                // Still failed after retry: ONLY treat as panel-off (MUTE) if DDC previously worked!
                if (ddcEverWorked.load() && pathActive) {
                    stateCode.store(3);
                    if (!panelOffByDdc.exchange(true) && g_hWakeEvent) SetEvent(g_hWakeEvent);
                } else {
                    stateCode.store(0);
                    panelOffByDdc.store(false);
                }
            }

            probeSeq.fetch_add(1);

            DWORD waitMs = (DWORD)pollMs.load();
            if (panelOffByDdc.load()) {
                waitMs = 2000;
            } else if (!ddcEverWorked.load()) {
                waitMs = 15000;
            }

            HANDLE waits[2] = { hStopEvt, hTriggerEvt };
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, waitMs);
            if (wr == WAIT_OBJECT_0) break;
        }

        ReleasePhysMons(physMons);
    }
};

// ----------------- ENE Ambiglow Register Constants -----------------
enum class TransportMode {
    StaticC450,
    CaptureE100,
    Legacy7Zone
};

static constexpr int NUM_PERIM_ZONES = 6; // 0xE900..0xE911: TL(0), TM(1), TR(2), BL(3), BM(4), BR(5)
static constexpr int IDX_SPINE_ZONE  = 6; // 0xE983..0xE985: Ch1 18-LED Vertical Centre Spine
static constexpr int TOTAL_ZONES     = 7;
static constexpr int NUM_DIRECT_LEDS = 46;

static constexpr uint32_t REG_LIVING_SWITCH  = evnia::kRegLivingSwitch;
static constexpr uint32_t REG_FOLLOW_ZONES6  = evnia::kRegFollowZones6;
static constexpr uint32_t REG_STATIC_CH0_RGB = evnia::kRegStaticCh0Rgb;
static constexpr uint32_t REG_STATIC_CH1_RGB = 0xE983;
static constexpr uint32_t REG_DIRECT_46LED   = evnia::kRegStaticColors46;
static constexpr uint32_t REG_CAPTURE_FRAME  = evnia::kRegCaptureFrame;

// ----------------- HLSL 4x4 Supersampled GPU Downscale Shader (Dynamic GridCB!) -----------------
static const char* kDownscaleHLSL = R"(
cbuffer GridCB : register(b0) {
    float2 invGridSize;
    float2 pad;
};
Texture2D<float4> srcTex : register(t0);
SamplerState      linSmp : register(s0);

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id == 2) ? 3.0 : -1.0, (id == 1) ? 3.0 : -1.0);
    o.pos = float4(p, 0.0, 1.0);
    o.uv  = float2(0.5 * (p.x + 1.0), 0.5 * (1.0 - p.y));
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    float3 acc = 0.0;
    float  peak = 0.0;
    [unroll]
    for (int y = 0; y < 4; ++y) {
        [unroll]
        for (int x = 0; x < 4; ++x) {
            float2 off = (float2((x + 0.5) * 0.25, (y + 0.5) * 0.25) - 0.5) * invGridSize;
            float3 s = max(srcTex.SampleLevel(linSmp, saturate(i.uv + off), 0).rgb, 0.0);
            acc += s;
            peak = max(peak, max(s.r, max(s.g, s.b)));
        }
    }
    return float4(acc * 0.0625, peak);
}
)";

struct CellSample {
    float r = 0, g = 0, b = 0, subPeak = 0;
};

struct RGBf {
    float r = 0, g = 0, b = 0;
};

struct ZoneSpec {
    const char* name;
    float fx, fy;                  // Center [0..1]
    float rx, ry;                  // Elliptical Gaussian half-axes [0..1]
    float minX, maxX, minY, maxY;  // Hard bounding clamp so Left/Right halves never cross x=0.50
};

static const ZoneSpec kZones[TOTAL_ZONES] = {
    { "TL", 0.20f, 0.28f, 0.18f, 0.22f,  0.04f, 0.46f, 0.08f, 0.54f },
    { "TM", 0.50f, 0.20f, 0.18f, 0.16f,  0.28f, 0.72f, 0.06f, 0.40f },
    { "TR", 0.80f, 0.28f, 0.18f, 0.22f,  0.54f, 0.96f, 0.08f, 0.54f },
    { "BL", 0.20f, 0.72f, 0.18f, 0.20f,  0.04f, 0.46f, 0.46f, 0.88f },
    { "BM", 0.50f, 0.72f, 0.18f, 0.15f,  0.28f, 0.72f, 0.54f, 0.86f },
    { "BR", 0.80f, 0.72f, 0.18f, 0.20f,  0.54f, 0.96f, 0.46f, 0.88f },
    { "VC", 0.50f, 0.48f, 0.13f, 0.34f,  0.34f, 0.66f, 0.08f, 0.90f }
};

struct ExcludeRect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

struct ZoneTap {
    uint16_t cellIdx;
    float    wSpatial;
    float    sqrtW;
};

struct PrecomputedZone {
    std::vector<ZoneTap> taps;
    float                invWMeanSum = 0.0f;
};

static void BuildSingleZone(PrecomputedZone& pz, const ZoneSpec& z, int gridW, int gridH,
                            const std::vector<ExcludeRect>& excludes, bool useExcludes) {
    pz.taps.clear();
    float wSum = 0.0f;

    int x0 = std::max(0, (int)std::floor(z.minX * gridW));
    int x1 = std::min(gridW - 1, (int)std::ceil(z.maxX * gridW) - 1);
    int y0 = std::max(0, (int)std::floor(z.minY * gridH));
    int y1 = std::min(gridH - 1, (int)std::ceil(z.maxY * gridH) - 1);

    for (int y = y0; y <= y1; ++y) {
        float cy = ((float)y + 0.5f) / (float)gridH;
        float dy = (cy - z.fy) / std::max(z.ry, 0.01f);
        for (int x = x0; x <= x1; ++x) {
            float cx = ((float)x + 0.5f) / (float)gridW;
            if (useExcludes) {
                bool excluded = false;
                for (const ExcludeRect& er : excludes) {
                    if (cx >= er.x0 && cx <= er.x1 && cy >= er.y0 && cy <= er.y1) {
                        excluded = true;
                        break;
                    }
                }
                if (excluded) continue;
            }
            float dx = (cx - z.fx) / std::max(z.rx, 0.01f);
            float d2 = dx * dx + dy * dy;
            if (d2 > 1.85f) continue;

            float wSpatial = expf(-1.20f * d2);
            pz.taps.push_back({ (uint16_t)(y * gridW + x), wSpatial, sqrtf(wSpatial) });
            wSum += wSpatial;
        }
    }
    pz.invWMeanSum = (wSum > 0.0f) ? (1.0f / wSum) : 0.0f;
}

static void BuildPrecomputedZones(PrecomputedZone outZones[TOTAL_ZONES], int gridW, int gridH,
                                  const ZoneSpec zones[TOTAL_ZONES],
                                  const std::vector<ExcludeRect>& excludes) {
    for (int zi = 0; zi < TOTAL_ZONES; ++zi) {
        BuildSingleZone(outZones[zi], zones[zi], gridW, gridH, excludes, !excludes.empty());
        // Safety fallback so a mistyped exclusion rect can never black out a zone completely.
        if (outZones[zi].taps.size() < 4 && !excludes.empty()) {
            BuildSingleZone(outZones[zi], zones[zi], gridW, gridH, excludes, false);
        }
    }
}

struct LedCoordInfo {
    float x = 0.5f;
    float y = 0.5f;
    int   stripId = 0; // 0=perimeter, 1=centre spine, 2=bottom bar
};

static void BuildPerLedLayout(const std::vector<uint16_t>& zoneLens,
                              std::vector<ZoneSpec>& outSpecs,
                              std::vector<LedCoordInfo>& outCoords) {
    outSpecs.clear();
    outCoords.clear();

    // Exact video-verified 21:9 geometry for 34M2C8600 (14 + 18 + 14 = 46 LEDs)
    if (zoneLens.size() == 3 && zoneLens[0] == 14 && zoneLens[1] == 18 && zoneLens[2] == 14) {
        outSpecs.resize(46);
        outCoords.resize(46);
        static const float kSideY[3] = { 0.78f, 0.50f, 0.22f };
        for (int i = 0; i <= 2; ++i) {
            float fy = kSideY[i];
            outSpecs[i] = { "R", 0.93f, fy, 0.085f, 0.17f, 0.78f, 0.99f,
                            std::clamp(fy - 0.24f, 0.01f, 0.99f), std::clamp(fy + 0.24f, 0.01f, 0.99f) };
            outCoords[i] = { 1.0f, 1.0f - ((float)i + 0.5f) / 3.0f, 0 };
        }
        static const float kTopRightX[4] = { 0.89f, 0.78f, 0.67f, 0.56f };
        for (int i = 0; i < 4; ++i) {
            float fx = kTopRightX[i];
            outSpecs[3 + i] = { "TR", fx, 0.13f, 0.09f, 0.14f,
                                std::clamp(fx - 0.14f, 0.48f, 0.99f), std::clamp(fx + 0.14f, 0.48f, 0.99f),
                                0.02f, 0.38f };
            outCoords[3 + i] = { 1.0f - ((float)i + 0.5f) * 0.5f / 4.0f, 0.0f, 0 };
        }
        static const float kTopLeftX[4] = { 0.44f, 0.33f, 0.22f, 0.11f };
        for (int i = 0; i < 4; ++i) {
            float fx = kTopLeftX[i];
            outSpecs[7 + i] = { "TL", fx, 0.13f, 0.09f, 0.14f,
                                std::clamp(fx - 0.14f, 0.01f, 0.52f), std::clamp(fx + 0.14f, 0.01f, 0.52f),
                                0.02f, 0.38f };
            outCoords[7 + i] = { 0.5f - ((float)i + 0.5f) * 0.5f / 4.0f, 0.0f, 0 };
        }
        static const float kLeftY[3] = { 0.22f, 0.50f, 0.78f };
        for (int i = 0; i <= 2; ++i) {
            float fy = kLeftY[i];
            outSpecs[11 + i] = { "L", 0.07f, fy, 0.085f, 0.17f, 0.01f, 0.22f,
                                 std::clamp(fy - 0.24f, 0.01f, 0.99f), std::clamp(fy + 0.24f, 0.01f, 0.99f) };
            outCoords[11 + i] = { 0.0f, ((float)i + 0.5f) / 3.0f, 0 };
        }
        for (int i = 14; i <= 31; ++i) {
            float t = ((float)(i - 14) + 0.5f) / 18.0f;
            float fy = 0.06f + 0.88f * t;
            outSpecs[i] = { "SP", 0.50f, fy, 0.12f, 0.10f, 0.30f, 0.70f,
                            std::clamp(fy - 0.16f, 0.02f, 0.98f), std::clamp(fy + 0.16f, 0.02f, 0.98f) };
            outCoords[i] = { 0.5f, t, 1 };
        }
        for (int i = 32; i <= 45; ++i) {
            float t = ((float)(i - 32) + 0.5f) / 14.0f;
            float fx = 0.05f + 0.90f * t;
            outSpecs[i] = { "B", fx, 0.86f, 0.075f, 0.13f,
                            std::clamp(fx - 0.12f, 0.01f, 0.99f), std::clamp(fx + 0.12f, 0.01f, 0.99f),
                            0.62f, 0.98f };
            outCoords[i] = { t, 1.0f, 2 };
        }
        return;
    }

    // Generic multi-model layout for other Evnia monitors (zone 0=rear perimeter, 1=centre spine, 2=bottom)
    if (!zoneLens.empty()) {
        int nP = (int)zoneLens[0];
        int nRight = std::max(1, (int)std::round(nP * 0.22));
        int nLeft  = nRight;
        int nTop   = std::max(1, nP - nRight - nLeft);
        if (nRight + nLeft >= nP) { nRight = std::max(0, nP / 4); nLeft = nRight; nTop = nP - nRight - nLeft; }
        for (int i = 0; i < nRight; ++i) {
            float t = ((float)i + 0.5f) / (float)nRight;
            float fy = 0.90f - 0.80f * t;
            outSpecs.push_back({ "R", 0.93f, fy, 0.09f, 0.16f, 0.78f, 0.99f,
                                 std::clamp(fy - 0.22f, 0.01f, 0.99f), std::clamp(fy + 0.22f, 0.01f, 0.99f) });
            outCoords.push_back({ 1.0f, 1.0f - t, 0 });
        }
        for (int i = 0; i < nTop; ++i) {
            float t = ((float)i + 0.5f) / (float)nTop;
            float fx = 0.92f - 0.84f * t;
            outSpecs.push_back({ "T", fx, 0.13f, 0.09f, 0.14f,
                                 std::clamp(fx - 0.14f, 0.01f, 0.99f), std::clamp(fx + 0.14f, 0.01f, 0.99f),
                                 0.02f, 0.38f });
            outCoords.push_back({ 1.0f - t, 0.0f, 0 });
        }
        for (int i = 0; i < nLeft; ++i) {
            float t = ((float)i + 0.5f) / (float)nLeft;
            float fy = 0.10f + 0.80f * t;
            outSpecs.push_back({ "L", 0.07f, fy, 0.09f, 0.16f, 0.01f, 0.22f,
                                 std::clamp(fy - 0.22f, 0.01f, 0.99f), std::clamp(fy + 0.22f, 0.01f, 0.99f) });
            outCoords.push_back({ 0.0f, t, 0 });
        }
    }
    if (zoneLens.size() >= 2) {
        int nS = (int)zoneLens[1];
        for (int i = 0; i < nS; ++i) {
            float t = ((float)i + 0.5f) / (float)std::max(1, nS);
            float fy = 0.06f + 0.88f * t;
            outSpecs.push_back({ "SP", 0.50f, fy, 0.12f, 0.10f, 0.30f, 0.70f,
                                 std::clamp(fy - 0.16f, 0.02f, 0.98f), std::clamp(fy + 0.16f, 0.02f, 0.98f) });
            outCoords.push_back({ 0.5f, t, 1 });
        }
    }
    for (size_t z = 2; z < zoneLens.size(); ++z) {
        int nB = (int)zoneLens[z];
        for (int i = 0; i < nB; ++i) {
            float t = ((float)i + 0.5f) / (float)std::max(1, nB);
            float fx = 0.05f + 0.90f * t;
            outSpecs.push_back({ "B", fx, 0.86f, 0.075f, 0.13f,
                                 std::clamp(fx - 0.12f, 0.01f, 0.99f), std::clamp(fx + 0.12f, 0.01f, 0.99f),
                                 0.62f, 0.98f });
            outCoords.push_back({ t, 1.0f, 2 });
        }
    }
}

static void BuildPerLedZones(std::vector<PrecomputedZone>& outLeds,
                             std::vector<LedCoordInfo>& outCoords,
                             const std::vector<uint16_t>& zoneLens,
                             int gridW, int gridH,
                             const std::vector<ExcludeRect>& excludes) {
    std::vector<ZoneSpec> specs;
    BuildPerLedLayout(zoneLens, specs, outCoords);
    outLeds.resize(specs.size());

    const bool hasEx = !excludes.empty();
    for (size_t i = 0; i < specs.size(); ++i) {
        BuildSingleZone(outLeds[i], specs[i], gridW, gridH, excludes, hasEx);
        if (hasEx && outLeds[i].taps.size() < 12) {
            ZoneSpec exp = specs[i];
            exp.rx = std::min(exp.rx * 1.8f, 0.45f);
            exp.ry = std::min(exp.ry * 1.8f, 0.45f);
            exp.minX = std::clamp(exp.minX - 0.10f, 0.01f, 0.99f);
            exp.maxX = std::clamp(exp.maxX + 0.10f, 0.01f, 0.99f);
            exp.minY = std::clamp(exp.minY - 0.10f, 0.01f, 0.99f);
            exp.maxY = std::clamp(exp.maxY + 0.10f, 0.01f, 0.99f);
            BuildSingleZone(outLeds[i], exp, gridW, gridH, excludes, true);
        }
        if (hasEx && outLeds[i].taps.size() < 4) {
            BuildSingleZone(outLeds[i], specs[i], gridW, gridH, excludes, false);
        }
    }
}

struct GameProfile {
    std::string              name = "Default";
    std::string              filePath;
    std::vector<std::string> exeNamesLower;
    float                    brightness = 1.00f;
    float                    saturation = 1.45f;
    float                    linearGamma = 1.25f;
    float                    blackFloorNits = 1.60f;
    float                    smooth = 0.40f;
    float                    trackStrength = 0.80f;
    bool                     enableCenter = true;
    bool                     enableBottom = true;
    float                    centerGain = 1.35f;
    float                    bottomGain = 0.95f;
    float                    spatialBlend = 0.15f;
    ZoneSpec                 zones[TOTAL_ZONES]{};
    std::vector<ExcludeRect> excludes;
};

static GameProfile MakeDefaultProfile(const AppConfig& cfg) {
    GameProfile p;
    p.name           = "Default";
    p.brightness     = cfg.brightness;
    p.saturation     = cfg.saturation;
    p.linearGamma    = cfg.linearGamma;
    p.blackFloorNits = cfg.blackFloorNits;
    p.smooth         = cfg.smooth;
    p.trackStrength  = cfg.trackStrength;
    p.enableCenter   = cfg.enableCenter;
    p.enableBottom   = cfg.enableBottom;
    p.centerGain     = cfg.centerGain;
    p.bottomGain     = cfg.bottomGain;
    p.spatialBlend   = cfg.spatialBlend;
    for (int z = 0; z < TOTAL_ZONES; ++z) p.zones[z] = kZones[z];
    return p;
}

static uint64_t ComputeProfilesStamp() {
    uint64_t hash = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        hash ^= v;
        hash *= 1099511628211ULL;
    };
    WIN32_FIND_DATAA fd{};
    HANDLE hFind = FindFirstFileA(".\\profiles\\*.ini", &fd);
    if (hFind == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        for (const char* s = fd.cFileName; *s; ++s) mix((uint64_t)(unsigned char)std::tolower((unsigned char)*s));
        mix(((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime);
        mix(((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    return hash;
}

static void LoadProfilesDir(const AppConfig& cfg, GameProfile& outDefault, std::vector<GameProfile>& outProfiles) {
    outDefault = MakeDefaultProfile(cfg);
    outProfiles.clear();

    WIN32_FIND_DATAA fd{};
    HANDLE hFind = FindFirstFileA(".\\profiles\\*.ini", &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string fullPath = std::string(".\\profiles\\") + fd.cFileName;
        if (GetPrivateProfileIntA("Profile", "Enabled", 1, fullPath.c_str()) == 0) continue;

        char buf[512]{};
        if (GetPrivateProfileStringA("Profile", "Executables", "", buf, sizeof(buf), fullPath.c_str()) <= 0) continue;
        auto exes = SplitTokensLower(buf);
        if (exes.empty()) continue;

        GameProfile p = outDefault;
        p.filePath = fullPath;
        p.exeNamesLower = std::move(exes);

        std::string stem = fd.cFileName;
        size_t dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);
        if (GetPrivateProfileStringA("Profile", "Name", stem.c_str(), buf, sizeof(buf), fullPath.c_str()) > 0) {
            std::string trimmed = TrimAscii(buf);
            p.name = trimmed.empty() ? stem : trimmed;
        } else {
            p.name = stem;
        }

        p.brightness     = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "Brightness", p.brightness), 0.05f, 1.50f);
        p.saturation     = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "Saturation", p.saturation), 0.50f, 2.50f);
        p.linearGamma    = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "Gamma", p.linearGamma), 0.70f, 2.50f);
        p.blackFloorNits = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "BlackFloorNits", p.blackFloorNits), 0.10f, 15.0f);
        p.smooth         = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "Smooth", p.smooth), 0.05f, 1.00f);
        p.trackStrength  = std::clamp(ReadIniFloat(fullPath.c_str(), "Color", "Track", p.trackStrength), 0.00f, 1.00f);

        p.enableCenter   = GetPrivateProfileIntA("Hardware", "EnableCenterSpine", p.enableCenter ? 1 : 0, fullPath.c_str()) != 0;
        p.enableBottom   = GetPrivateProfileIntA("Hardware", "EnableBottomBar", p.enableBottom ? 1 : 0, fullPath.c_str()) != 0;
        p.centerGain     = std::clamp(ReadIniFloat(fullPath.c_str(), "Hardware", "CenterGain", p.centerGain), 0.20f, 2.50f);
        p.bottomGain     = std::clamp(ReadIniFloat(fullPath.c_str(), "Hardware", "BottomGain", p.bottomGain), 0.20f, 2.50f);
        p.spatialBlend   = std::clamp(ReadIniFloat(fullPath.c_str(), "Hardware", "SpatialBlend", p.spatialBlend), 0.00f, 0.40f);

        for (int z = 0; z < TOTAL_ZONES; ++z) {
            if (GetPrivateProfileStringA("Zones", p.zones[z].name, "", buf, sizeof(buf), fullPath.c_str()) > 0) {
                float fx = 0, fy = 0, rx = 0, ry = 0, minX = 0, maxX = 0, minY = 0, maxY = 0;
                if (sscanf_s(buf, "%f,%f,%f,%f,%f,%f,%f,%f",
                             &fx, &fy, &rx, &ry, &minX, &maxX, &minY, &maxY) == 8 &&
                    rx > 0.01f && ry > 0.01f && maxX > minX && maxY > minY) {
                    p.zones[z].fx   = std::clamp(fx, 0.0f, 1.0f);
                    p.zones[z].fy   = std::clamp(fy, 0.0f, 1.0f);
                    p.zones[z].rx   = std::clamp(rx, 0.02f, 1.0f);
                    p.zones[z].ry   = std::clamp(ry, 0.02f, 1.0f);
                    p.zones[z].minX = std::clamp(minX, 0.0f, 1.0f);
                    p.zones[z].maxX = std::clamp(maxX, 0.0f, 1.0f);
                    p.zones[z].minY = std::clamp(minY, 0.0f, 1.0f);
                    p.zones[z].maxY = std::clamp(maxY, 0.0f, 1.0f);
                }
            }
        }

        for (int ri = 1; ri <= 16; ++ri) {
            char rkey[16]{};
            snprintf(rkey, sizeof(rkey), "Rect%d", ri);
            if (GetPrivateProfileStringA("Exclude", rkey, "", buf, sizeof(buf), fullPath.c_str()) > 0) {
                float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                if (sscanf_s(buf, "%f,%f,%f,%f", &x0, &y0, &x1, &y1) == 4) {
                    x0 = std::clamp(x0, 0.0f, 1.0f);
                    y0 = std::clamp(y0, 0.0f, 1.0f);
                    x1 = std::clamp(x1, 0.0f, 1.0f);
                    y1 = std::clamp(y1, 0.0f, 1.0f);
                    if (x1 > x0 && y1 > y0) {
                        p.excludes.push_back({ x0, y0, x1, y1 });
                    }
                }
            }
        }

        outProfiles.push_back(std::move(p));
    } while (FindNextFileA(hFind, &fd));

    FindClose(hFind);
}

static std::string GetForegroundExeLower() {
    HWND hwnd = GetForegroundWindow();
    if (!hwnd) return "";
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return "";
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return "";
    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    std::string out;
    if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
        const wchar_t* slash = wcsrchr(path, L'\\');
        const wchar_t* base = slash ? (slash + 1) : path;
        out = ToLowerAscii(WideToUtf8(base));
    }
    CloseHandle(hProc);
    return out;
}

static inline float MapNitsToLedLinear(float peakNits, float blackFloorNits, float sdrNits,
                                       float linearGamma, float brightness) {
    if (peakNits <= blackFloorNits) return 0.0f;
    float refNits = std::max(sdrNits, 80.0f);
    float x = (peakNits - blackFloorNits) / std::max(refNits - blackFloorNits, 60.0f);
    float out = (x <= 1.0f)
        ? (0.82f * powf(x, linearGamma))
        : (0.82f + 0.18f * (1.0f - expf(-0.48f * (x - 1.0f))));
    out = std::clamp(out * brightness, 0.0f, 1.0f);
    if (out <= 0.004f) return 0.0f;
    if (out < 0.020f) {
        float t = (out - 0.004f) / 0.016f;
        out *= t * t * (3.0f - 2.0f * t);
    }
    return out;
}

static RGBf SampleZoneFast(const CellSample* grid, const PrecomputedZone& pz,
                           bool fp16Linear, bool hdrActive, float sdrNits,
                           float blackFloorNits, float satBoost, float linearGamma,
                           float brightness, float trackStrength) {
    if (pz.invWMeanSum <= 0.0f) return { 0.0f, 0.0f, 0.0f };

    RGBf  meanNits{};
    RGBf  objNits{};
    float wObjSum = 0.0f;
    float top1 = 0.0f, top2 = 0.0f, top3 = 0.0f;

    const float nitsScale = fp16Linear ? (hdrActive ? 80.0f : sdrNits) : sdrNits;
    const float hdrThresh = std::max(sdrNits, 80.0f) * 1.15f;
    constexpr float kInv18 = 1.0f / 18.0f;

    for (const ZoneTap& tap : pz.taps) {
        const CellSample& cs = grid[tap.cellIdx];
        float rn, gn, bn, subPkNits;
        if (fp16Linear) {
            rn = cs.r * nitsScale;
            gn = cs.g * nitsScale;
            bn = cs.b * nitsScale;
            subPkNits = cs.subPeak * nitsScale;
        } else {
            // Fast gamma ~2.0 approximation for SDR BGRA8 fallback (zero powf in hot loop)
            float cr = std::clamp(cs.r, 0.0f, 1.0f);
            float cg = std::clamp(cs.g, 0.0f, 1.0f);
            float cb = std::clamp(cs.b, 0.0f, 1.0f);
            float cp = std::clamp(cs.subPeak, 0.0f, 1.0f);
            rn = cr * cr * nitsScale;
            gn = cg * cg * nitsScale;
            bn = cb * cb * nitsScale;
            subPkNits = cp * cp * nitsScale;
        }

        const float w = tap.wSpatial;
        meanNits.r += rn * w;
        meanNits.g += gn * w;
        meanNits.b += bn * w;

        float cellPk = std::max({ rn, gn, bn });
        float cellMn = std::min({ rn, gn, bn });
        float purity = (cellPk > 0.5f) ? ((cellPk - cellMn) / cellPk) : 0.0f;

        bool isHdrPeak = (subPkNits > hdrThresh);
        float subGain = (cellPk > 1.5f && subPkNits > cellPk && (isHdrPeak || purity > 0.35f))
            ? std::min(1.55f, 1.0f + 0.40f * ((subPkNits - cellPk) / (cellPk + 14.0f)))
            : 1.0f;
        float ePk = cellPk * subGain;

        float weightedPk = ePk * tap.sqrtW;
        if (weightedPk > top1)      { top3 = top2; top2 = top1; top1 = weightedPk; }
        else if (weightedPk > top2) { top3 = top2; top2 = weightedPk; }
        else if (weightedPk > top3) { top3 = weightedPk; }

        // Fast salience exponent u * sqrt(u) (= u^1.5, indistinguishable from u^1.4, zero powf!)
        float u = ePk * kInv18;
        float chromaWeight = (ePk > hdrThresh)
            ? (1.0f + 1.15f * purity)
            : (0.25f + 2.20f * purity);
        float wSal = w * (0.15f + (u * sqrtf(u)) * chromaWeight);
        objNits.r += (rn * subGain) * wSal;
        objNits.g += (gn * subGain) * wSal;
        objNits.b += (bn * subGain) * wSal;
        wObjSum   += wSal;
    }

    meanNits.r *= pz.invWMeanSum;
    meanNits.g *= pz.invWMeanSum;
    meanNits.b *= pz.invWMeanSum;

    if (wObjSum > 0.0f) {
        float invObj = 1.0f / wObjSum;
        objNits.r *= invObj;
        objNits.g *= invObj;
        objNits.b *= invObj;
    } else {
        objNits = meanNits;
    }

    float meanPk = std::max({ meanNits.r, meanNits.g, meanNits.b });
    float objPk  = std::max({ objNits.r,  objNits.g,  objNits.b });
    float confirmedObjPk = std::min(objPk, std::max(meanPk, top3 * 1.15f));
    if (objPk > 0.001f && confirmedObjPk < objPk) {
        float s = confirmedObjPk / objPk;
        objNits.r *= s; objNits.g *= s; objNits.b *= s;
        objPk = confirmedObjPk;
    }

    float contrast = (objPk > meanPk + 4.0f)
        ? std::clamp((objPk - meanPk) / (meanPk + 26.0f), 0.0f, 1.0f)
        : 0.0f;
    float blend = contrast * trackStrength;

    RGBf zNits{
        meanNits.r + (objNits.r - meanNits.r) * blend,
        meanNits.g + (objNits.g - meanNits.g) * blend,
        meanNits.b + (objNits.b - meanNits.b) * blend
    };

    float peakNits = std::max({ zNits.r, zNits.g, zNits.b });
    float targetAmp = MapNitsToLedLinear(peakNits, blackFloorNits, sdrNits, linearGamma, brightness);
    if (targetAmp <= 0.0f || peakNits <= 0.001f)
        return { 0.0f, 0.0f, 0.0f };

    RGBf c{ zNits.r / peakNits, zNits.g / peakNits, zNits.b / peakNits };
    float minC = std::min({ c.r, c.g, c.b });
    float purity = 1.0f - minC;
    if (purity > 0.10f) {
        float despill = minC * 0.90f * purity;
        c.r = std::max(0.0f, c.r - despill);
        c.g = std::max(0.0f, c.g - despill);
        c.b = std::max(0.0f, c.b - despill);
    }
    float luma = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    c.r = std::max(0.0f, luma + (c.r - luma) * satBoost);
    c.g = std::max(0.0f, luma + (c.g - luma) * satBoost);
    c.b = std::max(0.0f, luma + (c.b - luma) * satBoost);

    float postMax = std::max({ c.r, c.g, c.b });
    if (postMax <= 0.0001f) return { 0.0f, 0.0f, 0.0f };
    float scale = targetAmp / postMax;
    return {
        std::clamp(c.r * scale, 0.0f, 1.0f),
        std::clamp(c.g * scale, 0.0f, 1.0f),
        std::clamp(c.b * scale, 0.0f, 1.0f)
    };
}

// ----------------- Native WinUSB Multi-Model ENE Controller -----------------
struct EneController {
    evnia::WinUsbEneDevice usb;
    std::string            modelName = "Evnia Ambiglow";
    std::string            colorOrder = "RGB";
    TransportMode          transport = TransportMode::StaticC450;
    std::vector<uint16_t>  zoneLens{ 14, 18, 14 };
    int                    totalLeds = 46;
    int                    numControlBlocks = 3;
    uint8_t                ledCount[3]{ 14, 18, 14 };
    bool                   hasCh1 = true;
    bool                   hasCh2 = true;
    bool                   modesModified = false;
    uint8_t                chMode[3]{ 0xFF, 0xFF, 0xFF };
    int                    offStreak[3]{ 0, 0, 0 };
    uint8_t                lastZones18[18]{};
    uint8_t                lastSpine3[3]{ 0xFF, 0xFF, 0xFF };
    bool                   hasLast = false;
    std::vector<uint8_t>   lastDirectFrame;
    std::vector<uint8_t>   txDirectBuf;
    bool                   hasLastDirect = false;

    // Saved pre-takeover state for clean OSD restoration on exit
    bool                 hasSnapshot = false;
    uint8_t              savedLivingSwitch = 0x00;
    std::vector<uint8_t> savedBlocks;
    std::vector<uint8_t> savedStaticColors;

    bool IsOpen() const { return usb.IsOpen(); }

    bool WriteU8(uint32_t addr, uint8_t v) {
        return usb.WriteU8(addr, v);
    }

    bool ReadRegs(uint32_t addr, uint8_t* dst, uint32_t len) {
        return usb.ReadRegs(addr, dst, len);
    }

    bool WriteRegs(uint32_t addr, const uint8_t* src, uint32_t len) {
        return usb.WriteRegs(addr, src, len);
    }

    const char* TransportName() const {
        switch (transport) {
            case TransportMode::StaticC450:  return "static_c450";
            case TransportMode::CaptureE100: return "capture_e100";
            case TransportMode::Legacy7Zone: return "legacy_7zone";
        }
        return "static_c450";
    }

    void ResolveModelProfile(const AppConfig& cfg) {
        const auto* prof = evnia::FindEvniaModelProfile(usb.GetPid());
        modelName = prof ? prof->name : "Evnia Ambiglow (auto)";

        if (cfg.colorOrder != "auto" && evnia::IsValidColorOrder(cfg.colorOrder)) {
            colorOrder = cfg.colorOrder;
            for (char& c : colorOrder) c = (char)std::toupper((unsigned char)c);
        } else {
            colorOrder = prof ? prof->colorOrder : "RGB";
        }

        if (!cfg.direct46 || cfg.transportMode == "legacy_7zone") {
            transport = TransportMode::Legacy7Zone;
        } else if (cfg.transportMode == "static_c450") {
            transport = TransportMode::StaticC450;
        } else if (cfg.transportMode == "capture_e100") {
            transport = TransportMode::CaptureE100;
        } else {
            transport = (prof && prof->useStaticC450) ? TransportMode::StaticC450 : TransportMode::CaptureE100;
        }
    }

    void ReadTopology(const AppConfig& cfg) {
        zoneLens.clear();
        uint8_t tbl[2 + 2 * evnia::kMaxZones]{};
        if (usb.ReadRegs(evnia::kRegZoneTable, tbl, sizeof(tbl))) {
            uint16_t cnt = (uint16_t)(((uint16_t)tbl[0] << 8) | tbl[1]);
            if (cnt >= 1 && cnt <= evnia::kMaxZones) {
                uint32_t sum = 0;
                bool ok = true;
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint16_t len = (uint16_t)(((uint16_t)tbl[2 + i * 2] << 8) | tbl[3 + i * 2]);
                    if (len == 0) { ok = false; break; }
                    zoneLens.push_back(len);
                    sum += len;
                }
                if (!ok || sum == 0 || sum > evnia::kMaxDirectLeds) zoneLens.clear();
            }
        }
        if (zoneLens.empty()) {
            const auto* prof = evnia::FindEvniaModelProfile(usb.GetPid());
            if (prof) {
                for (uint8_t i = 0; i < prof->defaultZoneCount; ++i) zoneLens.push_back(prof->defaultZones[i]);
            } else {
                zoneLens = { 14, 18, 14 };
            }
        }
        totalLeds = 0;
        for (uint16_t l : zoneLens) totalLeds += (int)l;
        numControlBlocks = std::clamp((int)zoneLens.size(), 2, (int)evnia::kMaxZones);
        ledCount[0] = zoneLens.size() >= 1 ? (uint8_t)std::min<uint16_t>(zoneLens[0], 255) : 0;
        ledCount[1] = zoneLens.size() >= 2 ? (uint8_t)std::min<uint16_t>(zoneLens[1], 255) : 0;
        ledCount[2] = zoneLens.size() >= 3 ? (uint8_t)std::min<uint16_t>(zoneLens[2], 255) : 0;
        hasCh1 = (ledCount[1] > 0);
        hasCh2 = (ledCount[2] > 0);
        ResolveModelProfile(cfg);

        printf("WinUSB connected: %s | ChipId=0x%04X VID=0x%04X PID=0x%04X | Zones=[",
               modelName.c_str(), usb.GetChipId(), usb.GetVid(), usb.GetPid());
        for (size_t i = 0; i < zoneLens.size(); ++i) {
            printf("%s%u", i ? "," : "", zoneLens[i]);
        }
        printf("] (total=%d) | Transport=%s ColorOrder=%s\n", totalLeds, TransportName(), colorOrder.c_str());
    }

    void CaptureSnapshotIfNeeded() {
        if (hasSnapshot || !usb.IsOpen()) return;
        uint8_t r23 = 0x00;
        if (!usb.ReadRegs(REG_LIVING_SWITCH, &r23, 1)) return;
        std::vector<uint8_t> blocks((size_t)numControlBlocks * evnia::kControlBlockSize, 0);
        if (!usb.ReadRegs(evnia::kRegControlBase, blocks.data(), (uint32_t)blocks.size())) return;
        // Skip overwriting snapshot if blocks were left in capture mode by a crashed session
        bool wasCaptured = false;
        for (size_t off = 0; off + evnia::kControlBlockSize <= blocks.size(); off += evnia::kControlBlockSize) {
            if (blocks[off] == 0x01) wasCaptured = true;
        }
        if (wasCaptured) return;
        savedLivingSwitch = r23;
        savedBlocks = std::move(blocks);
        if (transport == TransportMode::StaticC450 && totalLeds > 0) {
            savedStaticColors.assign((size_t)totalLeds * 3, 0);
            if (!usb.ReadRegs(REG_DIRECT_46LED, savedStaticColors.data(), (uint32_t)savedStaticColors.size())) {
                savedStaticColors.clear();
            }
        }
        hasSnapshot = true;
    }

    bool Open(const AppConfig& cfg, int attempts = 6) {
        CloseHandleOnly();
        for (int attempt = 0; attempt < attempts; ++attempt) {
            if (usb.Open(cfg.usbPid)) break;
            Sleep(120);
        }
        if (!usb.IsOpen()) {
            printf("ERROR: No compatible Philips Evnia WinUSB device (VID 0x0CF2) found (err=%lu).\n",
                   usb.GetLastErrorCode());
            printf("Make sure the monitor's USB upstream cable is connected and Evnia Precision Center is closed.\n");
            return false;
        }
        ReadTopology(cfg);
        CaptureSnapshotIfNeeded();
        return true;
    }

    void CloseHandleOnly() {
        usb.Close();
        hasLast = false;
        hasLastDirect = false;
        offStreak[0] = offStreak[1] = offStreak[2] = 0;
    }

    bool ReopenQuiet(const AppConfig& cfg) {
        CloseHandleOnly();
        if (!usb.Open(cfg.usbPid)) return false;
        uint8_t dummy[8]{};
        if (!usb.ReadRegs(evnia::kRegZoneTable, dummy, 8)) {
            CloseHandleOnly();
            return false;
        }
        ReadTopology(cfg);
        CaptureSnapshotIfNeeded();
        return true;
    }

    void WaitApplyClear(int maxMs = 24) {
        const uint32_t sz = (uint32_t)numControlBlocks * evnia::kControlBlockSize;
        std::vector<uint8_t> buf(sz, 0);
        for (int t = 0; t < maxMs; t += 2) {
            if (usb.ReadRegs(evnia::kRegControlBase, buf.data(), sz)) {
                bool busy = false;
                for (int b = 0; b < numControlBlocks; ++b) {
                    if (buf[(size_t)b * evnia::kControlBlockSize + 0x0F] != 0) { busy = true; break; }
                }
                if (!busy) return;
            }
            Sleep(2);
        }
    }

    bool ReadModesAndApplyFlags(uint8_t& r23, uint8_t fm[3], uint8_t applyBusy[3]) {
        if (!usb.IsOpen()) return false;
        bool ok23 = usb.ReadRegs(REG_LIVING_SWITCH, &r23, 1);
        uint8_t buf48[48]{};
        if (usb.ReadRegs(evnia::kRegControlBase, buf48, 48)) {
            for (int c = 0; c < 3; ++c) {
                if (c < numControlBlocks) {
                    fm[c]        = (transport == TransportMode::CaptureE100) ? buf48[c * 16 + 0x00] : buf48[c * 16 + 0x01];
                    applyBusy[c] = buf48[c * 16 + 0x0F];
                } else {
                    fm[c] = (transport == TransportMode::CaptureE100) ? 0x01 : 0x01;
                    applyBusy[c] = 0;
                }
            }
            return ok23;
        }
        return false;
    }

    bool InitUsbControl() {
        if (!usb.IsOpen()) return false;
        if (!WriteU8(REG_LIVING_SWITCH, 0x04)) {
            printf("ERROR: Failed to write 0x0023=0x04\n");
            return false;
        }
        uint8_t zero18[18]{};
        usb.WriteRegs(REG_FOLLOW_ZONES6, zero18, 18);
        usb.WriteRegs(REG_STATIC_CH0_RGB, zero18, 12);
        WriteU8(0xE05F, 0x00);

        for (int c = 0; c < numControlBlocks && c < 3; ++c) {
            uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
            WriteU8(base + 0x00, 0x00);
            WriteU8(base + 0x01, 0x00);
            WriteU8(base + 0x02, 0x00);
            WriteU8(base + 0x03, 0x00);
            WriteU8(base + 0x09, 0x00);
            WriteU8(base + 0x0F, 0x01);
            chMode[c] = 0x00;
        }
        WaitApplyClear(28);
        memset(lastZones18, 0, sizeof(lastZones18));
        memset(lastSpine3, 0, sizeof(lastSpine3));
        offStreak[0] = offStreak[1] = offStreak[2] = 0;
        hasLast = false;
        modesModified = true;
        printf("ENE MCU initialized (legacy 7-zone Mode 0x0B + Ch1 Mode 0x01).\n");
        return true;
    }

    bool WriteZonesFrame(const uint8_t zones6RGB[18], const uint8_t spineRGB[3],
                         bool enableCenter, bool enableBottom, bool mirrorHoriz,
                         int applyDeltaThresh, const uint8_t applyBusy[3], bool forceWrite) {
        if (!usb.IsOpen()) return false;
        const bool useCh1 = enableCenter && hasCh1;
        const bool useCh2 = enableBottom && hasCh2;

        uint8_t z18[18];
        if (mirrorHoriz) {
            memcpy(z18 +  0, zones6RGB +  6, 3);
            memcpy(z18 +  3, zones6RGB +  3, 3);
            memcpy(z18 +  6, zones6RGB +  0, 3);
            memcpy(z18 +  9, zones6RGB + 15, 3);
            memcpy(z18 + 12, zones6RGB + 12, 3);
            memcpy(z18 + 15, zones6RGB +  9, 3);
        } else {
            memcpy(z18, zones6RGB, 18);
        }

        uint8_t sp3[3] = {
            useCh1 ? spineRGB[0] : (uint8_t)0,
            useCh1 ? spineRGB[1] : (uint8_t)0,
            useCh1 ? spineRGB[2] : (uint8_t)0
        };

        uint8_t pkCh0 = 0;
        for (int z : { 0, 1, 2, 3, 5 }) {
            pkCh0 = std::max({ pkCh0, z18[z * 3 + 0], z18[z * 3 + 1], z18[z * 3 + 2] });
        }
        uint8_t pkCh1 = std::max({ sp3[0], sp3[1], sp3[2] });
        uint8_t pkCh2 = 0;
        if (useCh2) {
            for (int z : { 3, 4, 5 }) {
                pkCh2 = std::max({ pkCh2, z18[z * 3 + 0], z18[z * 3 + 1], z18[z * 3 + 2] });
            }
        }

        const uint8_t pkCh[3] = { pkCh0, pkCh1, pkCh2 };
        const uint8_t onMode[3] = { 0x0B, 0x01, 0x0B };
        uint8_t wantMode[3]{};
        for (int c = 0; c < 3; ++c) {
            if (chMode[c] == 0x00) {
                offStreak[c] = 0;
                wantMode[c] = (pkCh[c] >= 5 || (forceWrite && pkCh[c] > 0)) ? onMode[c] : (uint8_t)0x00;
            } else {
                if (pkCh[c] == 0) {
                    ++offStreak[c];
                    wantMode[c] = (offStreak[c] >= 10 || forceWrite) ? (uint8_t)0x00 : onMode[c];
                } else {
                    offStreak[c] = 0;
                    wantMode[c] = onMode[c];
                }
            }
        }

        bool zonesChanged = !hasLast || forceWrite || (memcmp(z18, lastZones18, 18) != 0);
        bool spineChanged = !hasLast || forceWrite || (memcmp(sp3, lastSpine3, 3) != 0);
        bool modeChanged  = (chMode[0] != wantMode[0] || chMode[1] != wantMode[1] || chMode[2] != wantMode[2]);
        if (!zonesChanged && !spineChanged && !modeChanged) return true;

        bool ok = true;
        int maxDeltaCh0 = 0, maxDeltaCh2 = 0;
        if (zonesChanged) {
            for (int z : { 0, 1, 2, 3, 5 }) {
                for (int k = 0; k < 3; ++k)
                    maxDeltaCh0 = std::max(maxDeltaCh0, std::abs((int)z18[z * 3 + k] - (int)lastZones18[z * 3 + k]));
            }
            for (int z : { 3, 4, 5 }) {
                for (int k = 0; k < 3; ++k)
                    maxDeltaCh2 = std::max(maxDeltaCh2, std::abs((int)z18[z * 3 + k] - (int)lastZones18[z * 3 + k]));
            }
            if (!usb.WriteRegs(REG_FOLLOW_ZONES6, z18, 18)) ok = false;
            memcpy(lastZones18, z18, 18);
        }

        if (wantMode[0] == 0x0B && chMode[0] == 0x0B && (forceWrite || maxDeltaCh0 >= applyDeltaThresh) && applyBusy[0] == 0) {
            if (!WriteU8(0xE02F, 0x01)) ok = false;
        }
        if (wantMode[2] == 0x0B && chMode[2] == 0x0B && (forceWrite || maxDeltaCh2 >= applyDeltaThresh) && applyBusy[2] == 0) {
            if (!WriteU8(0xE04F, 0x01)) ok = false;
        }

        int spineDelta = std::max({
            std::abs((int)sp3[0] - (int)lastSpine3[0]),
            std::abs((int)sp3[1] - (int)lastSpine3[1]),
            std::abs((int)sp3[2] - (int)lastSpine3[2])
        });
        int spineThresh = std::max(1, applyDeltaThresh - 1);
        bool needSpineCommit = (wantMode[1] == 0x01) &&
            (!hasLast || forceWrite || chMode[1] != 0x01 || spineDelta >= spineThresh ||
             (pkCh1 > 0 && (lastSpine3[0] | lastSpine3[1] | lastSpine3[2]) == 0));

        if (needSpineCommit && (applyBusy[1] == 0 || forceWrite || chMode[1] != 0x01)) {
            if (!usb.WriteRegs(REG_STATIC_CH1_RGB, sp3, 3)) ok = false;
            memcpy(lastSpine3, sp3, 3);
            if (chMode[1] == 0x01) {
                if (!WriteU8(0xE03F, 0x01)) ok = false;
            }
        } else if (wantMode[1] == 0x00) {
            memset(lastSpine3, 0, 3);
        }

        bool switched0or2 = false;
        for (int c = 0; c < numControlBlocks && c < 3; ++c) {
            if (chMode[c] != wantMode[c]) {
                uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                if (!WriteU8(base + 0x00, 0x00)) ok = false;
                if (!WriteU8(base + 0x01, wantMode[c])) ok = false;
                if (!WriteU8(base + 0x09, 0x00)) ok = false;
                if (!WriteU8(base + 0x0F, 0x01)) ok = false;
                chMode[c] = wantMode[c];
                if (c != 1) switched0or2 = true;
            }
        }
        if (switched0or2) {
            WaitApplyClear(20);
            usb.WriteRegs(REG_FOLLOW_ZONES6, z18, 18);
        }

        hasLast = true;
        return ok;
    }

    bool InitUsbControlDirect() {
        if (!usb.IsOpen()) return false;
        if (transport == TransportMode::CaptureE100) {
            static const uint8_t kCapBlock[16] = {
                0x01, 0x00, 0x02, 0x04, 0x00, 0x05, 0x00, 0x00,
                0x00, 0x02, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x01
            };
            bool ok = true;
            for (int c = 0; c < numControlBlocks; ++c) {
                uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                for (int b = 0; b < 16; ++b) {
                    if (!WriteU8(base + (uint32_t)b, kCapBlock[b])) ok = false;
                }
                if (c < 3) chMode[c] = 0x01;
            }
            WaitApplyClear(40);
            std::vector<uint8_t> zeroBuf((size_t)totalLeds * 3, 0);
            usb.WriteRegs(REG_CAPTURE_FRAME, zeroBuf.data(), (uint32_t)zeroBuf.size());
            lastDirectFrame.assign(zeroBuf.size(), 0);
            hasLastDirect = false;
            modesModified = true;
            printf("ENE MCU initialized (WinUSB | %d-LED Direct 0xE100 Capture Mode, ColorOrder=%s).\n",
                   totalLeds, colorOrder.c_str());
            return ok;
        }

        // StaticC450 path (default for 34M2C8600 / 0xA201)
        if (!WriteU8(REG_LIVING_SWITCH, 0x04)) {
            printf("ERROR: Failed to write 0x0023=0x04\n");
            return false;
        }
        WriteU8(0xE05F, 0x00);
        std::vector<uint8_t> zeroBuf((size_t)std::max(totalLeds, 12) * 3, 0);
        usb.WriteRegs(REG_STATIC_CH0_RGB, zeroBuf.data(), 12);
        usb.WriteRegs(REG_DIRECT_46LED, zeroBuf.data(), (uint32_t)totalLeds * 3);

        for (int c = 0; c < numControlBlocks; ++c) {
            uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
            WriteU8(base + 0x00, 0x00);
            WriteU8(base + 0x01, 0x01); // Static mode (0xC450 host buffer)
            WriteU8(base + 0x02, 0x02);
            WriteU8(base + 0x03, 0x00);
            WriteU8(base + 0x05, 0x05);
            WriteU8(base + 0x09, 0x00);
            WriteU8(base + 0x0F, 0x01);
            if (c < 3) chMode[c] = 0x01;
        }
        WaitApplyClear(40);
        usb.WriteRegs(REG_DIRECT_46LED, zeroBuf.data(), (uint32_t)totalLeds * 3);
        lastDirectFrame.assign((size_t)totalLeds * 3, 0);
        hasLastDirect = false;
        modesModified = true;
        printf("ENE MCU initialized (WinUSB | %d-LED Direct 0xC450 Static Mode 0x01, ColorOrder=%s).\n",
               totalLeds, colorOrder.c_str());
        return true;
    }

    bool WriteDirectFrame(const uint8_t* rgb, uint32_t byteLen, bool forceWrite) {
        if (!usb.IsOpen() || !rgb || byteLen == 0) return false;
        if (!forceWrite && hasLastDirect && lastDirectFrame.size() == byteLen &&
            memcmp(rgb, lastDirectFrame.data(), byteLen) == 0) {
            return true;
        }
        txDirectBuf.assign(rgb, rgb + byteLen);
        evnia::ApplyColorOrder(txDirectBuf.data(), byteLen, colorOrder);
        uint32_t targetAddr = (transport == TransportMode::CaptureE100) ? REG_CAPTURE_FRAME : REG_DIRECT_46LED;
        bool ok = usb.WriteRegs(targetAddr, txDirectBuf.data(), byteLen);
        if (ok) {
            lastDirectFrame.assign(rgb, rgb + byteLen);
            hasLastDirect = true;
        }
        return ok;
    }

    bool ReadDirectFrame(uint8_t* outRgb, uint32_t byteLen) {
        if (!usb.IsOpen() || !outRgb || byteLen == 0) return false;
        uint32_t targetAddr = (transport == TransportMode::CaptureE100) ? REG_CAPTURE_FRAME : REG_DIRECT_46LED;
        return usb.ReadRegs(targetAddr, outRgb, byteLen);
    }

    bool ReadHwState(uint8_t& r23, uint8_t& r26, uint8_t m3[3], uint8_t e900TL[3], uint8_t e906TR[3], uint8_t e983VC[3]) {
        if (!usb.IsOpen()) return false;
        uint8_t r20[8]{}, z18[18]{}, buf48[48]{};
        bool ok0 = usb.ReadRegs(0x0020, r20, 8);
        bool okM = usb.ReadRegs(evnia::kRegControlBase, buf48, 48);
        if (okM) {
            m3[0] = buf48[0x01];
            m3[1] = buf48[0x11];
            m3[2] = buf48[0x21];
        }
        bool ok4 = usb.ReadRegs(REG_FOLLOW_ZONES6, z18, 18);
        bool ok5 = usb.ReadRegs(REG_STATIC_CH1_RGB, e983VC, 3);
        r23 = r20[3];
        r26 = r20[6];
        memcpy(e900TL, z18 + 0, 3);
        memcpy(e906TR, z18 + 6, 3);
        return ok0 && okM && ok4 && ok5;
    }

    void ParkLedsOffKeepOpen() {
        if (!usb.IsOpen()) return;
        std::vector<uint8_t> zeroBuf((size_t)std::max(totalLeds, 18) * 3, 0);
        if (transport == TransportMode::CaptureE100) {
            static const uint8_t kCapBlock[16] = {
                0x01, 0x00, 0x02, 0x04, 0x00, 0x05, 0x00, 0x00,
                0x00, 0x02, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x01
            };
            for (int c = 0; c < numControlBlocks; ++c) {
                uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                for (int b = 0; b < 16; ++b) WriteU8(base + (uint32_t)b, kCapBlock[b]);
                if (c < 3) chMode[c] = 0x01;
            }
            WaitApplyClear(28);
            usb.WriteRegs(REG_CAPTURE_FRAME, zeroBuf.data(), (uint32_t)totalLeds * 3);
        } else {
            WriteU8(REG_LIVING_SWITCH, 0x04);
            usb.WriteRegs(REG_DIRECT_46LED, zeroBuf.data(), (uint32_t)totalLeds * 3);
            usb.WriteRegs(REG_FOLLOW_ZONES6, zeroBuf.data(), 18);
            usb.WriteRegs(REG_STATIC_CH0_RGB, zeroBuf.data(), 12);
            for (int c = 0; c < numControlBlocks; ++c) {
                uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                WriteU8(base + 0x00, 0x00);
                WriteU8(base + 0x01, 0x00); // LEDOFF
                WriteU8(base + 0x09, 0x00);
                WriteU8(base + 0x0F, 0x01); // APPLY
                if (c < 3) chMode[c] = 0x00;
            }
            WaitApplyClear(28);
        }
        memset(lastZones18, 0, sizeof(lastZones18));
        memset(lastSpine3, 0, sizeof(lastSpine3));
        lastDirectFrame.assign((size_t)totalLeds * 3, 0);
        offStreak[0] = offStreak[1] = offStreak[2] = 0;
        hasLast = false;
        hasLastDirect = false;
        modesModified = true;
    }

    void ParkLedsOffAndClose() {
        if (usb.IsOpen()) {
            std::vector<uint8_t> zeroBuf((size_t)std::max(totalLeds, 18) * 3, 0);
            if (transport == TransportMode::CaptureE100) {
                usb.WriteRegs(REG_CAPTURE_FRAME, zeroBuf.data(), (uint32_t)totalLeds * 3);
            } else {
                usb.WriteRegs(REG_DIRECT_46LED, zeroBuf.data(), (uint32_t)totalLeds * 3);
                usb.WriteRegs(REG_FOLLOW_ZONES6, zeroBuf.data(), 18);
            }
            for (int c = 0; c < numControlBlocks; ++c) {
                uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                WriteU8(base + 0x00, 0x00);
                WriteU8(base + 0x01, 0x00);
                WriteU8(base + 0x0F, 0x01);
            }
            WaitApplyClear(25);
            usb.Close();
        }
    }

    void RestoreSnapshotAndClose() {
        if (usb.IsOpen()) {
            if (hasSnapshot && !savedBlocks.empty()) {
                if (!savedStaticColors.empty()) {
                    usb.WriteRegs(REG_DIRECT_46LED, savedStaticColors.data(), (uint32_t)savedStaticColors.size());
                }
                for (size_t off = 0; off + evnia::kControlBlockSize <= savedBlocks.size(); off += evnia::kControlBlockSize) {
                    uint32_t base = evnia::kRegControlBase + (uint32_t)off;
                    for (uint32_t b = 0; b < 15; ++b) {
                        WriteU8(base + b, (b == 0) ? 0x00 : savedBlocks[off + b]);
                    }
                    WriteU8(base + 0x0F, 0x01);
                }
                WaitApplyClear(30);
                WriteU8(REG_LIVING_SWITCH, savedLivingSwitch);
                printf("Restored previous OSD Ambiglow snapshot (%d control block(s), 0x0023=0x%02X).\n",
                       numControlBlocks, savedLivingSwitch);
            } else if (modesModified) {
                const uint8_t restoreModes[3] = { 0x0B, 0x00, 0x0B };
                for (int c = 0; c < numControlBlocks && c < 3; ++c) {
                    uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                    WriteU8(base + 0x00, 0x00);
                    WriteU8(base + 0x01, restoreModes[c]);
                    WriteU8(base + 0x0F, 0x01);
                }
                WaitApplyClear(25);
                WriteU8(REG_LIVING_SWITCH, 0x00);
                printf("Restored default FollowVideo channel modes (0x0023=0x00).\n");
            }
            usb.Close();
        }
    }
};

// ----------------- DXGI Desktop Duplication Fallback (Double-Buffered Non-Blocking) -----------------
struct DxgiCapture {
    ComPtr<ID3D11Device>           dev;
    ComPtr<ID3D11DeviceContext>    ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D>        smallTex;
    ComPtr<ID3D11Texture2D>        stageTex[2];
    ComPtr<ID3D11RenderTargetView> smallRTV;
    ComPtr<ID3D11VertexShader>     vs;
    ComPtr<ID3D11PixelShader>      ps;
    ComPtr<ID3D11SamplerState>     smp;
    ComPtr<ID3D11Buffer>           gridCB;
    int                            gridW = 96;
    int                            gridH = 40;
    int                            writeIdx = 0;
    bool                           pending[2] = { false, false };
    bool                           deliveredFirstFrame = false;
    DXGI_FORMAT                    capFormat = DXGI_FORMAT_UNKNOWN;
    bool                           isHDR = false;

    bool Init(HMONITOR targetMonitor, const char* hlslSource, int gW, int gH) {
        Reset();
        gridW = gW;
        gridH = gH;
        D3D_FEATURE_LEVEL fl{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) { printf("DXGI: D3D11CreateDevice failed: 0x%08lX\n", hr); return false; }

        ComPtr<IDXGIDevice> dxgiDev;
        dev.As(&dxgiDev);
        ComPtr<IDXGIAdapter> adapter;
        dxgiDev->GetAdapter(&adapter);

        ComPtr<IDXGIOutput> chosen;
        for (UINT oi = 0; ; ++oi) {
            ComPtr<IDXGIOutput> out;
            if (adapter->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            out->GetDesc(&desc);
            if (!desc.AttachedToDesktop) continue;
            if (targetMonitor && desc.Monitor == targetMonitor) {
                chosen = out;
                break;
            }
            if (!chosen) chosen = out;
        }
        if (!chosen) { printf("DXGI: No active output found.\n"); return false; }

        ComPtr<IDXGIOutput5> out5;
        if (SUCCEEDED(chosen.As(&out5))) {
            const DXGI_FORMAT hdrFmt[] = { DXGI_FORMAT_R16G16B16A16_FLOAT };
            hr = out5->DuplicateOutput1(dev.Get(), 0, 1, hdrFmt, &dup);
            if (FAILED(hr) || !dup) {
                const DXGI_FORMAT sdrFmt[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                hr = out5->DuplicateOutput1(dev.Get(), 0, 1, sdrFmt, &dup);
            }
        }
        if (!dup) {
            ComPtr<IDXGIOutput1> out1;
            if (SUCCEEDED(chosen.As(&out1)))
                hr = out1->DuplicateOutput(dev.Get(), &dup);
        }
        if (FAILED(hr) || !dup) {
            printf("DXGI: DuplicateOutput1 failed: 0x%08lX\n", hr);
            return false;
        }

        ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        hr = D3DCompile(hlslSource, strlen(hlslSource), nullptr, nullptr, nullptr,
                        "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob);
        if (FAILED(hr)) { printf("DXGI: VS compile failed.\n"); return false; }
        hr = D3DCompile(hlslSource, strlen(hlslSource), nullptr, nullptr, nullptr,
                        "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob);
        if (FAILED(hr)) { printf("DXGI: PS compile failed.\n"); return false; }

        dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &smp);

        float cbData[4] = { 1.0f / (float)gridW, 1.0f / (float)gridH, 0.0f, 0.0f };
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(cbData);
        cbd.Usage = D3D11_USAGE_IMMUTABLE;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA initData{ cbData, 0, 0 };
        dev->CreateBuffer(&cbd, &initData, &gridCB);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = gridW;
        td.Height = gridH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        dev->CreateTexture2D(&td, nullptr, &smallTex);
        dev->CreateRenderTargetView(smallTex.Get(), nullptr, &smallRTV);

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&td, nullptr, &stageTex[0]);
        dev->CreateTexture2D(&td, nullptr, &stageTex[1]);

        DXGI_OUTDUPL_DESC dd{};
        dup->GetDesc(&dd);
        printf("DXGI DuplicateOutput1 ready: %ux%u -> %dx%d FP16 grid (double-buffered DO_NOT_WAIT)\n",
               dd.ModeDesc.Width, dd.ModeDesc.Height, gridW, gridH);
        return true;
    }

    void Reset() {
        writeIdx = 0;
        pending[0] = pending[1] = false;
        deliveredFirstFrame = false;
        dup.Reset(); gridCB.Reset();
        smallRTV.Reset(); smallTex.Reset();
        stageTex[0].Reset(); stageTex[1].Reset();
        smp.Reset(); ps.Reset(); vs.Reset(); ctx.Reset(); dev.Reset();
        capFormat = DXGI_FORMAT_UNKNOWN;
    }

    bool TryMapSlot(int slot, bool allowBlocking, CellSample* outGrid, const float* fp16Lut) {
        if (!pending[slot] || !stageTex[slot]) return false;
        D3D11_MAPPED_SUBRESOURCE map{};
        UINT mapFlags = allowBlocking ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT;
        HRESULT hr = ctx->Map(stageTex[slot].Get(), 0, D3D11_MAP_READ, mapFlags, &map);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        if (FAILED(hr)) { pending[slot] = false; return false; }
        for (int y = 0; y < gridH; ++y) {
            const uint16_t* row = (const uint16_t*)((const uint8_t*)map.pData + y * map.RowPitch);
            CellSample* dstRow = outGrid + y * gridW;
            for (int x = 0; x < gridW; ++x) {
                dstRow[x].r       = fp16Lut[row[x * 4 + 0]];
                dstRow[x].g       = fp16Lut[row[x * 4 + 1]];
                dstRow[x].b       = fp16Lut[row[x * 4 + 2]];
                dstRow[x].subPeak = fp16Lut[row[x * 4 + 3]];
            }
        }
        ctx->Unmap(stageTex[slot].Get(), 0);
        pending[slot] = false;
        deliveredFirstFrame = true;
        return true;
    }

    int CaptureGrid(CellSample* outGrid, const float* fp16Lut, UINT timeoutMs) {
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(timeoutMs, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            int prev = 1 - writeIdx;
            if (TryMapSlot(prev, false, outGrid, fp16Lut)) return 1;
            if (TryMapSlot(writeIdx, false, outGrid, fp16Lut)) return 1;
            return 0;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || FAILED(hr)) return -1;

        ComPtr<ID3D11Texture2D> frameTex;
        res.As(&frameTex);
        if (!frameTex) { dup->ReleaseFrame(); return 0; }

        D3D11_TEXTURE2D_DESC fdesc{};
        frameTex->GetDesc(&fdesc);
        if (fdesc.Format != capFormat) {
            capFormat = fdesc.Format;
            isHDR = (capFormat == DXGI_FORMAT_R16G16B16A16_FLOAT);
            printf("DXGI active format: %s (fmt=%u, %ux%u)\n",
                   isHDR ? "FP16 (HDR scRGB)" : "BGRA8 (SDR)", (unsigned)capFormat, fdesc.Width, fdesc.Height);
        }

        ComPtr<ID3D11ShaderResourceView> srv;
        bool copied = false;
        if (SUCCEEDED(dev->CreateShaderResourceView(frameTex.Get(), nullptr, &srv)) && srv) {
            D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)gridW, (float)gridH, 0.0f, 1.0f };
            ID3D11RenderTargetView* rtv = smallRTV.Get();
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->IASetInputLayout(nullptr);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11Buffer* cbs[] = { gridCB.Get() };
            ctx->PSSetConstantBuffers(0, 1, cbs);
            ID3D11ShaderResourceView* srvs[] = { srv.Get() };
            ID3D11SamplerState* smps[] = { smp.Get() };
            ctx->PSSetShaderResources(0, 1, srvs);
            ctx->PSSetSamplers(0, 1, smps);
            ctx->Draw(3, 0);

            ID3D11ShaderResourceView* nullSrv[] = { nullptr };
            ctx->PSSetShaderResources(0, 1, nullSrv);
            ctx->CopyResource(stageTex[writeIdx].Get(), smallTex.Get());
            pending[writeIdx] = true;
            copied = true;
        }
        dup->ReleaseFrame();

        int prev = 1 - writeIdx;
        if (copied) {
            if (pending[prev] && TryMapSlot(prev, false, outGrid, fp16Lut)) {
                writeIdx = prev;
                return 1;
            }
            if (TryMapSlot(writeIdx, !deliveredFirstFrame, outGrid, fp16Lut)) {
                return 1;
            }
            writeIdx = prev;
            return 0;
        }
        if (TryMapSlot(prev, false, outGrid, fp16Lut)) return 1;
        if (TryMapSlot(writeIdx, false, outGrid, fp16Lut)) return 1;
        return 0;
    }
};

static void PrintUsage() {
    printf("HdrAmbiglow.exe v5.0.1 (reads hdr_ambiglow.ini + profiles\\*.ini)\n");
    printf("Options:\n");
    printf("  --console            Show live stats console window\n");
    printf("  --capture wgc|dxgi   Capture backend (default from INI: wgc)\n");
    printf("  --fps N              Override refresh-rate subdivision (0 = auto)\n");
    printf("  --brightness F       Brightness multiplier (0.05..1.50)\n");
    printf("  --saturation F       Saturation boost (0.50..2.50)\n");
    printf("  --gamma F            Linear luminance gamma (0.70..2.50)\n");
    printf("  --smooth F           Temporal smoothing (0.05..1.00)\n");
    printf("  --track F            Highlight tracking strength (0.00..1.00)\n");
    printf("  --direct46           Enable full per-LED direct engine (default from INI)\n");
    printf("  --legacy-7zone       Fallback to legacy 7-zone Mode 0x0B engine\n");
    printf("  --transport MODE     auto | static_c450 | capture_e100 | legacy_7zone\n");
    printf("  --color-order ORD    auto | RGB | RBG | GRB | GBR | BRG | BGR\n");
    printf("  --pid HEX            Override USB PID (e.g. 0xA201; 0 = auto)\n");
    printf("  --center-gain F      Centre spine gain multiplier (0.20..2.50)\n");
    printf("  --bottom-gain F      Bottom bar gain multiplier (0.20..2.50)\n");
    printf("  --spatial-blend F    Strip-local neighbor blend (0.00..0.40)\n");
    printf("  --no-center          Disable vertical centre spine\n");
    printf("  --no-bottom          Disable bottom underside bar\n");
    printf("  --no-mirror          Disable L<->R horizontal mirroring (legacy 7-zone)\n");
    printf("  --no-power-guard     Disable VCP 0xD6 OLED pixel-refresh / panel-standby guard\n");
    printf("  --no-osd-restore     Park LEDs black on exit instead of restoring OSD snapshot\n");
    printf("  --frames N           Run N frames then exit (smoke test)\n");
    printf("  --test-zones | --test-split | --test-sweep | --test-46 | --test-46-grad | --test-solid R,G,B\n");
    printf("  --stop | --restore\n");
}

int main(int argc, char** argv) {
    SetWorkingDirToExe();
    InitFp16Lut();

    bool wantConsole  = false;
    bool showHelp     = false;
    bool noOsdRestore = false;
    bool testZones    = false;
    bool testSplit    = false;
    bool testSweep    = false;
    bool test46       = false;
    bool test46Grad   = false;
    bool testSolid    = false;
    int  solidR = 255, solidG = 0, solidB = 0;
    bool restoreOnly  = false;
    bool stopOnly     = false;
    int  maxFrames    = 0;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--console") wantConsole = true;
        else if (a == "--help" || a == "-h") { showHelp = true; wantConsole = true; }
        else if (a == "--restore") { restoreOnly = true; wantConsole = true; }
        else if (a == "--stop")    { stopOnly = true;    wantConsole = true; }
        else if (a == "--test-zones" || a == "--test-split" || a == "--test-sweep" || a == "--test-46" || a == "--test-46-grad" || a == "--test-solid") wantConsole = true;
    }

    SetupConsoleIfNeeded(wantConsole);
    if (showHelp) {
        PrintUsage();
        return 0;
    }

    AppConfig cfg;
    LoadConfigFromIni(cfg, ".\\hdr_ambiglow.ini");

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--fps" && i + 1 < argc)             cfg.fps = std::clamp(std::stoi(argv[++i]), 0, 60);
        else if (a == "--frames" && i + 1 < argc)     maxFrames = std::max(0, std::stoi(argv[++i]));
        else if (a == "--brightness" && i + 1 < argc) cfg.brightness = std::clamp(std::stof(argv[++i]), 0.05f, 1.50f);
        else if (a == "--saturation" && i + 1 < argc) cfg.saturation = std::clamp(std::stof(argv[++i]), 0.50f, 2.50f);
        else if (a == "--gamma" && i + 1 < argc)      cfg.linearGamma = std::clamp(std::stof(argv[++i]), 0.70f, 2.50f);
        else if (a == "--smooth" && i + 1 < argc)     cfg.smooth = std::clamp(std::stof(argv[++i]), 0.05f, 1.00f);
        else if (a == "--track" && i + 1 < argc)      cfg.trackStrength = std::clamp(std::stof(argv[++i]), 0.00f, 1.00f);
        else if (a == "--capture" && i + 1 < argc)    cfg.captureBackend = ToLowerAscii(argv[++i]);
        else if (a == "--mode" && i + 1 < argc)       { ++i; }
        else if (a == "--order" && i + 1 < argc)      { ++i; }
        else if (a == "--direct46")                   cfg.direct46 = true;
        else if (a == "--legacy-7zone")               { cfg.direct46 = false; cfg.transportMode = "legacy_7zone"; }
        else if (a == "--transport" && i + 1 < argc)  cfg.transportMode = ToLowerAscii(argv[++i]);
        else if (a == "--color-order" && i + 1 < argc) cfg.colorOrder = argv[++i];
        else if (a == "--pid" && i + 1 < argc)        cfg.usbPid = (uint16_t)strtoul(argv[++i], nullptr, 0);
        else if (a == "--center-gain" && i + 1 < argc) cfg.centerGain = std::clamp(std::stof(argv[++i]), 0.20f, 2.50f);
        else if (a == "--bottom-gain" && i + 1 < argc) cfg.bottomGain = std::clamp(std::stof(argv[++i]), 0.20f, 2.50f);
        else if (a == "--spatial-blend" && i + 1 < argc) cfg.spatialBlend = std::clamp(std::stof(argv[++i]), 0.00f, 0.40f);
        else if (a == "--no-center")                  cfg.enableCenter = false;
        else if (a == "--no-bottom")                  cfg.enableBottom = false;
        else if (a == "--no-mirror")                  cfg.mirrorHorizontal = false;
        else if (a == "--no-ddc")                     {}
        else if (a == "--no-power-guard")             cfg.panelPowerGuard = false;
        else if (a == "--no-osd-restore")             noOsdRestore = true;
        else if (a == "--test-zones")                 testZones = true;
        else if (a == "--test-split")                 testSplit = true;
        else if (a == "--test-sweep")                 testSweep = true;
        else if (a == "--test-46")                    test46 = true;
        else if (a == "--test-46-grad")               test46Grad = true;
        else if (a == "--test-solid" && i + 1 < argc) {
            testSolid = true;
            sscanf_s(argv[++i], "%d,%d,%d", &solidR, &solidG, &solidB);
            solidR = std::clamp(solidR, 0, 255);
            solidG = std::clamp(solidG, 0, 255);
            solidB = std::clamp(solidB, 0, 255);
        }
    }

    const bool isTestMode = (testSolid || testZones || testSplit || testSweep || test46 || test46Grad);
    const bool isDaemonMode = (!isTestMode && !restoreOnly && !stopOnly && maxFrames == 0);
    const auto processStart = std::chrono::steady_clock::now();

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetProcessShutdownParameters(0x3FF, 0);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    HANDLE hInstMutex = AcquireSingleInstanceAndStopPrevious();
    if (stopOnly) {
        if (hInstMutex) { ReleaseMutex(hInstMutex); CloseHandle(hInstMutex); }
        printf("Stopped running HdrAmbiglow.exe instance cleanly.\n");
        return 0;
    }

    SECURITY_ATTRIBUTES sa{};
    SECURITY_DESCRIPTOR sd{};
    InitWorldSecurityAttr(sa, sd);
    HANDLE hStopEvt = CreateEventA(&sa, TRUE, FALSE, kStopEventName);
    if (hStopEvt) ResetEvent(hStopEvt);
    g_hWakeEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_hShutdownDoneEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);

    HANDLE hMsgReady = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    std::thread msgThread(RunMessageThread, hMsgReady);
    if (hMsgReady) { WaitForSingleObject(hMsgReady, 500); CloseHandle(hMsgReady); }

    auto shouldContinue = [&]() -> bool {
        if (!g_running.load()) return false;
        if (hStopEvt && WaitForSingleObject(hStopEvt, 0) == WAIT_OBJECT_0) return false;
        return true;
    };

    auto sleepInterruptible = [&](int totalMs) {
        if (!shouldContinue()) return;
        HANDLE waits[2]{};
        DWORD cnt = 0;
        if (hStopEvt) waits[cnt++] = hStopEvt;
        if (g_hWakeEvent) waits[cnt++] = g_hWakeEvent;
        if (cnt > 0) WaitForMultipleObjects(cnt, waits, FALSE, (DWORD)totalMs);
        else Sleep((DWORD)totalMs);
    };

    LiveLogger logger;
    PanelPowerWatcher powerWatcher;

    auto cleanupAndExit = [&](int code) -> int {
        powerWatcher.Stop();
        logger.Close();
        if (g_hShutdownDoneEvent) SetEvent(g_hShutdownDoneEvent);
        if (g_msgHwnd) PostMessageW(g_msgHwnd, WM_CLOSE, 0, 0);
        if (msgThread.joinable()) msgThread.join();
        if (g_hShutdownDoneEvent) { CloseHandle(g_hShutdownDoneEvent); g_hShutdownDoneEvent = nullptr; }
        if (g_hWakeEvent) { CloseHandle(g_hWakeEvent); g_hWakeEvent = nullptr; }
        if (hStopEvt) { CloseHandle(hStopEvt); hStopEvt = nullptr; }
        if (hInstMutex) { ReleaseMutex(hInstMutex); CloseHandle(hInstMutex); hInstMutex = nullptr; }
        return code;
    };

    if (cfg.killEvniaOnStart && !stopOnly) {
        int k = TerminateConflictingEvniaProcesses();
        if (k > 0) {
            printf("Terminated %d conflicting Evnia process(es).\n", k);
            Sleep(250);
        }
    }

    TargetMonitorInfo mon = ResolveTargetMonitor(cfg.monitorMatch);
    printf("Target monitor: '%s' (%s) %dx%d @ %.3f Hz | %s (SDRWhite=%.0f nits)\n",
           mon.friendlyName.empty() ? "Primary" : mon.friendlyName.c_str(),
           mon.edidCode.empty() ? "GEN" : mon.edidCode.c_str(),
           mon.width, mon.height, mon.refreshHz,
           mon.hdrActive ? "HDR" : "SDR", mon.sdrNits);

    if (restoreOnly) {
        EneController ene;
        if (ene.Open(cfg)) {
            ene.modesModified = true;
            ene.RestoreSnapshotAndClose();
        }
        return cleanupAndExit(0);
    }

    // Immediate USB connect + cold-boot wait (never exit prematurely in daemon mode!)
    EneController ene;
    auto waitForUsbAndArm = [&](bool isInitialBoot, const uint8_t* curZ18, const uint8_t* curSp3, const std::vector<uint8_t>* curDirect, const char** reasonOut) -> bool {
        if (!ene.IsOpen()) {
            if (!isInitialBoot) {
                char sleepMsg[256]{};
                SYSTEMTIME stOff{};
                GetLocalTime(&stOff);
                snprintf(sleepMsg, sizeof(sleepMsg),
                         "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | MONITOR-SLEEP: Waiting for Evnia WinUSB device to wake...\n",
                         stOff.wYear, stOff.wMonth, stOff.wDay, stOff.wHour, stOff.wMinute, stOff.wSecond,
                         GetCurrentProcessId());
                logger.WriteLine(sleepMsg);
            }
            int attempts = 0;
            while (shouldContinue() && !ene.ReopenQuiet(cfg)) {
                ++attempts;
                auto ageSec = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - processStart).count();
                if (cfg.killEvniaOnStart && (ageSec < 60 || (attempts % 4 == 0))) {
                    TerminateConflictingEvniaProcesses();
                }
                if (!isDaemonMode && attempts >= 12) return false;
                sleepInterruptible(500);
            }
            if (!shouldContinue()) return false;
        }

        if (ene.transport == TransportMode::Legacy7Zone) ene.InitUsbControl();
        else ene.InitUsbControlDirect();

        uint8_t zeroBusy[3]{ 0, 0, 0 };
        if (ene.transport != TransportMode::Legacy7Zone && curDirect && !curDirect->empty()) {
            ene.WriteDirectFrame(curDirect->data(), (uint32_t)curDirect->size(), true);
        } else if (curZ18 && curSp3) {
            ene.WriteZonesFrame(curZ18, curSp3, cfg.enableCenter, cfg.enableBottom,
                                cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        }
        if (reasonOut) *reasonOut = isInitialBoot ? "INIT" : "USB-WOKE";
        return true;
    };

    const char* initReason = "none";
    if (!waitForUsbAndArm(true, nullptr, nullptr, nullptr, &initReason)) {
        ene.ParkLedsOffAndClose();
        return cleanupAndExit(shouldContinue() ? 1 : 0);
    }

    auto finishTestAndExit = [&](int code) -> int {
        if (noOsdRestore || g_shutdownRequested.load()) {
            ene.ParkLedsOffAndClose();
        } else {
            ene.RestoreSnapshotAndClose();
        }
        return cleanupAndExit(code);
    };

    const uint8_t zeroBusy[3]{ 0, 0, 0 };

    // --- Test Modes ---
    if (testSolid) {
        uint8_t z18[18]{};
        for (int z = 0; z < 6; ++z) {
            z18[z * 3 + 0] = (uint8_t)solidR;
            z18[z * 3 + 1] = (uint8_t)solidG;
            z18[z * 3 + 2] = (uint8_t)solidB;
        }
        uint8_t sp3[3] = { (uint8_t)solidR, (uint8_t)solidG, (uint8_t)solidB };
        bool ok = ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                                      cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        uint8_t hw23 = 0, hw26 = 0, m3[3]{}, tl[3]{}, tr[3]{}, vc[3]{};
        ene.ReadHwState(hw23, hw26, m3, tl, tr, vc);
        printf("Solid HDR test (%d,%d,%d) -> ChModes=[%02X,%02X,%02X] TL=(%u,%u,%u) VC=(%u,%u,%u) (ok=%d). Holding 5s...\n",
               solidR, solidG, solidB, m3[0], m3[1], m3[2], tl[0], tl[1], tl[2], vc[0], vc[1], vc[2], ok);
        for (int k = 0; k < 50 && shouldContinue(); ++k) Sleep(100);
        return finishTestAndExit(ok ? 0 : 3);
    }

    if (testZones) {
        uint8_t z18[18] = {
            255, 0, 0,   255, 0, 0,   255, 0, 0,
            0, 0, 255,   0, 0, 255,   0, 0, 255
        };
        uint8_t sp3[3] = { 0, 255, 0 };
        bool ok = ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                                      cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        printf("3-Region HDR Test (Top Halo=RED, Vertical Centre Spine=GREEN, Bottom Strip=BLUE) (ok=%d). Holding 5s...\n", ok);
        for (int k = 0; k < 50 && shouldContinue(); ++k) Sleep(100);
        return finishTestAndExit(ok ? 0 : 3);
    }

    if (testSplit) {
        uint8_t z18[18] = {
            255, 255, 0,    0, 0, 0,    255, 0, 0,
            255, 255, 0,    0, 0, 0,    255, 0, 0
        };
        uint8_t sp3[3] = { 0, 0, 0 };
        bool ok = ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                                      cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        uint8_t hw23 = 0, hw26 = 0, m3[3]{}, tl[3]{}, tr[3]{}, vc[3]{};
        ene.ReadHwState(hw23, hw26, m3, tl, tr, vc);
        printf("50/50 Split HDR Test: LEFT=YELLOW, RIGHT=RED, CENTRE SPINE=OFF | HW TL=(%u,%u,%u) TR=(%u,%u,%u) ChM=[%02X,%02X,%02X]. Holding 5s...\n",
               tl[0], tl[1], tl[2], tr[0], tr[1], tr[2], m3[0], m3[1], m3[2]);
        for (int k = 0; k < 50 && shouldContinue(); ++k) Sleep(100);
        return finishTestAndExit(ok ? 0 : 3);
    }

    if (testSweep) {
        uint8_t z18[18]{}, sp3[3]{};
        printf("1/3: Pitch Black -> ALL LEDs OFF (Mode 0x00 LEDOFF) for 1.2s...\n");
        ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                            cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        for (int k = 0; k < 12 && shouldContinue(); ++k) Sleep(100);

        printf("2/3: Sweeping HDR Streetlamp Left -> Centre Spine -> Right -> Left (4.5s)...\n");
        const float zX[6] = { 0.12f, 0.50f, 0.88f, 0.12f, 0.50f, 0.88f };
        const int steps = 225;
        for (int s = 0; s < steps && shouldContinue(); ++s) {
            float phase = (float)s / (float)(steps - 1);
            float lampX = (phase < 0.5f)
                ? (-0.12f + (phase * 2.0f) * 1.24f)
                : (1.12f - ((phase - 0.5f) * 2.0f) * 1.24f);
            bool warm = (phase < 0.5f);
            float baseR = warm ? 255.0f : 10.0f;
            float baseG = warm ? 185.0f : 230.0f;
            float baseB = warm ? 25.0f  : 255.0f;

            for (int z = 0; z < 6; ++z) {
                float dx = fabs(zX[z] - lampX);
                float f = expf(-dx * dx / (2.0f * 0.16f * 0.16f));
                if (f < 0.03f) {
                    z18[z * 3 + 0] = z18[z * 3 + 1] = z18[z * 3 + 2] = 0;
                } else {
                    float br = powf(f, 1.3f);
                    z18[z * 3 + 0] = (uint8_t)std::clamp((int)std::round(baseR * br), 0, 255);
                    z18[z * 3 + 1] = (uint8_t)std::clamp((int)std::round(baseG * br), 0, 255);
                    z18[z * 3 + 2] = (uint8_t)std::clamp((int)std::round(baseB * br), 0, 255);
                }
            }
            float dxc = fabs(0.50f - lampX);
            float fc = expf(-dxc * dxc / (2.0f * 0.11f * 0.11f));
            if (fc < 0.04f) {
                sp3[0] = sp3[1] = sp3[2] = 0;
            } else {
                float brc = powf(fc, 1.3f);
                sp3[0] = (uint8_t)std::clamp((int)std::round(baseR * brc), 0, 255);
                sp3[1] = (uint8_t)std::clamp((int)std::round(baseG * brc), 0, 255);
                sp3[2] = (uint8_t)std::clamp((int)std::round(baseB * brc), 0, 255);
            }
            ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                                cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, false);
            Sleep(20);
        }

        printf("3/3: Pitch Black -> ALL LEDs OFF (Mode 0x00 LEDOFF) for 1.2s...\n");
        memset(z18, 0, sizeof(z18));
        memset(sp3, 0, sizeof(sp3));
        ene.WriteZonesFrame(z18, sp3, cfg.enableCenter, cfg.enableBottom,
                            cfg.mirrorHorizontal, cfg.applyDeltaThreshold, zeroBusy, true);
        for (int k = 0; k < 12 && shouldContinue(); ++k) Sleep(100);
        return finishTestAndExit(0);
    }

    if (test46) {
        bool enterOk = ene.InitUsbControlDirect();
        if (!enterOk) printf("WARN: InitUsbControlDirect returned false.\n");
        const int nLed = ene.totalLeds;
        const uint32_t nBytes = (uint32_t)nLed * 3;
        std::vector<uint8_t> rgb(nBytes, 0);

        auto setLed = [&](int idx, uint8_t r, uint8_t g, uint8_t b) {
            if (idx >= 0 && idx < nLed) {
                rgb[(size_t)idx * 3 + 0] = r;
                rgb[(size_t)idx * 3 + 1] = g;
                rgb[(size_t)idx * 3 + 2] = b;
            }
        };

        // Phase 1: 6-region + per-LED gradient ID check (2.5s)
        if (nLed == 46) {
            for (int i = 0;  i <= 2;  ++i) setLed(i, 0, 0, 255);
            for (int i = 3;  i <= 6;  ++i) setLed(i, 0, 255, 255);
            for (int i = 7;  i <= 10; ++i) setLed(i, 0, 255, 0);
            for (int i = 11; i <= 13; ++i) setLed(i, 255, 0, 0);
            for (int i = 14; i <= 31; ++i) {
                float t = (float)(i - 14) / 17.0f;
                setLed(i, 255, (uint8_t)std::round(255.0f * (1.0f - t)), 255);
            }
            for (int i = 32; i <= 45; ++i) {
                float t = (float)(i - 32) / 13.0f;
                setLed(i,
                       (uint8_t)std::round(255.0f + (160.0f - 255.0f) * t),
                       (uint8_t)std::round(255.0f * (1.0f - t)),
                       (uint8_t)std::round(255.0f * t));
            }
        } else {
            for (int i = 0; i < nLed; ++i) {
                float t = (float)i / (float)std::max(1, nLed - 1);
                setLed(i, (uint8_t)std::round(255.0f * (1.0f - t)), 128, (uint8_t)std::round(255.0f * t));
            }
        }

        bool writeOk = ene.WriteDirectFrame(rgb.data(), nBytes, true);
        Sleep(80);
        std::vector<uint8_t> rb(nBytes, 0);
        bool readOk = ene.ReadDirectFrame(rb.data(), nBytes);
        std::vector<uint8_t> expected = rgb;
        evnia::ApplyColorOrder(expected.data(), nBytes, ene.colorOrder);
        int matched = 0;
        if (readOk) {
            for (uint32_t i = 0; i < nBytes; ++i) if (rb[i] == expected[i]) ++matched;
        }
        uint8_t r23 = 0xFF, fm[3]{ 0xFF, 0xFF, 0xFF }, busy[3]{ 0xFF, 0xFF, 0xFF };
        ene.ReadModesAndApplyFlags(r23, fm, busy);
        printf("%d-LED Direct (%s) ID test: writeOk=%d readOk=%d match=%d/%u | 0x0023=%02X ChM=[%02X,%02X,%02X] Apply=[%u,%u,%u]\n",
               nLed, ene.TransportName(), writeOk ? 1 : 0, readOk ? 1 : 0, matched, nBytes, r23, fm[0], fm[1], fm[2], busy[0], busy[1], busy[2]);
        fflush(stdout);
        for (int k = 0; k < 25 && shouldContinue(); ++k) Sleep(100);

        // Phase 2: smooth rainbow chase at 60 FPS (210 frames ~3.5s)
        auto hsvToRgb = [](float h, uint8_t& r, uint8_t& g, uint8_t& b) {
            h = h - floorf(h);
            float s6 = h * 6.0f;
            int sec = (int)floorf(s6) % 6;
            float f = s6 - floorf(s6);
            float rf = 0, gf = 0, bf = 0;
            switch (sec) {
                case 0: rf = 1.0f;      gf = f;         bf = 0.0f;      break;
                case 1: rf = 1.0f - f;  gf = 1.0f;      bf = 0.0f;      break;
                case 2: rf = 0.0f;      gf = 1.0f;      bf = f;         break;
                case 3: rf = 0.0f;      gf = 1.0f - f;  bf = 1.0f;      break;
                case 4: rf = f;         gf = 0.0f;      bf = 1.0f;      break;
                default: rf = 1.0f;     gf = 0.0f;      bf = 1.0f - f;  break;
            }
            r = (uint8_t)std::clamp((int)std::round(rf * 255.0f), 0, 255);
            g = (uint8_t)std::clamp((int)std::round(gf * 255.0f), 0, 255);
            b = (uint8_t)std::clamp((int)std::round(bf * 255.0f), 0, 255);
        };

        const int totalFrames = 210;
        const auto targetPeriod = std::chrono::microseconds(16667);
        int sent = 0, errors = 0;
        double sumWriteMs = 0.0, maxWriteMs = 0.0;
        for (int f = 0; f < totalFrames && shouldContinue(); ++f) {
            auto ft0 = std::chrono::steady_clock::now();
            float phase = (float)f * 0.025f;
            for (int i = 0; i < nLed; ++i) {
                uint8_t r = 0, g = 0, b = 0;
                hsvToRgb((float)i / (float)nLed + phase, r, g, b);
                setLed(i, r, g, b);
            }
            auto wt0 = std::chrono::steady_clock::now();
            bool okF = ene.WriteDirectFrame(rgb.data(), nBytes, true);
            auto wt1 = std::chrono::steady_clock::now();
            double wMs = std::chrono::duration<double, std::milli>(wt1 - wt0).count();
            sumWriteMs += wMs;
            if (wMs > maxWriteMs) maxWriteMs = wMs;
            if (!okF) ++errors;
            ++sent;
            auto el = std::chrono::steady_clock::now() - ft0;
            if (el < targetPeriod) std::this_thread::sleep_for(targetPeriod - el);
        }

        std::vector<uint8_t> finalRb(nBytes, 0);
        expected = rgb;
        evnia::ApplyColorOrder(expected.data(), nBytes, ene.colorOrder);
        int finalMatch = 0;
        if (ene.ReadDirectFrame(finalRb.data(), nBytes)) {
            for (uint32_t i = 0; i < nBytes; ++i) if (finalRb[i] == expected[i]) ++finalMatch;
        }
        double avgWriteMs = (sent > 0) ? (sumWriteMs / (double)sent) : 0.0;
        printf("%d-LED Rainbow Chase: %d frames | avgWrite=%.2f ms maxWrite=%.2f ms | errors=%d | finalReadback=%d/%u\n",
               nLed, sent, avgWriteMs, maxWriteMs, errors, finalMatch, nBytes);
        fflush(stdout);
        return finishTestAndExit((writeOk && errors == 0) ? 0 : 3);
    }

    if (test46Grad) {
        bool enterOk = ene.InitUsbControlDirect();
        if (!enterOk) printf("WARN: InitUsbControlDirect returned false.\n");

        std::vector<ZoneSpec> specs;
        std::vector<LedCoordInfo> coords;
        BuildPerLedLayout(ene.zoneLens, specs, coords);
        const int nLed = (int)coords.size();
        const uint32_t nBytes = (uint32_t)nLed * 3;
        std::vector<uint8_t> rgb(nBytes, 0);

        auto setLed = [&](int idx, float r, float g, float b) {
            rgb[(size_t)idx * 3 + 0] = (uint8_t)std::clamp((int)std::round(r), 0, 255);
            rgb[(size_t)idx * 3 + 1] = (uint8_t)std::clamp((int)std::round(g), 0, 255);
            rgb[(size_t)idx * 3 + 2] = (uint8_t)std::clamp((int)std::round(b), 0, 255);
        };

        for (int i = 0; i < nLed; ++i) {
            float u = 0.5f * (coords[i].x + coords[i].y);
            if (u <= 0.5f) {
                float t = u * 2.0f;
                setLed(i, 255.0f * (1.0f - t), 100.0f + 155.0f * t, 140.0f * t);
            } else {
                float t = (u - 0.5f) * 2.0f;
                setLed(i, 60.0f * t, 255.0f * (1.0f - t), 140.0f + 115.0f * t);
            }
        }
        bool writeOk = ene.WriteDirectFrame(rgb.data(), nBytes, true);
        Sleep(80);
        std::vector<uint8_t> rb(nBytes, 0), expected = rgb;
        evnia::ApplyColorOrder(expected.data(), nBytes, ene.colorOrder);
        int matched = 0;
        if (ene.ReadDirectFrame(rb.data(), nBytes)) {
            for (uint32_t i = 0; i < nBytes; ++i) if (rb[i] == expected[i]) ++matched;
        }
        printf("Phase 1/3 (4.0s): Static TL(Orange)->Mid(Teal)->BR(Violet) | writeOk=%d match=%d/%u\n",
               writeOk ? 1 : 0, matched, nBytes);
        fflush(stdout);
        for (int k = 0; k < 40 && shouldContinue(); ++k) Sleep(100);

        const auto framePeriod = std::chrono::microseconds(25000);
        int totalFrames = 0, errors = writeOk ? 0 : 1;
        double sumWriteMs = 0.0, maxWriteMs = 0.0;
        auto writeTimed = [&]() {
            auto wt0 = std::chrono::steady_clock::now();
            bool okF = ene.WriteDirectFrame(rgb.data(), nBytes, true);
            auto wt1 = std::chrono::steady_clock::now();
            double wMs = std::chrono::duration<double, std::milli>(wt1 - wt0).count();
            sumWriteMs += wMs;
            if (wMs > maxWriteMs) maxWriteMs = wMs;
            if (!okF) ++errors;
            ++totalFrames;
        };

        printf("Phase 2/3 (10.0s): Slow Diagonal Wave TL -> BR (Gold lead / White core / Cyan trail)\n");
        fflush(stdout);
        for (int f = 0; f < 400 && shouldContinue(); ++f) {
            auto ft0 = std::chrono::steady_clock::now();
            float pos = -0.22f + 1.47f * ((float)f / 399.0f);
            for (int i = 0; i < nLed; ++i) {
                float d = 0.5f * (coords[i].x + coords[i].y) - pos;
                float amp = expf(-(d * d) / (2.0f * 0.13f * 0.13f));
                if (amp < 0.015f) { setLed(i, 0, 0, 0); continue; }
                float s = std::clamp(d / 0.16f, -1.0f, 1.0f);
                float cr = 255.0f, cg = 255.0f, cb = 255.0f;
                if (s >= 0.0f) { cg = 255.0f - 75.0f * s; cb = 255.0f - 215.0f * s; }
                else { float t = -s; cr = 255.0f * (1.0f - t); cg = 255.0f - 75.0f * t; }
                float br = powf(amp, 1.25f);
                setLed(i, cr * br, cg * br, cb * br);
            }
            writeTimed();
            auto el = std::chrono::steady_clock::now() - ft0;
            if (el < framePeriod) std::this_thread::sleep_for(framePeriod - el);
        }

        printf("Phase 3/3 (4.0s): Opposite Diagonal Wave TR -> BL (Magenta core / Amber trail)\n");
        fflush(stdout);
        for (int f = 0; f < 160 && shouldContinue(); ++f) {
            auto ft0 = std::chrono::steady_clock::now();
            float pos = -0.22f + 1.47f * ((float)f / 159.0f);
            for (int i = 0; i < nLed; ++i) {
                float d = 0.5f * ((1.0f - coords[i].x) + coords[i].y) - pos;
                float amp = expf(-(d * d) / (2.0f * 0.13f * 0.13f));
                if (amp < 0.015f) { setLed(i, 0, 0, 0); continue; }
                float t = std::clamp(-d / 0.16f, 0.0f, 1.0f);
                float br = powf(amp, 1.25f);
                setLed(i, 255.0f * br, (20.0f + 120.0f * t) * br, 200.0f * (1.0f - t) * br);
            }
            writeTimed();
            auto el = std::chrono::steady_clock::now() - ft0;
            if (el < framePeriod) std::this_thread::sleep_for(framePeriod - el);
        }

        double avgWriteMs = (totalFrames > 0) ? (sumWriteMs / (double)totalFrames) : 0.0;
        printf("%d-LED Graduation Sweep DONE: %d frames | avgWrite=%.2f ms maxWrite=%.2f ms | errors=%d\n",
               nLed, totalFrames, avgWriteMs, maxWriteMs, errors);
        fflush(stdout);
        return finishTestAndExit(errors == 0 ? 0 : 3);
    }

    // --- Capture Backend Init ---
    const bool wantWgc = (cfg.captureBackend != "dxgi");
    WgcCapture  wgcCap;
    DxgiCapture dxgiCap;
    bool activeWgc = false;

    if (wantWgc) {
        activeWgc = wgcCap.Init(mon.hMon, kDownscaleHLSL, cfg.gridW, cfg.gridH);
        if (!activeWgc) printf("WARN: WGC unavailable, falling back to DXGI Desktop Duplication...\n");
    }
    if (!activeWgc) {
        if (!dxgiCap.Init(mon.hMon, kDownscaleHLSL, cfg.gridW, cfg.gridH)) {
            return finishTestAndExit(3);
        }
    }

    auto capIsHDR = [&]() -> bool { return activeWgc ? wgcCap.isHDR : dxgiCap.isHDR; };
    auto capReset = [&]() { wgcCap.Reset(); dxgiCap.Reset(); };
    auto capReinit = [&]() -> bool {
        if (activeWgc) return wgcCap.Init(mon.hMon, kDownscaleHLSL, cfg.gridW, cfg.gridH);
        return dxgiCap.Init(mon.hMon, kDownscaleHLSL, cfg.gridW, cfg.gridH);
    };

    PacingPlan pacing = ComputeSubdividedPacing(cfg, mon.refreshHz);
    powerWatcher.Start(mon.hMon, mon.matchedActivePath, cfg.panelPowerGuard, cfg.panelPowerPollMs);

    GameProfile defaultProfile;
    std::vector<GameProfile> gameProfiles;
    LoadProfilesDir(cfg, defaultProfile, gameProfiles);
    uint64_t profilesStamp = ComputeProfilesStamp();
    printf("Loaded %zu game profile(s) from .\\profiles\\\n", gameProfiles.size());
    for (const auto& gp : gameProfiles) {
        printf("  Profile '%s' (%zu exe(s), %zu exclude rect(s)) | Sat=%.2f Gamma=%.2f Brt=%.2f Floor=%.2f Smooth=%.2f Track=%.2f\n",
               gp.name.c_str(), gp.exeNamesLower.size(), gp.excludes.size(),
               gp.saturation, gp.linearGamma, gp.brightness, gp.blackFloorNits, gp.smooth, gp.trackStrength);
    }

    int activeProfileIdx = -1; // -1 = Default
    std::string activeProfileName = defaultProfile.name;
    const GameProfile* activeProfile = &defaultProfile;
    std::string initFg = GetForegroundExeLower();
    if (!initFg.empty()) {
        for (size_t pi = 0; pi < gameProfiles.size(); ++pi) {
            for (const auto& exe : gameProfiles[pi].exeNamesLower) {
                if (exe == initFg) {
                    activeProfileIdx = (int)pi;
                    activeProfile = &gameProfiles[pi];
                    activeProfileName = activeProfile->name;
                    break;
                }
            }
            if (activeProfileIdx >= 0) break;
        }
    }

    const bool useDirect = (ene.transport != TransportMode::Legacy7Zone);
    PrecomputedZone preZones[TOTAL_ZONES]{};
    std::vector<PrecomputedZone> preLeds;
    std::vector<LedCoordInfo>    ledCoords;
    BuildPrecomputedZones(preZones, cfg.gridW, cfg.gridH, activeProfile->zones, activeProfile->excludes);
    BuildPerLedZones(preLeds, ledCoords, ene.zoneLens, cfg.gridW, cfg.gridH, activeProfile->excludes);
    const int directCount = (int)preLeds.size();
    std::vector<CellSample> grid((size_t)(cfg.gridW * cfg.gridH));

    float activeBrightness   = activeProfile->brightness;
    float activeSat          = activeProfile->saturation;
    float activeGamma        = activeProfile->linearGamma;
    float activeBlackFloor   = activeProfile->blackFloorNits;
    float activeTrack        = activeProfile->trackStrength;
    bool  activeEnableCenter = activeProfile->enableCenter;
    bool  activeEnableBottom = activeProfile->enableBottom;
    float activeCenterGain   = activeProfile->centerGain;
    float activeBottomGain   = activeProfile->bottomGain;
    float activeSpatialBlend = activeProfile->spatialBlend;
    float baseAttack         = std::clamp(activeProfile->smooth * 2.20f, 0.28f, 0.92f);
    float baseDecay          = std::clamp(activeProfile->smooth,         0.08f, 0.85f);

    int pBlk = (int)std::round(MapNitsToLedLinear(0.5f,        activeBlackFloor, mon.sdrNits, activeGamma, activeBrightness) * 255.0f);
    int p15  = (int)std::round(MapNitsToLedLinear(15.0f,       activeBlackFloor, mon.sdrNits, activeGamma, activeBrightness) * 255.0f);
    int p50  = (int)std::round(MapNitsToLedLinear(50.0f,       activeBlackFloor, mon.sdrNits, activeGamma, activeBrightness) * 255.0f);
    int pSdr = (int)std::round(MapNitsToLedLinear(mon.sdrNits, activeBlackFloor, mon.sdrNits, activeGamma, activeBrightness) * 255.0f);
    int pHdr = (int)std::round(MapNitsToLedLinear(800.0f,      activeBlackFloor, mon.sdrNits, activeGamma, activeBrightness) * 255.0f);
    printf("LuminanceCurve (%s, Engine=%dLED-%s, ColorOrder=%s, Profile='%s', SDRWhite=%.0f nits, %.1f Hz / %d = %.2f FPS): 0.5nit->%d(OFF) | 15nit->%d | 50nit->%d | %.0fnit->%d | 800nit->%d | Sat=%.2f Gamma=%.2f Smooth=%.2f Track=%.2f CG=%.2f BG=%.2f Blend=%.2f\n",
           mon.hdrActive ? "HDR" : "SDR", directCount, ene.TransportName(), ene.colorOrder.c_str(),
           activeProfileName.c_str(), mon.sdrNits, mon.refreshHz, pacing.divisor, pacing.effectiveHz,
           pBlk, p15, p50, mon.sdrNits, pSdr, pHdr,
           activeSat, activeGamma, activeProfile->smooth, activeTrack,
           activeCenterGain, activeBottomGain, activeSpatialBlend);

    RGBf target[TOTAL_ZONES]{};
    RGBf smoothed[TOTAL_ZONES]{};
    uint8_t zones6RGB[18]{};
    uint8_t spineRGB[3]{};
    std::vector<RGBf>    targetDirect((size_t)directCount);
    std::vector<RGBf>    smoothedDirect((size_t)directCount);
    std::vector<uint8_t> directBytes((size_t)directCount * 3, 0);

    int framesSent = 0;
    int writeErrors = 0;
    int captures = 0;
    int reasserts = 0;
    int usbFailStreak = 0;
    int sleepUsbFailStreak = 0;
    bool firstFrame = true;
    bool displaySleeping = (!mon.matchedActivePath || g_consoleDisplayState.load() == 0);
    char lastReReason[64] = "none";

    auto hasRecentUserInput = [](DWORD maxAgeMs) -> bool {
        LASTINPUTINFO lii{ sizeof(LASTINPUTINFO), 0 };
        if (!GetLastInputInfo(&lii)) return false;
        return (GetTickCount() - lii.dwTime) <= maxAgeMs;
    };

    auto lastFrameTime = std::chrono::steady_clock::now();
    auto lastLogTime = std::chrono::steady_clock::now() - std::chrono::milliseconds(cfg.logIntervalMs + 500);
    auto lastCcdFallbackTime = std::chrono::steady_clock::now();
    auto lastCaptureTime = std::chrono::steady_clock::now();
    auto lastWatchdogCheck = std::chrono::steady_clock::now();
    auto lastProfilePollTime = std::chrono::steady_clock::now();
    auto lastProfileReloadTime = std::chrono::steady_clock::now();
    auto lastSleepReopenTime = std::chrono::steady_clock::now() - std::chrono::seconds(2);

    while (shouldContinue()) {
        auto t0 = std::chrono::steady_clock::now();
        float dt = std::clamp(std::chrono::duration<float>(t0 - lastFrameTime).count(), 0.004f, 0.250f);
        lastFrameTime = t0;

        bool forceProfileLog = false;
        bool reloadedProfiles = false;
        if ((t0 - lastProfileReloadTime) >= std::chrono::milliseconds(2000)) {
            lastProfileReloadTime = t0;
            uint64_t stamp = ComputeProfilesStamp();
            if (stamp != profilesStamp) {
                profilesStamp = stamp;
                LoadProfilesDir(cfg, defaultProfile, gameProfiles);
                reloadedProfiles = true;
                activeProfileIdx = -999; // Force re-match & rebuild
            }
        }
        if (reloadedProfiles || (t0 - lastProfilePollTime) >= std::chrono::milliseconds(500)) {
            lastProfilePollTime = t0;
            std::string fgExe = GetForegroundExeLower();
            int matchedIdx = -1;
            if (!fgExe.empty()) {
                for (size_t pi = 0; pi < gameProfiles.size(); ++pi) {
                    for (const auto& exe : gameProfiles[pi].exeNamesLower) {
                        if (exe == fgExe) {
                            matchedIdx = (int)pi;
                            break;
                        }
                    }
                    if (matchedIdx >= 0) break;
                }
            }
            if (matchedIdx != activeProfileIdx || reloadedProfiles) {
                activeProfileIdx = matchedIdx;
                activeProfile = (matchedIdx >= 0) ? &gameProfiles[(size_t)matchedIdx] : &defaultProfile;
                activeProfileName = activeProfile->name;
                BuildPrecomputedZones(preZones, cfg.gridW, cfg.gridH, activeProfile->zones, activeProfile->excludes);
                BuildPerLedZones(preLeds, ledCoords, ene.zoneLens, cfg.gridW, cfg.gridH, activeProfile->excludes);
                activeBrightness   = activeProfile->brightness;
                activeSat          = activeProfile->saturation;
                activeGamma        = activeProfile->linearGamma;
                activeBlackFloor   = activeProfile->blackFloorNits;
                activeTrack        = activeProfile->trackStrength;
                activeEnableCenter = activeProfile->enableCenter;
                activeEnableBottom = activeProfile->enableBottom;
                activeCenterGain   = activeProfile->centerGain;
                activeBottomGain   = activeProfile->bottomGain;
                activeSpatialBlend = activeProfile->spatialBlend;
                baseAttack         = std::clamp(activeProfile->smooth * 2.20f, 0.28f, 0.92f);
                baseDecay          = std::clamp(activeProfile->smooth,         0.08f, 0.85f);
                forceProfileLog    = true;
                printf("Switched Ambiglow profile -> '%s' (fg='%s', excludes=%zu, reloaded=%d)\n",
                       activeProfileName.c_str(), fgExe.c_str(), activeProfile->excludes.size(), reloadedProfiles ? 1 : 0);
            }
        }

        bool wokeSignal = g_monitorWoke.exchange(false);
        bool dispChanged = g_displayChanged.exchange(false);
        bool consoleOff = (g_consoleDisplayState.load() == 0);

        auto ccdInterval = displaySleeping ? std::chrono::seconds(2) : std::chrono::seconds(15);
        bool needMonRefresh = wokeSignal || dispChanged || consoleOff ||
                              ((t0 - lastCcdFallbackTime) >= ccdInterval);
        bool needCapReinit = false;
        if (needMonRefresh) {
            lastCcdFallbackTime = t0;
            TargetMonitorInfo updated = ResolveTargetMonitor(cfg.monitorMatch);
            bool wasMatched = mon.matchedActivePath;
            bool modeChanged = (updated.hMon != mon.hMon || updated.width != mon.width ||
                                updated.height != mon.height || updated.hdrActive != mon.hdrActive);
            mon = updated;
            pacing = ComputeSubdividedPacing(cfg, mon.refreshHz);
            powerWatcher.UpdateMonitor(mon.hMon, mon.matchedActivePath);
            if (!wasMatched && mon.matchedActivePath && !consoleOff) {
                wokeSignal = true;
            }
            if (wokeSignal || dispChanged || modeChanged) {
                needCapReinit = true;
            }
        }

        // Park LEDs cleanly in 0x00 LEDOFF while monitor is powered off / sleeping / pixel-refreshing / KVM-disconnected
        bool panelOffByDdc = powerWatcher.IsPanelOff();
        bool shouldParkOff = consoleOff || !mon.matchedActivePath || panelOffByDdc;
        if (shouldParkOff) {
            if (!displaySleeping) {
                displaySleeping = true;
                sleepUsbFailStreak = 0;
                capReset();
                memset(target, 0, sizeof(target));
                memset(smoothed, 0, sizeof(smoothed));
                memset(zones6RGB, 0, sizeof(zones6RGB));
                memset(spineRGB, 0, sizeof(spineRGB));
                std::fill(targetDirect.begin(), targetDirect.end(), RGBf{});
                std::fill(smoothedDirect.begin(), smoothedDirect.end(), RGBf{});
                std::fill(directBytes.begin(), directBytes.end(), (uint8_t)0);
                if (ene.IsOpen()) {
                    ene.ParkLedsOffKeepOpen();
                }
                char sleepLine[320]{};
                SYSTEMTIME stS{};
                GetLocalTime(&stS);
                snprintf(sleepLine, sizeof(sleepLine),
                         "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | DISPLAY-OFF: Panel asleep/pixel-refresh (console=%d activePath=%d ddcPower=%s); LEDs clamped OFF.\n",
                         stS.wYear, stS.wMonth, stS.wDay, stS.wHour, stS.wMinute, stS.wSecond,
                         GetCurrentProcessId(), g_consoleDisplayState.load(), mon.matchedActivePath ? 1 : 0,
                         powerWatcher.StateName());
                logger.WriteLine(sleepLine);
            } else {
                // Active anti-rainbow clamp while parked (defeats ENE resets to 0x02 Rainbow mid-pixel-refresh)
                if (ene.IsOpen()) {
                    uint8_t r23 = 0xFF, fm[3]{ 0xFF, 0xFF, 0xFF }, busy[3]{ 0, 0, 0 };
                    if (ene.ReadModesAndApplyFlags(r23, fm, busy)) {
                        sleepUsbFailStreak = 0;
                        bool drifted = (ene.transport == TransportMode::CaptureE100)
                            ? (fm[0] != 0x01 || fm[1] != 0x01 || fm[2] != 0x01)
                            : (r23 != 0x04 || fm[0] != 0x00 || fm[1] != 0x00 || fm[2] != 0x00);
                        if (drifted) {
                            ene.ParkLedsOffKeepOpen();
                            ++reasserts;
                            snprintf(lastReReason, sizeof(lastReReason), "SLEEP-RAINBOW-CLAMPED");
                            char clampLine[320]{};
                            SYSTEMTIME stC{};
                            GetLocalTime(&stC);
                            snprintf(clampLine, sizeof(clampLine),
                                     "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | DISPLAY-OFF: Clamped ENE reset (23=%02X M=%02X,%02X,%02X) back to OFF (ddcPower=%s, Re=%d).\n",
                                     stC.wYear, stC.wMonth, stC.wDay, stC.wHour, stC.wMinute, stC.wSecond,
                                     GetCurrentProcessId(), r23, fm[0], fm[1], fm[2], powerWatcher.StateName(), reasserts);
                            logger.WriteLine(clampLine);
                        }
                    } else {
                        ++sleepUsbFailStreak;
                        if (sleepUsbFailStreak >= 3) {
                            ene.CloseHandleOnly();
                            sleepUsbFailStreak = 0;
                        }
                    }
                } else if ((t0 - lastSleepReopenTime) >= std::chrono::milliseconds(1000)) {
                    lastSleepReopenTime = t0;
                    if (ene.ReopenQuiet(cfg)) {
                        ene.ParkLedsOffKeepOpen();
                        sleepUsbFailStreak = 0;
                        ++reasserts;
                        snprintf(lastReReason, sizeof(lastReReason), "SLEEP-USB-CLAMPED");
                    }
                }
            }
            sleepInterruptible(500);
            continue;
        }

        if (displaySleeping) {
            displaySleeping = false;
            sleepUsbFailStreak = 0;
            sleepInterruptible(350);
            if (!shouldContinue()) break;
            wokeSignal = true;
            needCapReinit = true;
        }

        if (wokeSignal) {
            if (!ene.IsOpen()) ene.ReopenQuiet(cfg);
            if (ene.IsOpen()) {
                if (useDirect) ene.InitUsbControlDirect();
                else ene.InitUsbControl();
            }
            ++reasserts;
            snprintf(lastReReason, sizeof(lastReReason), "DISPLAY-WAKE");
        }

        if (needCapReinit) {
            if (capReinit()) {
                lastCaptureTime = std::chrono::steady_clock::now();
            }
        }

        // Delayed Evnia killer during first 60s of boot (catches EvniaServe spawning +14s after login)
        if (cfg.killEvniaOnStart && (framesSent % 100 == 0)) {
            auto ageSec = std::chrono::duration_cast<std::chrono::seconds>(t0 - processStart).count();
            if (ageSec < 60) TerminateConflictingEvniaProcesses();
        }

        int rc = activeWgc
            ? wgcCap.CaptureGrid(grid.data(), g_fp16Lut)
            : dxgiCap.CaptureGrid(grid.data(), g_fp16Lut, 0);
        if (rc < 0) {
            printf("%s capture interrupted, re-initializing quietly...\n", activeWgc ? "WGC" : "DXGI");
            sleepInterruptible(350);
            if (!shouldContinue()) break;
            mon = ResolveTargetMonitor(cfg.monitorMatch);
            pacing = ComputeSubdividedPacing(cfg, mon.refreshHz);
            lastCcdFallbackTime = std::chrono::steady_clock::now();
            if (!mon.matchedActivePath || g_consoleDisplayState.load() == 0) {
                continue;
            }
            if (!capReinit()) {
                sleepInterruptible(450);
            } else {
                lastCaptureTime = std::chrono::steady_clock::now();
                ++reasserts;
                snprintf(lastReReason, sizeof(lastReReason), "CAP-CLOSED-REINIT");
            }
            continue;
        }
        if (rc == 1) {
            ++captures;
            lastCaptureTime = t0;
            if (useDirect) {
                std::vector<RGBf> rawDirect((size_t)directCount);
                for (int i = 0; i < directCount; ++i) {
                    int sid = ledCoords[(size_t)i].stripId;
                    if (sid == 1 && !activeEnableCenter) { rawDirect[(size_t)i] = { 0, 0, 0 }; continue; }
                    if (sid == 2 && !activeEnableBottom) { rawDirect[(size_t)i] = { 0, 0, 0 }; continue; }
                    RGBf c = SampleZoneFast(grid.data(), preLeds[(size_t)i], capIsHDR(), mon.hdrActive,
                                            mon.sdrNits, activeBlackFloor, activeSat,
                                            activeGamma, activeBrightness, activeTrack);
                    float gain = (sid == 1) ? activeCenterGain : ((sid == 2) ? activeBottomGain : 1.0f);
                    rawDirect[(size_t)i] = {
                        std::clamp(c.r * gain, 0.0f, 1.0f),
                        std::clamp(c.g * gain, 0.0f, 1.0f),
                        std::clamp(c.b * gain, 0.0f, 1.0f)
                    };
                }
                const float b = activeSpatialBlend;
                int sStart = 0;
                while (sStart < directCount) {
                    int sid = ledCoords[(size_t)sStart].stripId;
                    int sEnd = sStart;
                    while (sEnd + 1 < directCount && ledCoords[(size_t)(sEnd + 1)].stripId == sid) ++sEnd;
                    for (int i = sStart; i <= sEnd; ++i) {
                        if (b <= 0.001f || sStart == sEnd) { targetDirect[(size_t)i] = rawDirect[(size_t)i]; continue; }
                        if (i == sStart) {
                            targetDirect[(size_t)i].r = rawDirect[(size_t)i].r * (1.0f - b) + rawDirect[(size_t)(i + 1)].r * b;
                            targetDirect[(size_t)i].g = rawDirect[(size_t)i].g * (1.0f - b) + rawDirect[(size_t)(i + 1)].g * b;
                            targetDirect[(size_t)i].b = rawDirect[(size_t)i].b * (1.0f - b) + rawDirect[(size_t)(i + 1)].b * b;
                        } else if (i == sEnd) {
                            targetDirect[(size_t)i].r = rawDirect[(size_t)i].r * (1.0f - b) + rawDirect[(size_t)(i - 1)].r * b;
                            targetDirect[(size_t)i].g = rawDirect[(size_t)i].g * (1.0f - b) + rawDirect[(size_t)(i - 1)].g * b;
                            targetDirect[(size_t)i].b = rawDirect[(size_t)i].b * (1.0f - b) + rawDirect[(size_t)(i - 1)].b * b;
                        } else {
                            float wC = 1.0f - 2.0f * b;
                            targetDirect[(size_t)i].r = rawDirect[(size_t)i].r * wC + (rawDirect[(size_t)(i - 1)].r + rawDirect[(size_t)(i + 1)].r) * b;
                            targetDirect[(size_t)i].g = rawDirect[(size_t)i].g * wC + (rawDirect[(size_t)(i - 1)].g + rawDirect[(size_t)(i + 1)].g) * b;
                            targetDirect[(size_t)i].b = rawDirect[(size_t)i].b * wC + (rawDirect[(size_t)(i - 1)].b + rawDirect[(size_t)(i + 1)].b) * b;
                        }
                    }
                    sStart = sEnd + 1;
                }
                if (firstFrame) {
                    smoothedDirect = targetDirect;
                    firstFrame = false;
                }
            } else {
                for (int z = 0; z < TOTAL_ZONES; ++z) {
                    target[z] = SampleZoneFast(grid.data(), preZones[z], capIsHDR(), mon.hdrActive,
                                               mon.sdrNits, activeBlackFloor, activeSat,
                                               activeGamma, activeBrightness, activeTrack);
                }
                if (firstFrame) {
                    memcpy(smoothed, target, sizeof(smoothed));
                    firstFrame = false;
                }
            }
        } else if ((t0 - lastWatchdogCheck) >= std::chrono::seconds(1)) {
            // Self-heal if WGC Direct3D11CaptureFramePool silently stops emitting frames while user is active
            lastWatchdogCheck = t0;
            auto staleMs = std::chrono::duration_cast<std::chrono::milliseconds>(t0 - lastCaptureTime).count();
            if (staleMs >= 5000 && hasRecentUserInput(2000)) {
                mon = ResolveTargetMonitor(cfg.monitorMatch);
                pacing = ComputeSubdividedPacing(cfg, mon.refreshHz);
                if (mon.matchedActivePath && capReinit()) {
                    lastCaptureTime = std::chrono::steady_clock::now();
                    ++reasserts;
                    snprintf(lastReReason, sizeof(lastReReason), "WGC-STALE-REINIT");
                }
            }
        }

        // Frame-rate-independent exponential smoothing normalized to 35 Hz reference cadence
        const float dtRef = dt * 35.0f;
        const float alphaAttack = std::clamp(1.0f - powf(1.0f - baseAttack, dtRef), 0.05f, 0.98f);
        const float alphaDecay  = std::clamp(1.0f - powf(1.0f - baseDecay,  dtRef), 0.03f, 0.95f);

        int litZones = 0;
        if (useDirect) {
            for (int i = 0; i < directCount; ++i) {
                float curPk = std::max({ smoothedDirect[(size_t)i].r, smoothedDirect[(size_t)i].g, smoothedDirect[(size_t)i].b });
                float tgtPk = std::max({ targetDirect[(size_t)i].r,   targetDirect[(size_t)i].g,   targetDirect[(size_t)i].b });
                float a = (tgtPk > curPk) ? alphaAttack : alphaDecay;

                smoothedDirect[(size_t)i].r += (targetDirect[(size_t)i].r - smoothedDirect[(size_t)i].r) * a;
                smoothedDirect[(size_t)i].g += (targetDirect[(size_t)i].g - smoothedDirect[(size_t)i].g) * a;
                smoothedDirect[(size_t)i].b += (targetDirect[(size_t)i].b - smoothedDirect[(size_t)i].b) * a;

                if (tgtPk == 0.0f && std::max({ smoothedDirect[(size_t)i].r, smoothedDirect[(size_t)i].g, smoothedDirect[(size_t)i].b }) < 0.014f) {
                    smoothedDirect[(size_t)i] = { 0.0f, 0.0f, 0.0f };
                }

                uint8_t r = (uint8_t)std::clamp((int)std::round(smoothedDirect[(size_t)i].r * 255.0f), 0, 255);
                uint8_t g = (uint8_t)std::clamp((int)std::round(smoothedDirect[(size_t)i].g * 255.0f), 0, 255);
                uint8_t b = (uint8_t)std::clamp((int)std::round(smoothedDirect[(size_t)i].b * 255.0f), 0, 255);
                if (std::max({ r, g, b }) < 2) r = g = b = 0;
                if (r | g | b) ++litZones;
                directBytes[(size_t)i * 3 + 0] = r;
                directBytes[(size_t)i * 3 + 1] = g;
                directBytes[(size_t)i * 3 + 2] = b;
            }
        } else {
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                float curPk = std::max({ smoothed[z].r, smoothed[z].g, smoothed[z].b });
                float tgtPk = std::max({ target[z].r,   target[z].g,   target[z].b });
                float a = (tgtPk > curPk) ? alphaAttack : alphaDecay;

                smoothed[z].r += (target[z].r - smoothed[z].r) * a;
                smoothed[z].g += (target[z].g - smoothed[z].g) * a;
                smoothed[z].b += (target[z].b - smoothed[z].b) * a;

                if (tgtPk == 0.0f && std::max({ smoothed[z].r, smoothed[z].g, smoothed[z].b }) < 0.014f) {
                    smoothed[z] = { 0.0f, 0.0f, 0.0f };
                }

                uint8_t r = (uint8_t)std::clamp((int)std::round(smoothed[z].r * 255.0f), 0, 255);
                uint8_t g = (uint8_t)std::clamp((int)std::round(smoothed[z].g * 255.0f), 0, 255);
                uint8_t b = (uint8_t)std::clamp((int)std::round(smoothed[z].b * 255.0f), 0, 255);
                if (r | g | b) ++litZones;

                if (z < NUM_PERIM_ZONES) {
                    zones6RGB[z * 3 + 0] = r;
                    zones6RGB[z * 3 + 1] = g;
                    zones6RGB[z * 3 + 2] = b;
                } else {
                    spineRGB[0] = r;
                    spineRGB[1] = g;
                    spineRGB[2] = b;
                }
            }
        }

        if (!firstFrame) {
            // Pre-frame coalesced anti-rainbow + APPLY-flag check (every 2nd frame, ~55 ms,
            // read BEFORE writing frame so prior APPLY pulses have already settled!)
            uint8_t applyBusy[3]{ 0, 0, 0 };
            bool forceRecovery = false;
            if ((framesSent & 1) == 0 && framesSent > 0) {
                uint8_t r23 = 0xFF, fm[3]{ 0xFF, 0xFF, 0xFF };
                if (ene.ReadModesAndApplyFlags(r23, fm, applyBusy)) {
                    usbFailStreak = 0;
                    const uint8_t expM[3] = {
                        useDirect ? (uint8_t)0x01 : ene.chMode[0],
                        useDirect ? (uint8_t)0x01 : ene.chMode[1],
                        useDirect ? (uint8_t)0x01 : ene.chMode[2]
                    };
                    bool drift = (ene.transport == TransportMode::CaptureE100)
                        ? (fm[0] != 0x01 || fm[1] != 0x01 || fm[2] != 0x01)
                        : (r23 != 0x04 || fm[0] != expM[0] || fm[1] != expM[1] || fm[2] != expM[2]);
                    if (drift) {
                        powerWatcher.RequestImmediateCheck();
                        // Zero-fight Pixel Refresh guard: if all 3 channels dropped to 0x00,
                        // verify VCP 0xD6 before re-enabling LEDs!
                        if (cfg.panelPowerGuard && fm[0] == 0x00 && fm[1] == 0x00 && fm[2] == 0x00) {
                            powerWatcher.ProbeSyncWait(800);
                            if (powerWatcher.IsPanelOff()) {
                                continue;
                            }
                        }
                        snprintf(lastReReason, sizeof(lastReReason), "PRE-23=%02X M=(%02X,%02X,%02X)!=exp(%02X,%02X,%02X)",
                                 r23, fm[0], fm[1], fm[2], expM[0], expM[1], expM[2]);
                        if (ene.transport == TransportMode::CaptureE100) {
                            ene.InitUsbControlDirect();
                        } else {
                            if (r23 != 0x04) ene.WriteU8(REG_LIVING_SWITCH, 0x04);
                            if (useDirect) {
                                uint8_t zero12[12]{};
                                ene.WriteRegs(REG_STATIC_CH0_RGB, zero12, 12);
                            }
                            for (int c = 0; c < ene.numControlBlocks && c < 3; ++c) {
                                if (r23 != 0x04 || fm[c] != expM[c]) {
                                    uint32_t base = evnia::kRegControlBase + (uint32_t)c * 0x10;
                                    ene.WriteU8(base + 0x00, 0x00);
                                    ene.WriteU8(base + 0x01, expM[c]);
                                    if (useDirect) {
                                        ene.WriteU8(base + 0x02, 0x02);
                                        ene.WriteU8(base + 0x03, 0x00);
                                        ene.WriteU8(base + 0x05, 0x05);
                                    }
                                    ene.WriteU8(base + 0x09, 0x00);
                                    ene.WriteU8(base + 0x0F, 0x01);
                                    ene.chMode[c] = expM[c];
                                }
                            }
                            ene.WaitApplyClear(16);
                        }
                        applyBusy[0] = applyBusy[1] = applyBusy[2] = 0;
                        forceRecovery = true;
                        ++reasserts;
                        if ((t0 - lastCaptureTime) >= std::chrono::seconds(3)) {
                            if (capReinit()) lastCaptureTime = std::chrono::steady_clock::now();
                        }
                    }
                } else {
                    ++usbFailStreak;
                }
            }

            bool forceHeartbeat = forceRecovery;
            bool writeOkFrame = useDirect
                ? ene.WriteDirectFrame(directBytes.data(), (uint32_t)directBytes.size(), forceHeartbeat)
                : ene.WriteZonesFrame(zones6RGB, spineRGB, activeEnableCenter, activeEnableBottom,
                                      cfg.mirrorHorizontal, cfg.applyDeltaThreshold, applyBusy, forceHeartbeat);
            if (!writeOkFrame) {
                ++writeErrors;
                ++usbFailStreak;
            } else if (!forceRecovery) {
                usbFailStreak = 0;
            }
            ++framesSent;

            if (usbFailStreak >= 3) {
                snprintf(lastReReason, sizeof(lastReReason), "USB-LOST->waiting");
                ene.CloseHandleOnly();
                const char* wakeReason = "USB-RECONNECTED";
                if (!waitForUsbAndArm(false, zones6RGB, spineRGB, &directBytes, &wakeReason)) {
                    break;
                }
                mon = ResolveTargetMonitor(cfg.monitorMatch);
                pacing = ComputeSubdividedPacing(cfg, mon.refreshHz);
                lastCcdFallbackTime = std::chrono::steady_clock::now();
                if (mon.matchedActivePath && capReinit()) {
                    lastCaptureTime = std::chrono::steady_clock::now();
                }
                usbFailStreak = 0;
                ++reasserts;
                snprintf(lastReReason, sizeof(lastReReason), "%s", wakeReason);
                continue;
            }

            auto now = std::chrono::steady_clock::now();
            bool finalFrame = (maxFrames > 0 && framesSent >= maxFrames);
            bool logDue = (cfg.logIntervalMs > 0 && (now - lastLogTime) >= std::chrono::milliseconds(cfg.logIntervalMs)) ||
                          forceRecovery || forceProfileLog || finalFrame;
            if (logDue) {
                lastLogTime = now;
                uint8_t hw23 = 0xFF, hw26 = 0xFF, hwM[3]{}, hwTL[3]{}, hwTR[3]{}, hwVC[3]{};
                ene.ReadHwState(hw23, hw26, hwM, hwTL, hwTR, hwVC);

                SYSTEMTIME st{};
                GetLocalTime(&st);
                const char* fmtStr = capIsHDR()
                    ? (mon.hdrActive ? (activeWgc ? "WGC-FP16(HDR scRGB)" : "DXGI-FP16(HDR scRGB)")
                                     : (activeWgc ? "WGC-FP16(SDR linear)" : "DXGI-FP16(SDR linear)"))
                    : "BGRA8(SDR)";

                char line[512]{};
                if (useDirect && directCount >= 46) {
                    auto lp = [&](int idx, int ch) -> unsigned { return (unsigned)directBytes[(size_t)idx * 3 + ch]; };
                    snprintf(line, sizeof(line),
                             "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | Mode=%s-%dLED | Profile=%s | Format=%s | Hz=%.1f FPS=%d Div=%d | Frames=%d Caps=%d Err=%d | Lit=%d/%d | "
                             "L=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u) R=(%u,%u,%u) SP_T=(%u,%u,%u) SP_B=(%u,%u,%u) BL=(%u,%u,%u) BR=(%u,%u,%u) | "
                             "Pwr=%s | HW[23=%02X ChM=(%02X,%02X,%02X) Re=%d LastRe=%s]\n",
                             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                             GetCurrentProcessId(), mon.hdrActive ? "HDR" : "SDR", directCount, activeProfileName.c_str(), fmtStr,
                             mon.refreshHz, pacing.effectiveFpsInt, pacing.divisor,
                             framesSent, captures, writeErrors, litZones, directCount,
                             lp(12,0), lp(12,1), lp(12,2),
                             lp(9,0),  lp(9,1),  lp(9,2),
                             lp(4,0),  lp(4,1),  lp(4,2),
                             lp(1,0),  lp(1,1),  lp(1,2),
                             lp(16,0), lp(16,1), lp(16,2),
                             lp(29,0), lp(29,1), lp(29,2),
                             lp(33,0), lp(33,1), lp(33,2),
                             lp(44,0), lp(44,1), lp(44,2),
                             powerWatcher.StateName(),
                             hw23, hwM[0], hwM[1], hwM[2],
                             reasserts, lastReReason);
                } else if (useDirect) {
                    snprintf(line, sizeof(line),
                             "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | Mode=%s-%dLED | Profile=%s | Format=%s | Hz=%.1f FPS=%d Div=%d | Frames=%d Caps=%d Err=%d | Lit=%d/%d | "
                             "Pwr=%s | HW[23=%02X ChM=(%02X,%02X,%02X) Re=%d LastRe=%s]\n",
                             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                             GetCurrentProcessId(), mon.hdrActive ? "HDR" : "SDR", directCount, activeProfileName.c_str(), fmtStr,
                             mon.refreshHz, pacing.effectiveFpsInt, pacing.divisor,
                             framesSent, captures, writeErrors, litZones, directCount,
                             powerWatcher.StateName(),
                             hw23, hwM[0], hwM[1], hwM[2],
                             reasserts, lastReReason);
                } else {
                    snprintf(line, sizeof(line),
                             "%04u-%02u-%02u %02u:%02u:%02u | PID=%lu | Mode=%s | Profile=%s | Format=%s | Hz=%.1f FPS=%d Div=%d | Frames=%d Caps=%d Err=%d | Lit=%d/7 | "
                             "TL=(%u,%u,%u) TM=(%u,%u,%u) TR=(%u,%u,%u) BL=(%u,%u,%u) BM=(%u,%u,%u) BR=(%u,%u,%u) VC=(%u,%u,%u) | "
                             "Pwr=%s | HW[23=%02X 26=%02X ChM=(%02X,%02X,%02X) E9TL=(%u,%u,%u) E9TR=(%u,%u,%u) VC=(%u,%u,%u) Re=%d LastRe=%s]\n",
                             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                             GetCurrentProcessId(), mon.hdrActive ? "HDR" : "SDR", activeProfileName.c_str(), fmtStr,
                             mon.refreshHz, pacing.effectiveFpsInt, pacing.divisor,
                             framesSent, captures, writeErrors, litZones,
                             zones6RGB[0], zones6RGB[1], zones6RGB[2],
                             zones6RGB[3], zones6RGB[4], zones6RGB[5],
                             zones6RGB[6], zones6RGB[7], zones6RGB[8],
                             zones6RGB[9], zones6RGB[10], zones6RGB[11],
                             zones6RGB[12], zones6RGB[13], zones6RGB[14],
                             zones6RGB[15], zones6RGB[16], zones6RGB[17],
                             spineRGB[0], spineRGB[1], spineRGB[2],
                             powerWatcher.StateName(),
                             hw23, hw26, hwM[0], hwM[1], hwM[2],
                             hwTL[0], hwTL[1], hwTL[2], hwTR[0], hwTR[1], hwTR[2], hwVC[0], hwVC[1], hwVC[2],
                             reasserts, lastReReason);
                }
                logger.WriteLine(line);
                if (wantConsole || maxFrames > 0) {
                    printf("%s", line);
                    fflush(stdout);
                }
            }
            if (finalFrame) break;
        }

        auto elapsed = std::chrono::steady_clock::now() - t0;
        if (elapsed < pacing.framePeriod) {
            std::this_thread::sleep_for(pacing.framePeriod - elapsed);
        }
    }

    printf("Exiting cleanly: sent=%d captures=%d writeErrors=%d shutdown=%d\n",
           framesSent, captures, writeErrors, g_shutdownRequested.load() ? 1 : 0);
    capReset();
    if (noOsdRestore || g_shutdownRequested.load() ||
        (hStopEvt && WaitForSingleObject(hStopEvt, 0) == WAIT_OBJECT_0)) {
        ene.ParkLedsOffAndClose();
    } else {
        ene.RestoreSnapshotAndClose();
    }
    return cleanupAndExit(writeErrors ? 4 : 0);
}
