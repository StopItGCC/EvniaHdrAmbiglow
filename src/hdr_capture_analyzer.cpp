// Standalone x64 C++/WinRT Full-Resolution HDR WGC Capture & Lighting Analyzer
// Uses Windows.Graphics.Capture (R16G16B16A16Float) without touching the monitor USB lighting controller.
// Zero interference with running HdrAmbiglow.exe daemon or VRR/G-SYNC.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

// ----------------- Precomputed 64K FP16 -> float LUT -----------------
static float g_fp16Lut[65536]{};

static void InitFp16Lut() {
    for (uint32_t h = 0; h < 65536u; ++h) {
        if (h & 0x8000u) {
            g_fp16Lut[h] = 0.0f;
            continue;
        }
        uint32_t e = (h >> 10) & 0x1Fu;
        uint32_t m = h & 0x03FFu;
        if (e == 0) {
            g_fp16Lut[h] = (m == 0) ? 0.0f : ldexpf((float)m, -24);
        } else if (e == 31) {
            g_fp16Lut[h] = 0.0f;
        } else {
            uint32_t f = ((e + 112u) << 23) | (m << 13);
            float v = 0.0f;
            memcpy(&v, &f, sizeof(v));
            g_fp16Lut[h] = v;
        }
    }
}

// ----------------- Exact Current Ambiglow v4 Zone Simulation -----------------
static constexpr int SIM_W = 96;
static constexpr int SIM_H = 40;
static constexpr int HM_W  = 86; // exact 40x40 blocks on 3440x1440
static constexpr int HM_H  = 36;
static constexpr int TOTAL_ZONES = 7;

struct CellSample {
    float r = 0, g = 0, b = 0, subPeak = 0;
};

struct RGBf {
    float r = 0, g = 0, b = 0;
};

struct ZoneSpec {
    const char* name;
    float fx, fy, rx, ry;
    float minX, maxX, minY, maxY;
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

struct EdgeSpec {
    const char* name;
    float x0, y0, x1, y1;
};

static const int NUM_EDGES = 6;
static const EdgeSpec kEdges[NUM_EDGES] = {
    { "EdgeL_Top",   0.00f, 0.02f, 0.08f, 0.48f },
    { "EdgeL_Bot",   0.00f, 0.52f, 0.08f, 0.95f },
    { "EdgeR_Top",   0.92f, 0.02f, 1.00f, 0.48f },
    { "EdgeR_Bot",   0.92f, 0.52f, 1.00f, 0.95f },
    { "EdgeTop_Mid", 0.25f, 0.00f, 0.75f, 0.10f },
    { "EdgeBot_Mid", 0.25f, 0.90f, 0.75f, 1.00f }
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

static void BuildPrecomputedZones(PrecomputedZone outZones[TOTAL_ZONES], int gridW, int gridH) {
    for (int zi = 0; zi < TOTAL_ZONES; ++zi) {
        const ZoneSpec& z = kZones[zi];
        PrecomputedZone& pz = outZones[zi];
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
    return (out < 0.012f) ? 0.0f : out;
}

static RGBf SampleZoneFast(const CellSample* grid, const PrecomputedZone& pz,
                           float sdrNits, float blackFloorNits, float satBoost,
                           float linearGamma, float brightness, float trackStrength,
                           float& outZoneNits) {
    outZoneNits = 0.0f;
    if (pz.invWMeanSum <= 0.0f) return { 0.0f, 0.0f, 0.0f };

    RGBf  meanNits{};
    RGBf  objNits{};
    float wObjSum = 0.0f;
    float top1 = 0.0f, top2 = 0.0f, top3 = 0.0f;

    const float nitsScale = 80.0f;
    const float hdrThresh = std::max(sdrNits, 80.0f) * 1.15f;
    constexpr float kInv18 = 1.0f / 18.0f;

    for (const ZoneTap& tap : pz.taps) {
        const CellSample& cs = grid[tap.cellIdx];
        float rn = cs.r * nitsScale;
        float gn = cs.g * nitsScale;
        float bn = cs.b * nitsScale;
        float subPkNits = cs.subPeak * nitsScale;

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
    outZoneNits = peakNits;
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

// ----------------- Helpers -----------------
static std::string ToLowerAscii(std::string s) {
    for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

static std::string GetForegroundExeName() {
    HWND hwnd = GetForegroundWindow();
    if (!hwnd) return "none";
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return "none";
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return "unknown";
    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    std::string out = "unknown";
    if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
        const wchar_t* slash = wcsrchr(path, L'\\');
        const wchar_t* base = slash ? (slash + 1) : path;
        int n = WideCharToMultiByte(CP_UTF8, 0, base, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) {
            out.assign((size_t)n - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, base, -1, &out[0], n, nullptr, nullptr);
        }
    }
    CloseHandle(hProc);
    return out;
}

static std::string ReadLiveLogSnapshot() {
    std::ifstream ifs("ambiglow_live.log", std::ios::binary);
    if (!ifs) return "";
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return line;
}

static bool ParseLiveLogRgb(const std::string& line, const char* key, int rgb[3]) {
    std::string pat = std::string(key) + "=(";
    size_t pos = line.find(pat);
    if (pos == std::string::npos) return false;
    int r = 0, g = 0, b = 0;
    if (sscanf_s(line.c_str() + pos + pat.size(), "%d,%d,%d", &r, &g, &b) == 3) {
        rgb[0] = r; rgb[1] = g; rgb[2] = b;
        return true;
    }
    return false;
}

static std::string CsvQuote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else if (c == '\r' || c == '\n') out += ' ';
        else out += c;
    }
    out += '"';
    return out;
}

static inline uint8_t ToneMapNitsToSrgb(float nits) {
    if (nits <= 0.0f) return 0;
    float c = nits / 160.0f;
    c = c / (1.0f + 0.35f * c);
    if (c < 0.0f) c = 0.0f;
    if (c > 1.0f) c = 1.0f;
    float srgb = powf(c, 1.0f / 2.2f);
    int v = (int)std::lround(srgb * 255.0f);
    return (uint8_t)std::clamp(v, 0, 255);
}

static inline float PerceptualT(float nits) {
    if (nits <= 0.0f) return 0.0f;
    float x = nits / (nits + 160.0f);
    return powf(std::clamp(x, 0.0f, 1.0f), 0.45f);
}

static bool SavePngBgra(IWICImagingFactory* wic, const fs::path& path,
                        int w, int h, const uint8_t* bgra) {
    if (!wic || !bgra || w <= 0 || h <= 0) return false;
    ComPtr<IWICStream> stream;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr)) return false;
    hr = stream->InitializeFromFilename(path.wstring().c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapEncoder> enc;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (FAILED(hr)) return false;
    hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = enc->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return false;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return false;
    hr = frame->SetSize((UINT)w, (UINT)h);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&pf);
    if (FAILED(hr)) return false;
    UINT stride = (UINT)w * 4u;
    hr = frame->WritePixels((UINT)h, stride, stride * (UINT)h, const_cast<BYTE*>(bgra));
    if (FAILED(hr)) return false;
    hr = frame->Commit();
    if (FAILED(hr)) return false;
    hr = enc->Commit();
    return SUCCEEDED(hr);
}

static void DrawRectOutline(std::vector<uint8_t>& bgra, int w, int h,
                            int x0, int y0, int x1, int y1,
                            uint8_t r, uint8_t g, uint8_t b, int thickness) {
    x0 = std::clamp(x0, 0, w - 1);
    x1 = std::clamp(x1, 0, w - 1);
    y0 = std::clamp(y0, 0, h - 1);
    y1 = std::clamp(y1, 0, h - 1);
    auto setPx = [&](int x, int y) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 4u;
        bgra[idx + 0] = b;
        bgra[idx + 1] = g;
        bgra[idx + 2] = r;
        bgra[idx + 3] = 255;
    };
    for (int t = 0; t < thickness; ++t) {
        for (int x = x0; x <= x1; ++x) {
            setPx(x, y0 + t);
            setPx(x, y1 - t);
        }
        for (int y = y0; y <= y1; ++y) {
            setPx(x0 + t, y);
            setPx(x1 - t, y);
        }
    }
}

static BOOL CALLBACK FindPrimaryProc(HMONITOR hm, HDC, LPRECT, LPARAM lParam) {
    HMONITOR* out = reinterpret_cast<HMONITOR*>(lParam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hm, &mi)) {
        if (mi.dwFlags & MONITORINFOF_PRIMARY) {
            *out = hm;
            return FALSE;
        }
        if (!*out) *out = hm;
    }
    return TRUE;
}

