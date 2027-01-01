#pragma once
// Native zero-dependency Windows WinUSB transport for Philips Evnia ENE Ambiglow MCUs (VID 0x0CF2).
//
// Why zero external DLLs?
//   Philips Evnia Ambiglow MCUs are WCID devices ("MSFT100") whose interface 0 automatically binds
//   Windows' built-in winusb.sys driver with no Zadig or proprietary vendor DLLs required.
//
// Register protocol (EP0 vendor control transfers):
//   Read : bmRequestType = 0xC0, bRequest = 0x81, wValue = (addr >> 16), wIndex = (addr & 0xFFFF)
//   Write: bmRequestType = 0x40, bRequest = 0x80, wValue = (addr >> 16), wIndex = (addr & 0xFFFF)
//   Max chunk size: 0x1000 (4096) bytes.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <setupapi.h>
#include <winusb.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ole32.lib")

namespace evnia {

static constexpr uint16_t kEneVendorId       = 0x0CF2;
static constexpr uint32_t kMaxCtrlChunk      = 0x1000;
static constexpr uint32_t kMaxZones          = 8;
static constexpr uint32_t kMaxDirectLeds     = 300;
static constexpr uint32_t kControlBlockSize  = 16;

// Known Ambiglow register addresses
static constexpr uint32_t kRegLivingSwitch   = 0x0023;
static constexpr uint32_t kRegChipId         = 0x4000;
static constexpr uint32_t kRegStaticColors46 = 0xC450; // Static mode host-writable per-LED RGB buffer
static constexpr uint32_t kRegControlBase    = 0xE020; // 16-byte control block per zone (A=E020, B=E030, C=E040...)
static constexpr uint32_t kRegZoneTable      = 0xE0A0; // u16 BE zone count, then u16 BE LED count per zone
static constexpr uint32_t kRegCaptureFrame   = 0xE100; // Capture-mode frame buffer
static constexpr uint32_t kRegFollowZones6   = 0xE900; // Legacy 6-zone FollowVideo buffer (18 bytes)
static constexpr uint32_t kRegStaticCh0Rgb   = 0xE980; // Legacy Ch0/Ch1/Ch2 static RGB triplet table

// WCID fallback interface GUID observed on ENE 6K7732 (0x0CF2:0xA201 MI_00)
static const GUID kFallbackEneInterfaceGuid = {
    0x6987B675, 0x8CBC, 0x4BD3, { 0xA5, 0x57, 0xC6, 0x27, 0xCE, 0xA2, 0x23, 0xDC }
};

struct EvniaModelProfile {
    uint16_t    pid;
    const char* name;
    const char* mcu;
    bool        useStaticC450;
    const char* colorOrder;
    uint16_t    defaultZones[3];
    uint8_t     defaultZoneCount;
};

static const EvniaModelProfile kKnownEvniaModels[] = {
    { 0xA201, "Evnia 34M2C8600",  "ENE 6K7732", true,  "RGB", { 14, 18, 14 }, 3 },
    { 0xB219, "Evnia 32M2N6901A", "ENE",        false, "RBG", { 18, 16,  0 }, 2 },
    { 0xB201, "Evnia 49M2C8900",  "ENE KB7730", false, "RGB", { 24, 20,  0 }, 2 },
};

inline const EvniaModelProfile* FindEvniaModelProfile(uint16_t pid) {
    for (const auto& m : kKnownEvniaModels) {
        if (m.pid == pid) return &m;
    }
    return nullptr;
}

inline bool IsValidColorOrder(const std::string& order) {
    if (order.size() != 3) return false;
    std::string s = order;
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    std::sort(s.begin(), s.end());
    return s == "BGR";
}

inline void ApplyColorOrder(uint8_t* rgb, size_t byteLen, const std::string& order) {
    if (order.size() != 3) return;
    std::string u = order;
    for (char& c : u) c = (char)std::toupper((unsigned char)c);
    if (u == "RGB" || !IsValidColorOrder(u)) return;
    int src[3] = {
        (u[0] == 'R') ? 0 : ((u[0] == 'G') ? 1 : 2),
        (u[1] == 'R') ? 0 : ((u[1] == 'G') ? 1 : 2),
        (u[2] == 'R') ? 0 : ((u[2] == 'G') ? 1 : 2)
    };
    for (size_t i = 0; i + 2 < byteLen; i += 3) {
        uint8_t orig[3] = { rgb[i + 0], rgb[i + 1], rgb[i + 2] };
        rgb[i + 0] = orig[src[0]];
        rgb[i + 1] = orig[src[1]];
        rgb[i + 2] = orig[src[2]];
    }
}

namespace detail {

inline std::wstring ToLowerW(std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

inline bool ExtractHexToken(const std::wstring& lowerHaystack, const wchar_t* prefix, uint16_t& outVal) {
    size_t pos = lowerHaystack.find(prefix);
    if (pos == std::wstring::npos) return false;
    pos += wcslen(prefix);
    if (pos + 4 > lowerHaystack.size()) return false;
    unsigned int v = 0;
    if (swscanf_s(lowerHaystack.c_str() + pos, L"%4x", &v) != 1) return false;
    outVal = (uint16_t)v;
    return true;
}

inline bool ReadGuidFromDevRegKey(HDEVINFO devInfo, SP_DEVINFO_DATA& devData, GUID& outGuid) {
    HKEY hKey = SetupDiOpenDevRegKey(devInfo, &devData, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (hKey == INVALID_HANDLE_VALUE) return false;

    wchar_t buf[512]{};
    DWORD type = 0;
    DWORD cb = sizeof(buf) - sizeof(wchar_t);
    LONG rc = RegQueryValueExW(hKey, L"DeviceInterfaceGUIDs", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb);
    if (rc != ERROR_SUCCESS || (type != REG_MULTI_SZ && type != REG_SZ) || !buf[0]) {
        memset(buf, 0, sizeof(buf));
        cb = sizeof(buf) - sizeof(wchar_t);
        rc = RegQueryValueExW(hKey, L"DeviceInterfaceGUID", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb);
    }
    RegCloseKey(hKey);

    if (rc == ERROR_SUCCESS && buf[0]) {
        if (SUCCEEDED(CLSIDFromString(buf, &outGuid))) {
            return true;
        }
    }
    return false;
}

struct CandidateDevice {
    uint16_t pid = 0;
    GUID     ifaceGuid{};
    bool     hasGuid = false;
    bool     isKnown = false;
};

inline std::wstring FindInterfacePathForGuid(const GUID& guid, uint16_t wantPid) {
    HDEVINFO ifInfo = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (ifInfo == INVALID_HANDLE_VALUE) return L"";

    wchar_t needle[32]{};
    swprintf_s(needle, L"vid_%04x&pid_%04x", kEneVendorId, wantPid);

    std::wstring matched;
    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(ifInfo, nullptr, &guid, i, &ifData); ++i) {
        DWORD reqBytes = 0;
        SetupDiGetDeviceInterfaceDetailW(ifInfo, &ifData, nullptr, 0, &reqBytes, nullptr);
        if (reqBytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;

        std::vector<uint8_t> detailBuf(reqBytes);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(ifInfo, &ifData, detail, reqBytes, nullptr, nullptr)) {
            std::wstring pathLow = ToLowerW(detail->DevicePath);
            if (pathLow.find(needle) != std::wstring::npos) {
                matched = detail->DevicePath;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(ifInfo);
    return matched;
}

} // namespace detail

class WinUsbEneDevice {
public:
    WinUsbEneDevice() = default;
    ~WinUsbEneDevice() { Close(); }

    WinUsbEneDevice(const WinUsbEneDevice&) = delete;
    WinUsbEneDevice& operator=(const WinUsbEneDevice&) = delete;

    bool IsOpen() const { return m_hWinUsb != nullptr && m_hFile != INVALID_HANDLE_VALUE; }
    uint16_t GetVid() const { return kEneVendorId; }
    uint16_t GetPid() const { return m_pid; }
    uint16_t GetChipId() const { return m_chipId; }
    DWORD GetLastErrorCode() const { return m_lastError; }
    const std::wstring& GetDevicePath() const { return m_devicePath; }

    bool Open(uint16_t preferredPid = 0) {
        Close();

        std::vector<detail::CandidateDevice> candidates;
        HDEVINFO devInfo = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (devInfo != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA devData{};
            devData.cbSize = sizeof(devData);
            for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &devData); ++i) {
                wchar_t instId[512]{};
                if (!SetupDiGetDeviceInstanceIdW(devInfo, &devData, instId, 512, nullptr)) continue;
                std::wstring instLow = detail::ToLowerW(instId);

                uint16_t vid = 0, pid = 0;
                if (!detail::ExtractHexToken(instLow, L"vid_", vid) || vid != kEneVendorId) continue;
                if (!detail::ExtractHexToken(instLow, L"pid_", pid)) continue;
                if (preferredPid != 0 && pid != preferredPid) continue;

                wchar_t svc[128]{};
                DWORD svcType = 0;
                if (!SetupDiGetDeviceRegistryPropertyW(devInfo, &devData, SPDRP_SERVICE, &svcType,
                                                       reinterpret_cast<PBYTE>(svc), sizeof(svc), nullptr)) {
                    continue;
                }
                if (detail::ToLowerW(svc) != L"winusb") continue;

                detail::CandidateDevice cand{};
                cand.pid = pid;
                cand.isKnown = (FindEvniaModelProfile(pid) != nullptr);
                cand.hasGuid = detail::ReadGuidFromDevRegKey(devInfo, devData, cand.ifaceGuid);
                candidates.push_back(cand);
            }
            SetupDiDestroyDeviceInfoList(devInfo);
        }

        // Prioritize known Evnia PIDs when preferredPid == 0
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            if (a.isKnown != b.isKnown) return a.isKnown > b.isKnown;
            return a.pid < b.pid;
        });

        // Fallback: if SetupDi property scan found nothing (rare), probe fallback GUID against known PIDs
        if (candidates.empty()) {
            if (preferredPid != 0) {
                candidates.push_back({ preferredPid, kFallbackEneInterfaceGuid, true, FindEvniaModelProfile(preferredPid) != nullptr });
            } else {
                for (const auto& m : kKnownEvniaModels) {
                    candidates.push_back({ m.pid, kFallbackEneInterfaceGuid, true, true });
                }
            }
        }

        for (const auto& cand : candidates) {
            std::vector<GUID> guidsToTry;
            if (cand.hasGuid) guidsToTry.push_back(cand.ifaceGuid);
            if (!cand.hasGuid || memcmp(&cand.ifaceGuid, &kFallbackEneInterfaceGuid, sizeof(GUID)) != 0) {
                guidsToTry.push_back(kFallbackEneInterfaceGuid);
            }

            for (const GUID& g : guidsToTry) {
                std::wstring path = detail::FindInterfacePathForGuid(g, cand.pid);
                if (path.empty()) continue;

                HANDLE hFile = CreateFileW(path.c_str(),
                                           GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr,
                                           OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                           nullptr);
                if (hFile == INVALID_HANDLE_VALUE) {
                    m_lastError = GetLastError();
                    continue;
                }

                WINUSB_INTERFACE_HANDLE hWinUsb = nullptr;
                if (!WinUsb_Initialize(hFile, &hWinUsb)) {
                    m_lastError = GetLastError();
                    CloseHandle(hFile);
                    continue;
                }

                ULONG timeoutMs = 1000;
                WinUsb_SetPipePolicy(hWinUsb, 0x00, PIPE_TRANSFER_TIMEOUT, sizeof(timeoutMs), &timeoutMs);

                m_hFile = hFile;
                m_hWinUsb = hWinUsb;
                m_pid = cand.pid;
                m_devicePath = path;

                uint8_t id2[2]{};
                if (ReadRegs(kRegChipId, id2, 2)) {
                    m_chipId = (uint16_t)(((uint16_t)id2[0] << 8) | id2[1]);
                    return true;
                }

                // Device didn't respond to register read — close and continue searching
                Close();
            }
        }

        return false;
    }

