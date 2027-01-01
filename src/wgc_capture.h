#pragma once
// Native C++/WinRT Windows.Graphics.Capture (WGC) FP16 HDR Capture Backend (v4)
// Upgrades:
//   - Accepts explicit target HMONITOR (matching resolved display instead of blind primary)
//   - Dynamic grid size via constant buffer GridCB (no hardcoded 96x40 in HLSL)
//   - Double-buffered staging textures with D3D11_MAP_FLAG_DO_NOT_WAIT (zero WDDM GPU stall!)
//   - 64K FP16 LUT conversion (zero per-pixel bit-shifting/branching)
//   - Does NOT steal IDXGIOutput / fullscreen flip-model or legacy DX10 Blt swap chains
//   - Zero injection, 100% anti-cheat safe

#include <d3d11.h>
#include <dxgi1_2.h>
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

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "ole32.lib")

struct WgcCapture {
    Microsoft::WRL::ComPtr<ID3D11Device>           dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>    ctx;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>        smallTex;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>        stageTex[2];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> smallRTV;
    Microsoft::WRL::ComPtr<ID3D11VertexShader>     vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      ps;
    Microsoft::WRL::ComPtr<ID3D11SamplerState>     smp;
    Microsoft::WRL::ComPtr<ID3D11Buffer>           gridCB;

    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem         item{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool  framePool{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession      session{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker closedRevoker{};
    std::atomic<bool>                                              itemClosed{ false };

    int         gridW = 96;
    int         gridH = 40;
    int         writeIdx = 0;
    bool        pending[2] = { false, false };
    bool        deliveredFirstFrame = false;
    DXGI_FORMAT capFormat = DXGI_FORMAT_UNKNOWN;
    bool        isHDR = true;
    bool        initialized = false;
    winrt::Windows::Graphics::SizeInt32 lastSize{ 0, 0 };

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

    static HMONITOR FindPrimaryMonitor() {
        HMONITOR hm = nullptr;
        EnumDisplayMonitors(nullptr, nullptr, FindPrimaryProc, reinterpret_cast<LPARAM>(&hm));
        return hm;
    }

    bool Init(HMONITOR targetMonitor, const char* hlslSource, int gW, int gH) {
        Reset();
        gridW = gW;
        gridH = gH;

        HMONITOR hm = targetMonitor ? targetMonitor : FindPrimaryMonitor();
        if (!hm) {
            printf("WGC: No target monitor found.\n");
            return false;
        }

        // Do NOT pass D3D11_CREATE_DEVICE_SINGLETHREADED: CreateFreeThreaded accesses device across WinRT threads.
        D3D_FEATURE_LEVEL fl{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            printf("WGC: D3D11CreateDevice failed: 0x%08lX\n", hr);
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        hr = dev.As(&dxgiDev);
        if (FAILED(hr)) return false;

        winrt::com_ptr<::IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspectable.put());
        if (FAILED(hr) || !inspectable) {
            printf("WGC: CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08lX\n", hr);
            return false;
        }
        winrtDevice = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

        // Compile 4x4 supersampled downscaler shaders
        Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        hr = D3DCompile(hlslSource, strlen(hlslSource), nullptr, nullptr, nullptr,
                        "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob);
        if (FAILED(hr)) {
            printf("WGC: VS compile failed: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : "");
            return false;
        }
        hr = D3DCompile(hlslSource, strlen(hlslSource), nullptr, nullptr, nullptr,
                        "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob);
        if (FAILED(hr)) {
            printf("WGC: PS compile failed: %s\n", errBlob ? (const char*)errBlob->GetBufferPointer() : "");
            return false;
        }

        dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &smp);

        // 16-byte constant buffer with invGridSize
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

        try {
            auto interop = winrt::get_activation_factory<
                winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
                ::IGraphicsCaptureItemInterop>();
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem capItem{ nullptr };
            winrt::check_hresult(interop->CreateForMonitor(
                hm,
                winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
                winrt::put_abi(capItem)));
            item = capItem;
            itemClosed.store(false);
            closedRevoker = item.Closed(winrt::auto_revoke, [this](auto&&, auto&&) {
                itemClosed.store(true);
            });
            lastSize = item.Size();

            // Request borderless capture access if available (suppresses Win11 yellow border).
            try {
                if (winrt::Windows::Foundation::Metadata::ApiInformation::IsMethodPresent(
                        L"Windows.Graphics.Capture.GraphicsCaptureAccess", L"RequestAccessAsync")) {
                    auto op = winrt::Windows::Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
                        winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind::Borderless);
                    (void)op.get();
                }
            } catch (...) {}

            // R16G16B16A16Float = linear FP16 scRGB HDR (zero tone-mapping loss!)
            framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice,
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float,
                2,
                lastSize);
            session = framePool.CreateCaptureSession(item);

            try { session.IsCursorCaptureEnabled(false); } catch (...) {}
            try { session.IsBorderRequired(false); } catch (...) {}

            session.StartCapture();
            capFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
            isHDR = true;
            initialized = true;
            printf("WGC Capture ready: %dx%d -> %dx%d FP16 grid (double-buffered DO_NOT_WAIT, VRR/DX10 safe!)\n",
                   lastSize.Width, lastSize.Height, gridW, gridH);
            return true;
        } catch (const winrt::hresult_error& e) {
            printf("WGC init failed: 0x%08lX\n", (unsigned long)e.code());
            Reset();
            return false;
        } catch (...) {
            printf("WGC init failed (unknown exception).\n");
            Reset();
            return false;
        }
    }

    void Reset() {
        initialized = false;
        itemClosed.store(false);
        closedRevoker.revoke();
        writeIdx = 0;
        pending[0] = pending[1] = false;
        deliveredFirstFrame = false;
        try { if (session) session.Close(); } catch (...) {}
        try { if (framePool) framePool.Close(); } catch (...) {}
        session = nullptr;
        framePool = nullptr;
        item = nullptr;
        winrtDevice = nullptr;
        gridCB.Reset();
        smp.Reset(); ps.Reset(); vs.Reset();
        smallRTV.Reset(); smallTex.Reset();
        stageTex[0].Reset(); stageTex[1].Reset();
        ctx.Reset(); dev.Reset();
        capFormat = DXGI_FORMAT_UNKNOWN;
    }

    template<typename CellT>
    bool TryMapSlot(int slot, bool allowBlocking, CellT* outGrid, const float* fp16Lut) {
        if (!pending[slot] || !stageTex[slot]) return false;
        D3D11_MAPPED_SUBRESOURCE map{};
        UINT mapFlags = allowBlocking ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT;
        HRESULT hr = ctx->Map(stageTex[slot].Get(), 0, D3D11_MAP_READ, mapFlags, &map);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        if (FAILED(hr)) {
            pending[slot] = false;
            return false;
        }
        const int w = gridW;
        const int h = gridH;
        for (int y = 0; y < h; ++y) {
            const uint16_t* row = (const uint16_t*)((const uint8_t*)map.pData + y * map.RowPitch);
            CellT* dstRow = outGrid + y * w;
            for (int x = 0; x < w; ++x) {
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

    // Returns 1 if a new frame was read into outGrid, 0 if no frame ready, -1 if capture lost.
    template<typename CellT>
    int CaptureGrid(CellT* outGrid, const float* fp16Lut) {
        if (!initialized || !framePool || itemClosed.load()) return -1;
        if (dev && dev->GetDeviceRemovedReason() != S_OK) return -1;
        try {
            // Drain to the very newest frame in the pool so we never fall behind!
            winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame latest{ nullptr };
            for (int i = 0; i < 4; ++i) {
                auto next = framePool.TryGetNextFrame();
                if (!next) break;
                if (latest) latest.Close();
                latest = next;
            }

            if (!latest) {
                int prev = 1 - writeIdx;
                if (TryMapSlot(prev, false, outGrid, fp16Lut)) return 1;
                if (TryMapSlot(writeIdx, false, outGrid, fp16Lut)) return 1;
                return 0;
            }

            auto csz = latest.ContentSize();
            if (csz.Width > 0 && csz.Height > 0 &&
                (csz.Width != lastSize.Width || csz.Height != lastSize.Height)) {
                lastSize = csz;
                framePool.Recreate(
                    winrtDevice,
                    winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float,
                    2,
                    lastSize);
            }

            auto surface = latest.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            Microsoft::WRL::ComPtr<ID3D11Texture2D> frameTex;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&frameTex))) || !frameTex) {
                latest.Close();
                return 0;
            }

            D3D11_TEXTURE2D_DESC fdesc{};
            frameTex->GetDesc(&fdesc);
            if (fdesc.Format != capFormat) {
                capFormat = fdesc.Format;
                isHDR = (capFormat == DXGI_FORMAT_R16G16B16A16_FLOAT);
                printf("WGC active format: %s (fmt=%u, %ux%u)\n",
                       isHDR ? "FP16 (HDR scRGB)" : "OTHER", (unsigned)capFormat, fdesc.Width, fdesc.Height);
            }

            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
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
            latest.Close();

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
        } catch (...) {
            return -1;
        }
    }
};