static float QueryPrimarySdrWhiteNits() {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || np == 0)
        return 160.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
        return 160.0f;
    for (UINT32 i = 0; i < np; ++i) {
        DISPLAYCONFIG_SDR_WHITE_LEVEL sdr{};
        sdr.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        sdr.header.size = sizeof(sdr);
        sdr.header.adapterId = paths[i].targetInfo.adapterId;
        sdr.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&sdr.header) == ERROR_SUCCESS && sdr.SDRWhiteLevel > 0) {
            return (sdr.SDRWhiteLevel / 1000.0f) * 80.0f;
        }
    }
    return 160.0f;
}

// ----------------- Per-Frame Record & Spatial Accumulator -----------------
struct FrameStats {
    int sec = 0;
    std::string fgExe;
    bool isTarget = false;
    float p10 = 0, p50 = 0, p90 = 0, p98 = 0, p995 = 0, maxNits = 0;
    int simRgb[TOTAL_ZONES][3]{};
    float simNits[TOTAL_ZONES]{};
    float edgeMeanRgb[NUM_EDGES][3]{};
    float edgePeakNits[NUM_EDGES]{};
    int liveRgb[TOTAL_ZONES][3]{};
    bool hasLiveRgb[TOTAL_ZONES]{};
    std::string liveLine;
};

struct HmAccum {
    double sumR = 0, sumG = 0, sumB = 0;
    double sumR2 = 0, sumG2 = 0, sumB2 = 0;
    double sumNits = 0;
    double sumLinR = 0, sumLinG = 0, sumLinB = 0;
    double sumPurity = 0;
    float  maxNits = 0;
    int    count = 0;
};

struct UiBox {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int cells = 0;
    double meanNits = 0, meanR = 0, meanG = 0, meanB = 0, meanStd = 0;
};

struct RectF {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float Area() const { return std::max(0.0f, x1 - x0) * std::max(0.0f, y1 - y0); }
};

static void DrawFilledRectBlend(std::vector<uint8_t>& bgra, int w, int h,
                                int x0, int y0, int x1, int y1,
                                uint8_t r, uint8_t g, uint8_t b, float alpha) {
    x0 = std::clamp(x0, 0, w - 1);
    x1 = std::clamp(x1, 0, w - 1);
    y0 = std::clamp(y0, 0, h - 1);
    y1 = std::clamp(y1, 0, h - 1);
    float inv = 1.0f - alpha;
    for (int y = y0; y <= y1; ++y) {
        uint8_t* row = bgra.data() + (size_t)y * (size_t)w * 4u;
        for (int x = x0; x <= x1; ++x) {
            row[x * 4 + 0] = (uint8_t)(row[x * 4 + 0] * inv + b * alpha);
            row[x * 4 + 1] = (uint8_t)(row[x * 4 + 1] * inv + g * alpha);
            row[x * 4 + 2] = (uint8_t)(row[x * 4 + 2] * inv + r * alpha);
        }
    }
}