    void Close() {
        if (m_hWinUsb) {
            WinUsb_Free(m_hWinUsb);
            m_hWinUsb = nullptr;
        }
        if (m_hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(m_hFile);
            m_hFile = INVALID_HANDLE_VALUE;
        }
        m_pid = 0;
        m_chipId = 0;
        m_devicePath.clear();
    }

    bool ReadRegs(uint32_t addr, uint8_t* dst, uint32_t len) {
        if (!IsOpen() || !dst) return false;
        uint32_t offset = 0;
        while (offset < len) {
            uint32_t chunk = std::min(len - offset, kMaxCtrlChunk);
            WINUSB_SETUP_PACKET pkt{};
            pkt.RequestType = 0xC0; // Device-to-host | Vendor | Device
            pkt.Request     = 0x81; // Read EC register
            pkt.Value       = (USHORT)((addr >> 16) & 0xFFFF);
            pkt.Index       = (USHORT)(addr & 0xFFFF);
            pkt.Length      = (USHORT)chunk;

            ULONG transferred = 0;
            if (!WinUsb_ControlTransfer(m_hWinUsb, pkt, dst + offset, chunk, &transferred, nullptr) ||
                transferred != chunk) {
                m_lastError = GetLastError();
                return false;
            }
            offset += chunk;
        }
        return true;
    }