static void DrawFilledDot(std::vector<uint8_t>& bgra, int w, int h,
                          int cx, int cy, int halfSize,
                          uint8_t r, uint8_t g, uint8_t b) {
    for (int y = cy - halfSize; y <= cy + halfSize; ++y) {
        if (y < 0 || y >= h) continue;
        uint8_t* row = bgra.data() + (size_t)y * (size_t)w * 4u;
        for (int x = cx - halfSize; x <= cx + halfSize; ++x) {
            if (x < 0 || x >= w) continue;
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
}

static bool IsTargetAlive(HANDLE& cachedProc, DWORD targetPid, const std::string& targetLower) {
    if (targetPid > 0) {
        if (!cachedProc) {
            cachedProc = OpenProcess(SYNCHRONIZE, FALSE, targetPid);
            if (!cachedProc) {
                DWORD err = GetLastError();
                if (err == ERROR_INVALID_PARAMETER) return false;
            }
        }
        if (cachedProc) {
            return WaitForSingleObject(cachedProc, 0) == WAIT_TIMEOUT;
        }
    }
    if (targetLower.empty()) return true;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;
    bool found = false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            int n = WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                std::string name((size_t)n - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, &name[0], n, nullptr, nullptr);
                if (ToLowerAscii(name) == targetLower) {
                    found = true;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static bool CanMergeRects(const RectF& a, const RectF& b, float gap, float maxArea) {
    if (a.x1 + gap < b.x0 || b.x1 + gap < a.x0) return false;
    if (a.y1 + gap < b.y0 || b.y1 + gap < a.y0) return false;
    RectF u{ std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
    return u.Area() <= maxArea;
}

static std::string FileStemFromExe(const std::string& exe) {
    std::string s = exe;
    size_t pos = s.find_last_of("\\/");
    if (pos != std::string::npos) s = s.substr(pos + 1);
    size_t dot = s.find_last_of('.');
    if (dot != std::string::npos) s = s.substr(0, dot);
    return s;
}

static double HistogramPercentile(const std::vector<uint64_t>& bins, uint64_t total, double pct) {
    if (total == 0) return 0.0;
    uint64_t target = (uint64_t)((pct / 100.0) * (double)total);
    uint64_t acc = 0;
    for (size_t i = 0; i < bins.size(); ++i) {
        acc += bins[i];
        if (acc >= target) {
            return (i == bins.size() - 1) ? 1024.0 : ((double)i * 0.5);
        }
    }
    return 1024.0;
}

int main(int argc, char** argv) {
    int seconds = 60;
    std::string outDirStr = "";
    bool autoProfile = false;
    bool forceOverwrite = false;
    bool saveAllKeyframes = false;
    std::string targetExe = "";
    DWORD targetPid = 0;
    std::string displayName = "";
    std::string profileOutStr = "";

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::clamp(std::stoi(argv[++i]), 5, 600);
        else if (a == "--outdir" && i + 1 < argc) outDirStr = argv[++i];
        else if (a == "--auto-profile") autoProfile = true;
        else if (a == "--target" && i + 1 < argc) targetExe = argv[++i];
        else if (a == "--target-pid" && i + 1 < argc) targetPid = (DWORD)std::stoul(argv[++i]);
        else if (a == "--display-name" && i + 1 < argc) displayName = argv[++i];
        else if (a == "--profile-out" && i + 1 < argc) profileOutStr = argv[++i];
        else if (a == "--force") forceOverwrite = true;
        else if (a == "--save-all-keyframes") saveAllKeyframes = true;
    }

    const std::string targetLower = ToLowerAscii(targetExe);
    const std::string targetStem = !targetExe.empty() ? FileStemFromExe(targetExe) : "capture";
    if (outDirStr.empty()) {
        outDirStr = !targetExe.empty() ? ("captures\\" + targetStem) : "captures\\capture_60s";
    }
    if (displayName.empty()) displayName = targetStem;
    if (!autoProfile) saveAllKeyframes = true;

    if (autoProfile && !profileOutStr.empty() && !forceOverwrite && fs::exists(profileOutStr)) {
        printf("Profile already exists: %s (pass --force to overwrite). Exiting cleanly.\n", profileOutStr.c_str());
        return 0;
    }

    fs::path outDir(outDirStr);
    std::error_code ec;
    fs::create_directories(outDir, ec);
    if (ec) {
        printf("ERROR: Failed to create outdir '%s': %s\n", outDirStr.c_str(), ec.message().c_str());
        return 1;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    InitFp16Lut();

    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) {
        printf("ERROR: CoCreateInstance(WICImagingFactory) failed: 0x%08lX\n", hr);
        return 2;
    }

    HMONITOR hm = nullptr;
    EnumDisplayMonitors(nullptr, nullptr, FindPrimaryProc, reinterpret_cast<LPARAM>(&hm));
    if (!hm) {
        printf("ERROR: No primary monitor found.\n");
        return 3;
    }
    float sdrNits = QueryPrimarySdrWhiteNits();

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                           D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) {
        printf("ERROR: D3D11CreateDevice failed: 0x%08lX\n", hr);
        return 4;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    hr = dev.As(&dxgiDev);
    if (FAILED(hr)) return 4;

    winrt::com_ptr<::IInspectable> insp;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), insp.put());
    if (FAILED(hr) || !insp) {
        printf("ERROR: CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08lX\n", hr);
        return 4;
    }
    auto winrtDev = insp.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framePool{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{ nullptr };
    std::atomic<bool> itemClosed{ false };

    int capW = 0, capH = 0;
    try {
        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
            ::IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForMonitor(
            hm,
            winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
            winrt::put_abi(item)));
        item.Closed([&itemClosed](auto&&, auto&&) { itemClosed.store(true); });

        auto sz = item.Size();
        capW = sz.Width;
        capH = sz.Height;

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsMethodPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureAccess", L"RequestAccessAsync")) {
                auto op = winrt::Windows::Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
                    winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind::Borderless);
                (void)op.get();
            }
        } catch (...) {}

        framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDev,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float,
            2,
            sz);
        session = framePool.CreateCaptureSession(item);
        try { session.IsCursorCaptureEnabled(false); } catch (...) {}
        try { session.IsBorderRequired(false); } catch (...) {}
        session.StartCapture();
    } catch (const winrt::hresult_error& e) {
        printf("ERROR: WGC init failed: 0x%08lX\n", (unsigned long)e.code());
        return 5;
    }

    printf("HdrCaptureAnalyzer ready: %dx%d FP16 HDR | SDRWhite=%.1f nits | Duration=%ds | Mode=%s | Target=%s | Out=%s\n",
           capW, capH, sdrNits, seconds, autoProfile ? "AUTO-PROFILE" : "MANUAL",
           targetExe.empty() ? "auto-foreground" : targetExe.c_str(), outDirStr.c_str());

    ComPtr<ID3D11Texture2D> stageTex;
    int stageW = 0, stageH = 0;

    PrecomputedZone preZones[TOTAL_ZONES]{};
    BuildPrecomputedZones(preZones, SIM_W, SIM_H);

    // Working buffers
    std::vector<CellSample> simGrid(SIM_W * SIM_H);
    std::vector<int> simCount(SIM_W * SIM_H);
    std::vector<HmAccum> hmAll(HM_W * HM_H);
    std::vector<HmAccum> hmTarget(HM_W * HM_H);
    std::vector<uint64_t> hist(2049, 0);

    std::vector<FrameStats> timeline;
    timeline.reserve((size_t)seconds);

    std::vector<uint8_t> midTargetBgra;
    std::vector<uint8_t> midAnyBgra;
    int midW = 0, midH = 0;
    int midTargetSec = -1;
    int midAnySec = -1;
    int targetFrameCount = 0;
    int targetKeyframeSecs[] = { 5, 15, 25, 35, 45, 55 };

    // Precompute edge pixel bounds
    struct PixBox { int x0, y0, x1, y1; };
    auto makeEdgeBox = [&](const EdgeSpec& e, int w, int h) -> PixBox {
        return {
            std::clamp((int)std::floor(e.x0 * w), 0, w - 1),
            std::clamp((int)std::floor(e.y0 * h), 0, h - 1),
            std::clamp((int)std::ceil(e.x1 * w), 1, w),
            std::clamp((int)std::ceil(e.y1 * h), 1, h)
        };
    };

    HANDLE cachedTargetProc = nullptr;
    const auto wallStart = std::chrono::steady_clock::now();
    const int maxWallSec = 720;
    const int maxAttempts = autoProfile ? 3 : 1;
    int staticCount = 0;
    std::vector<double> cellStd(HM_W * HM_H, 0.0);
    std::vector<double> cellMeanNits(HM_W * HM_H, 0.0);
    std::vector<uint8_t> isStatic(HM_W * HM_H, 0);
    bool useTargetHm = false;
    bool autoProfileSucceeded = false;
    bool targetExited = false;
    DXGI_FORMAT seenFmt = DXGI_FORMAT_UNKNOWN;

    for (int attempt = 1; attempt <= maxAttempts; ++attempt) {
        std::fill(hmAll.begin(), hmAll.end(), HmAccum{});
        std::fill(hmTarget.begin(), hmTarget.end(), HmAccum{});
        timeline.clear();
        midTargetBgra.clear();
        midAnyBgra.clear();
        midW = midH = 0;
        midTargetSec = midAnySec = -1;
        targetFrameCount = 0;

        if (autoProfile) {
            printf("=== Auto-profile attempt %d/%d for '%s' (target=%s, pid=%lu) ===\n",
                   attempt, maxAttempts, displayName.c_str(),
                   targetExe.empty() ? "any" : targetExe.c_str(), (unsigned long)targetPid);
        }

        const auto tStart = std::chrono::steady_clock::now();
        int collected = 0;
        auto nextSampleTime = tStart;

        while (collected < seconds) {
            auto nowWall = std::chrono::steady_clock::now();
            if (autoProfile && std::chrono::duration_cast<std::chrono::seconds>(nowWall - wallStart).count() >= maxWallSec) {
                printf("AUTO-PROFILE: Wall-clock timeout (%ds) reached.\n", maxWallSec);
                break;
            }
            if (itemClosed.load()) {
                printf("WARN: WGC item closed at collected=%d\n", collected);
                break;
            }
            if (autoProfile && !IsTargetAlive(cachedTargetProc, targetPid, targetLower)) {
                printf("AUTO-PROFILE: Target process exited cleanly; aborting without writing profile.\n");
                targetExited = true;
                break;
            }

            if (autoProfile) {
                std::string fgCheck = GetForegroundExeName();
                std::string fgCheckLow = ToLowerAscii(fgCheck);
                if (!targetLower.empty() && fgCheckLow != targetLower) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                    nextSampleTime = std::chrono::steady_clock::now();
                    continue;
                }
                if (nowWall < nextSampleTime) {
                    std::this_thread::sleep_until(nextSampleTime);
                }
                nextSampleTime = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
            } else {
                auto targetTime = tStart + std::chrono::milliseconds((int64_t)collected * 1000LL);
                if (nowWall < targetTime) {
                    std::this_thread::sleep_until(targetTime);
                }
            }

            int sec = collected + 1;

            // Wait up to 2500ms for a fresh frame
            winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame latest{ nullptr };
            auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
            while (std::chrono::steady_clock::now() < waitDeadline) {
                for (int d = 0; d < 8; ++d) {
                    auto f = framePool.TryGetNextFrame();
                    if (!f) break;
                    if (latest) latest.Close();
                    latest = f;
                }
                if (latest) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }

            if (!latest) {
                if (!autoProfile) {
                    printf("[%02d/%02ds] WARN: No frame received within 2.5s\n", sec, seconds);
                    collected++;
                }
                continue;
            }

            auto csz = latest.ContentSize();
            if (csz.Width > 0 && csz.Height > 0 && (csz.Width != capW || csz.Height != capH)) {
                capW = csz.Width;
                capH = csz.Height;
                framePool.Recreate(
                    winrtDev,
                    winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float,
                    2, csz);
            }

            auto surface = latest.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> frameTex;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&frameTex))) || !frameTex) {
                latest.Close();
                if (!autoProfile) collected++;
                continue;
            }

            D3D11_TEXTURE2D_DESC fd{};
            frameTex->GetDesc(&fd);
            if (fd.Format != seenFmt) {
                seenFmt = fd.Format;
                printf("Active WGC format: fmt=%u (%ux%u) %s\n",
                       (unsigned)fd.Format, fd.Width, fd.Height,
                       fd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "FP16 HDR scRGB" : "NON-FP16!");
            }
            if (fd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
                printf("[%02d/%02ds] ERROR: Unexpected non-FP16 format %u\n", sec, seconds, (unsigned)fd.Format);
                latest.Close();
                if (!autoProfile) collected++;
                continue;
            }

            if (!stageTex || stageW != (int)fd.Width || stageH != (int)fd.Height) {
                stageTex.Reset();
                D3D11_TEXTURE2D_DESC sd = fd;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stageTex))) {
                    printf("ERROR: CreateTexture2D staging failed\n");
                    latest.Close();
                    break;
                }
                stageW = (int)fd.Width;
                stageH = (int)fd.Height;
            }

            ctx->CopyResource(stageTex.Get(), frameTex.Get());
            latest.Close();

            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(ctx->Map(stageTex.Get(), 0, D3D11_MAP_READ, 0, &map))) {
                printf("[%02d/%02ds] WARN: Map failed\n", sec, seconds);
                if (!autoProfile) collected++;
                continue;
            }

            std::string fgExe = GetForegroundExeName();
            std::string fgLow = ToLowerAscii(fgExe);
            bool isTargetFg = !targetLower.empty()
                ? (fgLow == targetLower)
                : (!fgLow.empty() && fgLow != "none" && fgLow != "unknown");
            std::string liveLine = ReadLiveLogSnapshot();

            FrameStats fsRec{};
            fsRec.sec = sec;
            fsRec.fgExe = fgExe;
            fsRec.isTarget = isTargetFg;
            fsRec.liveLine = liveLine;
            const char* zKeys[TOTAL_ZONES] = { "TL", "TM", "TR", "BL", "BM", "BR", "VC" };
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                fsRec.hasLiveRgb[z] = ParseLiveLogRgb(liveLine, zKeys[z], fsRec.liveRgb[z]);
            }

            std::fill(simGrid.begin(), simGrid.end(), CellSample{});
            std::fill(simCount.begin(), simCount.end(), 0);
            std::fill(hist.begin(), hist.end(), 0);

            struct CellTmp {
                double sumR = 0, sumG = 0, sumB = 0;
                double sumNits = 0, sumPurity = 0;
                float maxNits = 0;
                int cnt = 0;
            };
            std::vector<CellTmp> hmTmp(HM_W * HM_H);

            PixBox edgeBoxes[NUM_EDGES];
            double edgeSumR[NUM_EDGES]{}, edgeSumG[NUM_EDGES]{}, edgeSumB[NUM_EDGES]{};
            float  edgeMaxN[NUM_EDGES]{};
            int    edgeCnt[NUM_EDGES]{};
            for (int e = 0; e < NUM_EDGES; ++e) edgeBoxes[e] = makeEdgeBox(kEdges[e], stageW, stageH);

            const int halfW = stageW / 2;
            const int halfH = stageH / 2;
            bool saveKf = false;
            if (saveAllKeyframes) {
                for (int ks : targetKeyframeSecs) {
                    if (sec == ks) { saveKf = true; break; }
                }
            }
            bool wantMidTarget = isTargetFg && (std::abs(sec - (seconds / 2)) < std::abs(midTargetSec - (seconds / 2)) || midTargetSec < 0);
            bool wantMidAny = (std::abs(sec - (seconds / 2)) < std::abs(midAnySec - (seconds / 2)) || midAnySec < 0);
            bool buildBgra = saveKf || wantMidTarget || wantMidAny;
            std::vector<uint8_t> kfBgra;
            if (buildBgra) kfBgra.resize((size_t)halfW * (size_t)halfH * 4u);

            float frameMaxNits = 0.0f;
            uint64_t totalPx = 0;

            std::vector<int> xToSim(stageW), xToHm(stageW);
            for (int x = 0; x < stageW; ++x) {
                xToSim[x] = std::min(SIM_W - 1, (x * SIM_W) / stageW);
                xToHm[x]  = std::min(HM_W - 1, (x * HM_W) / stageW);
            }

            for (int y = 0; y < stageH; ++y) {
                const uint16_t* row = (const uint16_t*)((const uint8_t*)map.pData + (size_t)y * (size_t)map.RowPitch);
                const int sy = std::min(SIM_H - 1, (y * SIM_H) / stageH);
                const int hy = std::min(HM_H - 1, (y * HM_H) / stageH);
                const int simRowBase = sy * SIM_W;
                const int hmRowBase  = hy * HM_W;

                bool rowEdge[NUM_EDGES];
                for (int e = 0; e < NUM_EDGES; ++e) rowEdge[e] = (y >= edgeBoxes[e].y0 && y < edgeBoxes[e].y1);

                for (int x = 0; x < stageW; ++x) {
                    const uint16_t* px = row + (size_t)x * 4u;
                    float r = g_fp16Lut[px[0]];
                    float g = g_fp16Lut[px[1]];
                    float b = g_fp16Lut[px[2]];

                    float pkVal = std::max({ r, g, b });
                    float pkNits = pkVal * 80.0f;
                    float mnNits = std::min({ r, g, b }) * 80.0f;

                    if (pkNits > frameMaxNits) frameMaxNits = pkNits;
                    int bin = (int)(pkNits * 2.0f);
                    if (bin < 0) bin = 0;
                    if (bin > 2048) bin = 2048;
                    hist[(size_t)bin]++;
                    totalPx++;

                    int sIdx = simRowBase + xToSim[x];
                    CellSample& cs = simGrid[(size_t)sIdx];
                    cs.r += r; cs.g += g; cs.b += b;
                    if (pkVal > cs.subPeak) cs.subPeak = pkVal;
                    simCount[(size_t)sIdx]++;

                    int hIdx = hmRowBase + xToHm[x];
                    CellTmp& ht = hmTmp[(size_t)hIdx];
                    ht.sumR += r * 80.0f;
                    ht.sumG += g * 80.0f;
                    ht.sumB += b * 80.0f;
                    ht.sumNits += pkNits;
                    if (pkNits > ht.maxNits) ht.maxNits = pkNits;
                    if (pkNits > 0.5f) ht.sumPurity += (double)((pkNits - mnNits) / pkNits);
                    ht.cnt++;

                    for (int e = 0; e < NUM_EDGES; ++e) {
                        if (rowEdge[e] && x >= edgeBoxes[e].x0 && x < edgeBoxes[e].x1) {
                            edgeSumR[e] += r * 80.0f;
                            edgeSumG[e] += g * 80.0f;
                            edgeSumB[e] += b * 80.0f;
                            if (pkNits > edgeMaxN[e]) edgeMaxN[e] = pkNits;
                            edgeCnt[e]++;
                        }
                    }
                }

                if (buildBgra && (y & 1) == 0 && (y / 2) < halfH) {
                    const uint16_t* row1 = (y + 1 < stageH)
                        ? (const uint16_t*)((const uint8_t*)map.pData + (size_t)(y + 1) * (size_t)map.RowPitch)
                        : row;
                    uint8_t* dst = kfBgra.data() + (size_t)(y / 2) * (size_t)halfW * 4u;
                    for (int hx = 0; hx < halfW; ++hx) {
                        int x0 = hx * 2;
                        int x1 = std::min(x0 + 1, stageW - 1);
                        float ar = 0.25f * (g_fp16Lut[row[x0 * 4 + 0]] + g_fp16Lut[row[x1 * 4 + 0]] +
                                            g_fp16Lut[row1[x0 * 4 + 0]] + g_fp16Lut[row1[x1 * 4 + 0]]) * 80.0f;
                        float ag = 0.25f * (g_fp16Lut[row[x0 * 4 + 1]] + g_fp16Lut[row[x1 * 4 + 1]] +
                                            g_fp16Lut[row1[x0 * 4 + 1]] + g_fp16Lut[row1[x1 * 4 + 1]]) * 80.0f;
                        float ab = 0.25f * (g_fp16Lut[row[x0 * 4 + 2]] + g_fp16Lut[row[x1 * 4 + 2]] +
                                            g_fp16Lut[row1[x0 * 4 + 2]] + g_fp16Lut[row1[x1 * 4 + 2]]) * 80.0f;
                        dst[hx * 4 + 0] = ToneMapNitsToSrgb(ab);
                        dst[hx * 4 + 1] = ToneMapNitsToSrgb(ag);
                        dst[hx * 4 + 2] = ToneMapNitsToSrgb(ar);
                        dst[hx * 4 + 3] = 255;
                    }
                }
            }

            ctx->Unmap(stageTex.Get(), 0);

            fsRec.p10     = (float)HistogramPercentile(hist, totalPx, 10.0);
            fsRec.p50     = (float)HistogramPercentile(hist, totalPx, 50.0);
            fsRec.p90     = (float)HistogramPercentile(hist, totalPx, 90.0);
            fsRec.p98     = (float)HistogramPercentile(hist, totalPx, 98.0);
            fsRec.p995    = (float)HistogramPercentile(hist, totalPx, 99.5);
            fsRec.maxNits = frameMaxNits;

            // In auto-profile mode, skip pure black loading frames
            if (autoProfile && fsRec.p98 < 0.8f) {
                continue;
            }

            for (size_t i = 0; i < simGrid.size(); ++i) {
                if (simCount[i] > 0) {
                    float inv = 1.0f / (float)simCount[i];
                    simGrid[i].r *= inv;
                    simGrid[i].g *= inv;
                    simGrid[i].b *= inv;
                }
            }

            for (int z = 0; z < TOTAL_ZONES; ++z) {
                float zn = 0.0f;
                RGBf out = SampleZoneFast(simGrid.data(), preZones[z], sdrNits, 1.60f, 1.45f, 1.25f, 1.00f, 0.80f, zn);
                fsRec.simRgb[z][0] = std::clamp((int)std::lround(out.r * 255.0f), 0, 255);
                fsRec.simRgb[z][1] = std::clamp((int)std::lround(out.g * 255.0f), 0, 255);
                fsRec.simRgb[z][2] = std::clamp((int)std::lround(out.b * 255.0f), 0, 255);
                fsRec.simNits[z] = zn;
            }

            for (int e = 0; e < NUM_EDGES; ++e) {
                if (edgeCnt[e] > 0) {
                    double inv = 1.0 / (double)edgeCnt[e];
                    fsRec.edgeMeanRgb[e][0] = (float)(edgeSumR[e] * inv);
                    fsRec.edgeMeanRgb[e][1] = (float)(edgeSumG[e] * inv);
                    fsRec.edgeMeanRgb[e][2] = (float)(edgeSumB[e] * inv);
                    fsRec.edgePeakNits[e] = edgeMaxN[e];
                }
            }

            for (int i = 0; i < HM_W * HM_H; ++i) {
                const CellTmp& ht = hmTmp[(size_t)i];
                if (ht.cnt <= 0) continue;
                double inv = 1.0 / (double)ht.cnt;
                double mr = ht.sumR * inv;
                double mg = ht.sumG * inv;
                double mb = ht.sumB * inv;
                double mn = ht.sumNits * inv;
                double mp = ht.sumPurity * inv;
                double tr = PerceptualT((float)mr);
                double tg = PerceptualT((float)mg);
                double tb = PerceptualT((float)mb);

                auto addAcc = [&](HmAccum& a) {
                    a.sumR += tr; a.sumG += tg; a.sumB += tb;
                    a.sumR2 += tr * tr; a.sumG2 += tg * tg; a.sumB2 += tb * tb;
                    a.sumLinR += mr; a.sumLinG += mg; a.sumLinB += mb;
                    a.sumNits += mn;
                    a.sumPurity += mp;
                    if (ht.maxNits > a.maxNits) a.maxNits = ht.maxNits;
                    a.count++;
                };
                addAcc(hmAll[(size_t)i]);
                if (isTargetFg) addAcc(hmTarget[(size_t)i]);
            }
            if (isTargetFg) targetFrameCount++;

            if (saveKf && !kfBgra.empty()) {
                char fname[64]{};
                snprintf(fname, sizeof(fname), "frame_%02ds.png", sec);
                if (!SavePngBgra(wic.Get(), outDir / fname, halfW, halfH, kfBgra.data())) {
                    printf("WARN: Failed to save %s\n", fname);
                }
            }
            if (wantMidTarget && !kfBgra.empty()) {
                midTargetBgra = kfBgra;
                midTargetSec = sec;
                midW = halfW;
                midH = halfH;
            }
            if (wantMidAny && !kfBgra.empty()) {
                midAnyBgra = kfBgra;
                midAnySec = sec;
                if (midW == 0) { midW = halfW; midH = halfH; }
            }

            timeline.push_back(fsRec);
            collected++;
            if (sec == 1 || sec % 5 == 0 || sec == seconds) {
                printf("[%02d/%02ds] fg=%s | p50=%.1f p98=%.1f max=%.0f nits | simTL=(%d,%d,%d) simTR=(%d,%d,%d) simBL=(%d,%d,%d) simBR=(%d,%d,%d) simVC=(%d,%d,%d)\n",
                       sec, seconds, fgExe.c_str(), fsRec.p50, fsRec.p98, fsRec.maxNits,
                       fsRec.simRgb[0][0], fsRec.simRgb[0][1], fsRec.simRgb[0][2],
                       fsRec.simRgb[2][0], fsRec.simRgb[2][1], fsRec.simRgb[2][2],
                       fsRec.simRgb[3][0], fsRec.simRgb[3][1], fsRec.simRgb[3][2],
                       fsRec.simRgb[5][0], fsRec.simRgb[5][1], fsRec.simRgb[5][2],
                       fsRec.simRgb[6][0], fsRec.simRgb[6][1], fsRec.simRgb[6][2]);
            }
        }

        if (targetExited || timeline.empty()) break;

        // Evaluate temporal stdRGB & dynamic ratio for this attempt
        useTargetHm = (targetFrameCount >= 5);
        const std::vector<HmAccum>& hmEval = useTargetHm ? hmTarget : hmAll;
        std::fill(cellStd.begin(), cellStd.end(), 0.0);
        std::fill(cellMeanNits.begin(), cellMeanNits.end(), 0.0);
        std::fill(isStatic.begin(), isStatic.end(), 0);
        staticCount = 0;

        for (int i = 0; i < HM_W * HM_H; ++i) {
            const HmAccum& a = hmEval[(size_t)i];
            if (a.count < 3) continue;
            double inv = 1.0 / (double)a.count;
            double mr = a.sumR * inv, mg = a.sumG * inv, mb = a.sumB * inv;
            double vr = std::max(0.0, a.sumR2 * inv - mr * mr);
            double vg = std::max(0.0, a.sumG2 * inv - mg * mg);
            double vb = std::max(0.0, a.sumB2 * inv - mb * mb);
            double s = std::sqrt(vr + vg + vb);
            cellStd[(size_t)i] = s;
            cellMeanNits[(size_t)i] = a.sumNits * inv;
            if (s < 0.045) {
                isStatic[(size_t)i] = 1;
                staticCount++;
            }
        }

        double dynamicRatio = 1.0 - (double)staticCount / (double)(HM_W * HM_H);
        if (!autoProfile) {
            break;
        }
        if ((int)timeline.size() >= seconds && dynamicRatio >= 0.35) {
            autoProfileSucceeded = true;
            printf("AUTO-PROFILE: Dynamic gameplay confirmed (dynamicRatio=%.1f%%, static=%d/%d).\n",
                   dynamicRatio * 100.0, staticCount, HM_W * HM_H);
            break;
        }

        printf("AUTO-PROFILE: Attempt %d too static or incomplete (frames=%zu/%d, dynamicRatio=%.1f%%).\n",
               attempt, timeline.size(), seconds, dynamicRatio * 100.0);
        if (attempt < maxAttempts) {
            auto ageSec = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - wallStart).count();
            if (ageSec >= maxWallSec) break;
            printf("AUTO-PROFILE: Waiting 20s before retry...\n");
            for (int w = 0; w < 20; ++w) {
                if (!IsTargetAlive(cachedTargetProc, targetPid, targetLower)) {
                    targetExited = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (targetExited) break;
        }
    }

    if (cachedTargetProc) { CloseHandle(cachedTargetProc); cachedTargetProc = nullptr; }

    // Stop WGC cleanly
    try { if (session) session.Close(); } catch (...) {}
    try { if (framePool) framePool.Close(); } catch (...) {}

    if (autoProfile && !autoProfileSucceeded) {
        printf("AUTO-PROFILE: Did not capture enough moving gameplay (or target exited). Skipping profile write.\n");
        return 0;
    }

    const std::vector<HmAccum>& hmSrc = useTargetHm ? hmTarget : hmAll;

    // Connected-component clustering of static UI cells (4-connectivity)
    std::vector<uint8_t> vis(HM_W * HM_H, 0);
    std::vector<UiBox> uiBoxes;
    for (int y = 0; y < HM_H; ++y) {
        for (int x = 0; x < HM_W; ++x) {
            int start = y * HM_W + x;
            if (!isStatic[(size_t)start] || vis[(size_t)start]) continue;
            std::queue<int> q;
            q.push(start);
            vis[(size_t)start] = 1;
            UiBox box{ x, y, x, y, 0, 0, 0, 0, 0, 0 };
            while (!q.empty()) {
                int cur = q.front(); q.pop();
                int cx = cur % HM_W;
                int cy = cur / HM_W;
                box.x0 = std::min(box.x0, cx);
                box.x1 = std::max(box.x1, cx);
                box.y0 = std::min(box.y0, cy);
                box.y1 = std::max(box.y1, cy);
                const HmAccum& a = hmSrc[(size_t)cur];
                double inv = (a.count > 0) ? (1.0 / (double)a.count) : 0.0;
                box.meanNits += a.sumNits * inv;
                box.meanR += a.sumLinR * inv;
                box.meanG += a.sumLinG * inv;
                box.meanB += a.sumLinB * inv;
                box.meanStd += cellStd[(size_t)cur];
                box.cells++;

                const int dx[4] = { -1, 1, 0, 0 };
                const int dy[4] = { 0, 0, -1, 1 };
                for (int d = 0; d < 4; ++d) {
                    int nx = cx + dx[d], ny = cy + dy[d];
                    if (nx < 0 || nx >= HM_W || ny < 0 || ny >= HM_H) continue;
                    int ni = ny * HM_W + nx;
                    if (isStatic[(size_t)ni] && !vis[(size_t)ni]) {
                        vis[(size_t)ni] = 1;
                        q.push(ni);
                    }
                }
            }
            if (box.cells >= 2) {
                double inv = 1.0 / (double)box.cells;
                box.meanNits *= inv;
                box.meanR *= inv;
                box.meanG *= inv;
                box.meanB *= inv;
                box.meanStd *= inv;
                uiBoxes.push_back(box);
            }
        }
    }
    std::sort(uiBoxes.begin(), uiBoxes.end(), [](const UiBox& a, const UiBox& b) {
        return a.cells > b.cells;
    });

    // Save ui_heatmap_overlay.png (keep clean copy for profile_preview.png)
    std::vector<uint8_t>& overlaySrc = (!midTargetBgra.empty()) ? midTargetBgra : midAnyBgra;
    std::vector<uint8_t> cleanMidBgra = overlaySrc;
    std::vector<uint8_t>& overlay = overlaySrc;
    if (!overlay.empty() && midW > 0 && midH > 0) {
        // Semi-transparent magenta tint on static UI cells
        for (int hy = 0; hy < HM_H; ++hy) {
            int py0 = (hy * midH) / HM_H;
            int py1 = ((hy + 1) * midH) / HM_H;
            for (int hx = 0; hx < HM_W; ++hx) {
                if (!isStatic[(size_t)(hy * HM_W + hx)]) continue;
                int px0 = (hx * midW) / HM_W;
                int px1 = ((hx + 1) * midW) / HM_W;
                for (int py = py0; py < py1; ++py) {
                    uint8_t* row = overlay.data() + (size_t)py * (size_t)midW * 4u;
                    for (int px = px0; px < px1; ++px) {
                        row[px * 4 + 0] = (uint8_t)(row[px * 4 + 0] * 0.55f + 255.0f * 0.45f); // B
                        row[px * 4 + 1] = (uint8_t)(row[px * 4 + 1] * 0.55f);                  // G
                        row[px * 4 + 2] = (uint8_t)(row[px * 4 + 2] * 0.55f + 255.0f * 0.45f); // R
                    }
                }
            }
        }
        // Bright green 2px bounding boxes for all 7 current kZones
        for (int z = 0; z < TOTAL_ZONES; ++z) {
            int x0 = (int)std::lround(kZones[z].minX * (midW - 1));
            int y0 = (int)std::lround(kZones[z].minY * (midH - 1));
            int x1 = (int)std::lround(kZones[z].maxX * (midW - 1));
            int y1 = (int)std::lround(kZones[z].maxY * (midH - 1));
            DrawRectOutline(overlay, midW, midH, x0, y0, x1, y1, 0, 255, 0, 2);
        }
        // Cyan 2px outlines for the extreme outer edge strips
        for (int e = 0; e < NUM_EDGES; ++e) {
            int x0 = (int)std::lround(kEdges[e].x0 * (midW - 1));
            int y0 = (int)std::lround(kEdges[e].y0 * (midH - 1));
            int x1 = (int)std::lround(kEdges[e].x1 * (midW - 1));
            int y1 = (int)std::lround(kEdges[e].y1 * (midH - 1));
            DrawRectOutline(overlay, midW, midH, x0, y0, x1, y1, 0, 255, 255, 2);
        }
        if (!SavePngBgra(wic.Get(), outDir / "ui_heatmap_overlay.png", midW, midH, overlay.data())) {
            printf("WARN: Failed to save ui_heatmap_overlay.png\n");
        }
    }

    // Write frames_timeline.csv
    {
        std::ofstream csv(outDir / "frames_timeline.csv");
        csv << "sec,fgExe,p10Nits,p50Nits,p90Nits,p98Nits,p995Nits,maxNits";
        const char* zn[TOTAL_ZONES] = { "TL", "TM", "TR", "BL", "BM", "BR", "VC" };
        for (int z = 0; z < TOTAL_ZONES; ++z) csv << ",sim" << zn[z] << "_RGB,sim" << zn[z] << "_Nits";
        for (int e = 0; e < NUM_EDGES; ++e) csv << "," << kEdges[e].name << "_RGB," << kEdges[e].name << "_PeakNits";
        csv << ",liveLogSnapshot\n";
        for (const auto& f : timeline) {
            csv << f.sec << "," << CsvQuote(f.fgExe) << ","
                << f.p10 << "," << f.p50 << "," << f.p90 << "," << f.p98 << "," << f.p995 << "," << f.maxNits;
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                csv << ",\"" << f.simRgb[z][0] << ";" << f.simRgb[z][1] << ";" << f.simRgb[z][2] << "\"," << f.simNits[z];
            }
            for (int e = 0; e < NUM_EDGES; ++e) {
                csv << ",\"" << (int)std::lround(f.edgeMeanRgb[e][0]) << ";"
                    << (int)std::lround(f.edgeMeanRgb[e][1]) << ";"
                    << (int)std::lround(f.edgeMeanRgb[e][2]) << "\"," << f.edgePeakNits[e];
            }
            csv << "," << CsvQuote(f.liveLine) << "\n";
        }
    }

    // Resolve dynamic target label (explicit --target, else most-frequent foreground exe)
    std::string resolvedTargetLabel = targetExe;
    if (resolvedTargetLabel.empty()) {
        std::unordered_map<std::string, int> fgCounts;
        int bestCnt = 0;
        for (const auto& f : timeline) {
            if (!f.fgExe.empty() && f.fgExe != "none" && f.fgExe != "unknown") {
                int c = ++fgCounts[f.fgExe];
                if (c > bestCnt) {
                    bestCnt = c;
                    resolvedTargetLabel = f.fgExe;
                }
            }
        }
        if (resolvedTargetLabel.empty()) resolvedTargetLabel = "ALL";
    }
    const std::string resolvedDisplayLabel = (displayName == "capture" && !resolvedTargetLabel.empty() && resolvedTargetLabel != "ALL")
        ? FileStemFromExe(resolvedTargetLabel)
        : displayName;

    // Write analysis_report.txt
    {
        std::ofstream rep(outDir / "analysis_report.txt");
        int usedFrames = 0;
        double avgP10 = 0, avgP50 = 0, avgP90 = 0, avgP98 = 0, peakMax = 0;
        double avgSimRgb[TOTAL_ZONES][3]{}, avgSimNits[TOTAL_ZONES]{};
        double avgLiveRgb[TOTAL_ZONES][3]{};
        int liveCnt[TOTAL_ZONES]{};
        double avgEdgeRgb[NUM_EDGES][3]{}, avgEdgePeak[NUM_EDGES]{};

        for (const auto& f : timeline) {
            if (useTargetHm && !f.isTarget) continue;
            usedFrames++;
            avgP10 += f.p10; avgP50 += f.p50; avgP90 += f.p90; avgP98 += f.p98;
            if (f.maxNits > peakMax) peakMax = f.maxNits;
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                for (int c = 0; c < 3; ++c) avgSimRgb[z][c] += f.simRgb[z][c];
                avgSimNits[z] += f.simNits[z];
                if (f.hasLiveRgb[z]) {
                    for (int c = 0; c < 3; ++c) avgLiveRgb[z][c] += f.liveRgb[z][c];
                    liveCnt[z]++;
                }
            }
            for (int e = 0; e < NUM_EDGES; ++e) {
                for (int c = 0; c < 3; ++c) avgEdgeRgb[e][c] += f.edgeMeanRgb[e][c];
                avgEdgePeak[e] += f.edgePeakNits[e];
            }
        }
        double invF = (usedFrames > 0) ? (1.0 / (double)usedFrames) : 0.0;

        char hdrBuf[640]{};
        snprintf(hdrBuf, sizeof(hdrBuf),
                 "=== HDR Full-Res Capture & Lighting Analysis ===\n"
                 "Target: %s (%s) | Resolution: %dx%d FP16 scRGB | SDRWhite: %.1f nits\n"
                 "Total Frames Captured: %zu | Target Foreground Frames: %d | Analyzed Subset: %s (%d frames)\n"
                 "Overlay Base Frame: %ds (%s)\n"
                 "HDR Nits Distribution (mean across analyzed frames): p10=%.1f | p50=%.1f | p90=%.1f | p98=%.1f | maxPeak=%.1f\n\n",
                 resolvedTargetLabel.c_str(), resolvedDisplayLabel.c_str(),
                 capW, capH, sdrNits,
                 timeline.size(), targetFrameCount, useTargetHm ? resolvedTargetLabel.c_str() : "ALL", usedFrames,
                 (midTargetSec >= 0 ? midTargetSec : midAnySec), (midTargetSec >= 0 ? resolvedTargetLabel.c_str() : "ALL"),
                 avgP10 * invF, avgP50 * invF, avgP90 * invF, avgP98 * invF, peakMax);
        rep << hdrBuf;

        rep << "=== Current kZones (Simulated v4) vs Live ambiglow_live.log ===\n";
        for (int z = 0; z < TOTAL_ZONES; ++z) {
            char line[256]{};
            if (liveCnt[z] > 0) {
                double linv = 1.0 / (double)liveCnt[z];
                snprintf(line, sizeof(line),
                         "  %-2s [x:%.2f..%.2f y:%.2f..%.2f] | SimRGB=(%5.1f,%5.1f,%5.1f) SimNits=%6.1f | LiveRGB=(%5.1f,%5.1f,%5.1f) (n=%d)\n",
                         kZones[z].name, kZones[z].minX, kZones[z].maxX, kZones[z].minY, kZones[z].maxY,
                         avgSimRgb[z][0] * invF, avgSimRgb[z][1] * invF, avgSimRgb[z][2] * invF, avgSimNits[z] * invF,
                         avgLiveRgb[z][0] * linv, avgLiveRgb[z][1] * linv, avgLiveRgb[z][2] * linv, liveCnt[z]);
            } else {
                snprintf(line, sizeof(line),
                         "  %-2s [x:%.2f..%.2f y:%.2f..%.2f] | SimRGB=(%5.1f,%5.1f,%5.1f) SimNits=%6.1f | LiveRGB=(N/A)\n",
                         kZones[z].name, kZones[z].minX, kZones[z].maxX, kZones[z].minY, kZones[z].maxY,
                         avgSimRgb[z][0] * invF, avgSimRgb[z][1] * invF, avgSimRgb[z][2] * invF, avgSimNits[z] * invF);
            }
            rep << line;
        }

        rep << "\n=== True Unobstructed Extreme Outer Edge Strips (Full-Res Mean RGB nits & Peak nits) ===\n";
        for (int e = 0; e < NUM_EDGES; ++e) {
            char line[256]{};
            snprintf(line, sizeof(line),
                     "  %-11s [x:%.2f..%.2f y:%.2f..%.2f] | MeanNitsRGB=(%5.1f,%5.1f,%5.1f) | AvgPeakNits=%6.1f\n",
                     kEdges[e].name, kEdges[e].x0, kEdges[e].x1, kEdges[e].y0, kEdges[e].y1,
                     avgEdgeRgb[e][0] * invF, avgEdgeRgb[e][1] * invF, avgEdgeRgb[e][2] * invF,
                     avgEdgePeak[e] * invF);
            rep << line;
        }

        rep << "\n=== Detected Static UI Candidate Regions (stdRGB < 0.045, >=2 cells, " << staticCount << "/" << (HM_W * HM_H) << " total static cells) ===\n";
        for (size_t i = 0; i < uiBoxes.size() && i < 25; ++i) {
            const UiBox& b = uiBoxes[i];
            double x0 = (double)b.x0 / (double)HM_W;
            double y0 = (double)b.y0 / (double)HM_H;
            double x1 = (double)(b.x1 + 1) / (double)HM_W;
            double y1 = (double)(b.y1 + 1) / (double)HM_H;
            char line[256]{};
            snprintf(line, sizeof(line),
                     "  UI#%02zu [x:%.3f..%.3f y:%.3f..%.3f] | cells=%3d | meanNits=%5.1f | meanLinRGB=(%5.1f,%5.1f,%5.1f) | std=%.4f\n",
                     i + 1, x0, x1, y0, y1, b.cells, b.meanNits, b.meanR, b.meanG, b.meanB, b.meanStd);
            rep << line;
        }

        rep << "\n=== 86x36 Static-UI ASCII Map ('#' = stdRGB<0.045 static, '.' = dynamic) ===\n";
        rep << "   0         1         2         3         4         5         6         7         8\n";
        rep << "   01234567890123456789012345678901234567890123456789012345678901234567890123456789012345\n";
        for (int y = 0; y < HM_H; ++y) {
            char rowHdr[8]{};
            snprintf(rowHdr, sizeof(rowHdr), "%02d ", y);
            rep << rowHdr;
            for (int x = 0; x < HM_W; ++x) {
                rep << (isStatic[(size_t)(y * HM_W + x)] ? '#' : '.');
            }
            rep << "\n";
        }
    }

    // Write auto-profile INI + profile_preview.png when --auto-profile succeeds
    std::string autoSummary;
    if (autoProfile && autoProfileSucceeded && !profileOutStr.empty()) {
        int usedF = 0;
        double sP10 = 0, sP50 = 0, sP90 = 0, sP98 = 0, sP995 = 0;
        std::vector<float> frameMaxes;
        for (const auto& f : timeline) {
            if (useTargetHm && !f.isTarget) continue;
            usedF++;
            sP10 += f.p10; sP50 += f.p50; sP90 += f.p90; sP98 += f.p98; sP995 += f.p995;
            frameMaxes.push_back(f.maxNits);
        }
        double invF = (usedF > 0) ? (1.0 / (double)usedF) : 0.0;
        double avgP10 = sP10 * invF;
        double avgP50 = sP50 * invF;
        double avgP90 = sP90 * invF;
        double avgP98 = sP98 * invF;
        double avgP995 = sP995 * invF;
        double p90Max = 0.0;
        if (!frameMaxes.empty()) {
            std::sort(frameMaxes.begin(), frameMaxes.end());
            size_t idx = (size_t)std::min(frameMaxes.size() - 1, (size_t)std::floor(0.90 * (double)(frameMaxes.size() - 1)));
            p90Max = frameMaxes[idx];
        }

        bool isNativeHdr = (avgP995 > (double)sdrNits * 1.18) || (p90Max > (double)sdrNits * 1.40);
        const char* hdrClass = isNativeHdr ? "Native-HDR" : (avgP50 < 15.0 ? "Dark-SDR-in-HDR" : "Bright-SDR-in-HDR");
        double pBrt = 1.10, pSat = 1.50, pGam = 1.05, pFlr = 1.50, pSmo = 0.28, pTrk = 0.70;
        if (isNativeHdr) {
            pBrt = 1.00; pSat = 1.45; pGam = 1.22;
            pFlr = std::clamp(avgP10 * 0.70, 1.40, 2.20);
            pSmo = 0.30; pTrk = 0.75;
        } else if (avgP50 < 15.0) {
            pBrt = 1.30; pSat = 1.60; pGam = 0.88;
            pFlr = std::clamp(avgP10 * 0.80, 1.40, 2.00);
            pSmo = 0.24; pTrk = 0.65;
        } else {
            pBrt = 1.10; pSat = 1.50; pGam = 1.05;
            pFlr = std::clamp(avgP10 * 0.70, 1.50, 2.20);
            pSmo = 0.28; pTrk = 0.70;
        }

        // Select & merge static HUD exclusion rectangles
        std::vector<RectF> exRects;
        for (const UiBox& b : uiBoxes) {
            if (b.cells < 3) continue;
            RectF r{
                (float)b.x0 / (float)HM_W,
                (float)b.y0 / (float)HM_H,
                (float)(b.x1 + 1) / (float)HM_W,
                (float)(b.y1 + 1) / (float)HM_H
            };
            if (r.Area() > 0.18f) continue;
            bool touchesEdge = (r.x0 < 0.12f || r.x1 > 0.88f || r.y0 < 0.12f || r.y1 > 0.88f);
            if (b.meanNits >= 4.0 || (b.meanNits >= 2.0 && touchesEdge)) {
                exRects.push_back(r);
            }
        }
        bool merged = true;
        while (merged) {
            merged = false;
            for (size_t i = 0; i < exRects.size() && !merged; ++i) {
                for (size_t j = i + 1; j < exRects.size(); ++j) {
                    if (CanMergeRects(exRects[i], exRects[j], 0.015f, 0.20f)) {
                        exRects[i].x0 = std::min(exRects[i].x0, exRects[j].x0);
                        exRects[i].y0 = std::min(exRects[i].y0, exRects[j].y0);
                        exRects[i].x1 = std::max(exRects[i].x1, exRects[j].x1);
                        exRects[i].y1 = std::max(exRects[i].y1, exRects[j].y1);
                        exRects.erase(exRects.begin() + (ptrdiff_t)j);
                        merged = true;
                        break;
                    }
                }
            }
        }
        for (auto& r : exRects) {
            r.x0 = std::clamp(r.x0 - 0.006f, 0.0f, 1.0f);
            r.y0 = std::clamp(r.y0 - 0.006f, 0.0f, 1.0f);
            r.x1 = std::clamp(r.x1 + 0.006f, 0.0f, 1.0f);
            r.y1 = std::clamp(r.y1 + 0.006f, 0.0f, 1.0f);
        }
        std::sort(exRects.begin(), exRects.end(), [](const RectF& a, const RectF& b) { return a.Area() > b.Area(); });
        if (exRects.size() > 12) exRects.resize(12);

        // Edge-to-edge 21:9 base zones shifted around HUD exclusions
        ZoneSpec autoZones[TOTAL_ZONES] = {
            { "TL", 0.08f, 0.24f, 0.16f, 0.24f,  0.00f, 0.42f, 0.00f, 0.50f },
            { "TM", 0.50f, 0.15f, 0.18f, 0.16f,  0.26f, 0.74f, 0.00f, 0.36f },
            { "TR", 0.92f, 0.24f, 0.16f, 0.24f,  0.58f, 1.00f, 0.00f, 0.50f },
            { "BL", 0.12f, 0.78f, 0.18f, 0.22f,  0.00f, 0.40f, 0.50f, 1.00f },
            { "BM", 0.50f, 0.78f, 0.18f, 0.18f,  0.28f, 0.72f, 0.56f, 1.00f },
            { "BR", 0.88f, 0.78f, 0.18f, 0.22f,  0.60f, 1.00f, 0.50f, 1.00f },
            { "VC", 0.50f, 0.48f, 0.13f, 0.30f,  0.34f, 0.66f, 0.12f, 0.88f }
        };
        for (int z = 0; z < TOTAL_ZONES; ++z) {
            int totalCells = 0, validCells = 0;
            double sx = 0, sy = 0;
            for (int hy = 0; hy < HM_H; ++hy) {
                float cy = ((float)hy + 0.5f) / (float)HM_H;
                if (cy < autoZones[z].minY || cy > autoZones[z].maxY) continue;
                for (int hx = 0; hx < HM_W; ++hx) {
                    float cx = ((float)hx + 0.5f) / (float)HM_W;
                    if (cx < autoZones[z].minX || cx > autoZones[z].maxX) continue;
                    totalCells++;
                    bool excl = false;
                    for (const auto& er : exRects) {
                        if (cx >= er.x0 && cx <= er.x1 && cy >= er.y0 && cy <= er.y1) { excl = true; break; }
                    }
                    if (!excl) {
                        validCells++;
                        sx += cx;
                        sy += cy;
                    }
                }
            }
            if (totalCells > 0 && validCells >= 4 && ((double)(totalCells - validCells) / (double)totalCells) >= 0.15) {
                float vcx = (float)(sx / (double)validCells);
                float vcy = (float)(sy / (double)validCells);
                autoZones[z].fx = 0.45f * autoZones[z].fx + 0.55f * vcx;
                autoZones[z].fy = 0.45f * autoZones[z].fy + 0.55f * vcy;
            }
        }

        // Write profile INI atomically
        fs::path profPath(profileOutStr);
        if (profPath.has_parent_path()) {
            std::error_code pec;
            fs::create_directories(profPath.parent_path(), pec);
        }
        std::string tmpPath = profileOutStr + ".tmp";
        {
            std::ostringstream ss;
            ss << "[Profile]\n"
               << "Name=" << displayName << "\n"
               << "Executables=" << (targetExe.empty() ? (targetStem + ".exe") : targetExe) << "\n"
               << "Enabled=1\n\n"
               << "[Color]\n"
               << "; Auto-calibrated (" << hdrClass << "): p10=" << (int)std::lround(avgP10)
               << " p50=" << (int)std::lround(avgP50) << " p98=" << (int)std::lround(avgP98)
               << " p995=" << (int)std::lround(avgP995) << " p90Max=" << (int)std::lround(p90Max) << " nits\n";
            char cb[256]{};
            snprintf(cb, sizeof(cb),
                     "Brightness=%.2f\nSaturation=%.2f\nGamma=%.2f\nBlackFloorNits=%.2f\nSmooth=%.2f\nTrack=%.2f\n\n",
                     pBrt, pSat, pGam, pFlr, pSmo, pTrk);
            ss << cb;
            ss << "[Hardware]\nEnableCenterSpine=1\nEnableBottomBar=1\n\n";
            ss << "[Zones]\n; Format: fx,fy,rx,ry,minX,maxX,minY,maxY\n";
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                char zb[160]{};
                snprintf(zb, sizeof(zb), "%s=%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                         autoZones[z].name,
                         autoZones[z].fx, autoZones[z].fy, autoZones[z].rx, autoZones[z].ry,
                         autoZones[z].minX, autoZones[z].maxX, autoZones[z].minY, autoZones[z].maxY);
                ss << zb;
            }
            ss << "\n[Exclude]\n; Auto-detected static HUD exclusion boxes (x0,y0,x1,y1)\n";
            for (size_t i = 0; i < exRects.size(); ++i) {
                char eb[128]{};
                snprintf(eb, sizeof(eb), "Rect%zu=%.3f,%.3f,%.3f,%.3f\n",
                         i + 1, exRects[i].x0, exRects[i].y0, exRects[i].x1, exRects[i].y1);
                ss << eb;
            }
            std::ofstream pfs(tmpPath, std::ios::binary | std::ios::trunc);
            std::string body = ss.str();
            pfs.write(body.data(), (std::streamsize)body.size());
            pfs.flush();
        }
        if (MoveFileExA(tmpPath.c_str(), profileOutStr.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            char ab[512]{};
            snprintf(ab, sizeof(ab),
                     "[AUTO-PROFILE] Wrote %s | Class=%s | p10=%.1f p50=%.1f p90=%.1f p98=%.1f p995=%.1f p90Max=%.1f | "
                     "Brt=%.2f Sat=%.2f Gam=%.2f Floor=%.2f Smooth=%.2f Track=%.2f | Excludes=%zu\n",
                     profileOutStr.c_str(), hdrClass, avgP10, avgP50, avgP90, avgP98, avgP995, p90Max,
                     pBrt, pSat, pGam, pFlr, pSmo, pTrk, exRects.size());
            autoSummary = ab;
            printf("%s", ab);
        } else {
            printf("ERROR: MoveFileExA failed (%lu) writing %s\n", GetLastError(), profileOutStr.c_str());
        }

        // Save profile_preview.png on clean un-overlaid frame
        if (!cleanMidBgra.empty() && midW > 0 && midH > 0) {
            for (const auto& er : exRects) {
                int x0 = (int)std::lround(er.x0 * (midW - 1));
                int y0 = (int)std::lround(er.y0 * (midH - 1));
                int x1 = (int)std::lround(er.x1 * (midW - 1));
                int y1 = (int)std::lround(er.y1 * (midH - 1));
                DrawFilledRectBlend(cleanMidBgra, midW, midH, x0, y0, x1, y1, 255, 40, 40, 0.42f);
                DrawRectOutline(cleanMidBgra, midW, midH, x0, y0, x1, y1, 255, 60, 60, 1);
            }
            for (int z = 0; z < TOTAL_ZONES; ++z) {
                int x0 = (int)std::lround(autoZones[z].minX * (midW - 1));
                int y0 = (int)std::lround(autoZones[z].minY * (midH - 1));
                int x1 = (int)std::lround(autoZones[z].maxX * (midW - 1));
                int y1 = (int)std::lround(autoZones[z].maxY * (midH - 1));
                int fx = (int)std::lround(autoZones[z].fx * (midW - 1));
                int fy = (int)std::lround(autoZones[z].fy * (midH - 1));
                DrawRectOutline(cleanMidBgra, midW, midH, x0, y0, x1, y1, 0, 255, 80, 2);
                DrawFilledDot(cleanMidBgra, midW, midH, fx, fy, 3, 0, 255, 80);
            }
            SavePngBgra(wic.Get(), outDir / "profile_preview.png", midW, midH, cleanMidBgra.data());
        }

        if (!autoSummary.empty()) {
            std::ofstream repApp(outDir / "analysis_report.txt", std::ios::app);
            repApp << "\n" << autoSummary;
        }
    }

    printf("\nDONE! Captured %zu frames (%d target frames for %s). Static UI cells: %d/%d.\n",
           timeline.size(), targetFrameCount, resolvedTargetLabel.c_str(), staticCount, HM_W * HM_H);
    printf("Outputs saved in: %s\n", outDirStr.c_str());
    return 0;
}