    bool WriteRegs(uint32_t addr, const uint8_t* src, uint32_t len) {
        if (!IsOpen() || !src) return false;
        uint32_t offset = 0;
        while (offset < len) {
            uint32_t chunk = std::min(len - offset, kMaxCtrlChunk);
            WINUSB_SETUP_PACKET pkt{};
            pkt.RequestType = 0x40; // Host-to-device | Vendor | Device
            pkt.Request     = 0x80; // Write EC register
            pkt.Value       = (USHORT)((addr >> 16) & 0xFFFF);
            pkt.Index       = (USHORT)(addr & 0xFFFF);
            pkt.Length      = (USHORT)chunk;

            ULONG transferred = 0;
            if (!WinUsb_ControlTransfer(m_hWinUsb, pkt, const_cast<PUCHAR>(src + offset), chunk, &transferred, nullptr) ||
                transferred != chunk) {
                m_lastError = GetLastError();
                return false;
            }
            offset += chunk;
        }
        return true;
    }

    bool WriteU8(uint32_t addr, uint8_t val) {
        return WriteRegs(addr, &val, 1);
    }

private:
    HANDLE                  m_hFile = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE m_hWinUsb = nullptr;
    uint16_t                m_pid = 0;
    uint16_t                m_chipId = 0;
    DWORD                   m_lastError = 0;
    std::wstring            m_devicePath;
};

} // namespace evnia
