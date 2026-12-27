// Draws the newest frame the moment it arrives. Frames are never queued: if a newer one
// turns up before the last was drawn, the older one is dropped.
#include "common.h"
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <thread>
#include "vs.h"
#include "ps_convert.h"
#include "ps_scale.h"

static std::thread g_thread;
static HANDLE g_quit, g_wake;
static HWND g_hwnd;

static std::mutex g_lock;
static Frame g_pending;
static bool g_havePending;
static int g_winW, g_winH;
static bool g_dropPicture;
static std::wstring g_status = L"Starting\x2026", g_toast;
static double g_toastUntil;

struct Gfx
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> backRtv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> psConvert, psScale;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> yuv, chroma;     // chroma is only used for NV12
    ComPtr<ID3D11ShaderResourceView> yuvSrv, chromaSrv, rgbSrv;
    ComPtr<ID3D11RenderTargetView> rgbRtv;
    ComPtr<ID2D1DeviceContext> d2d;
    ComPtr<ID2D1Bitmap1> d2dTarget;
    ComPtr<IDWriteFactory> dwrite;
    Pixels pixels = Pixels::YUY2;
    int srcW = 0, srcH = 0, w = 0, h = 0;
    bool tearing = false, hasPicture = false;
};

static HRESULT CreateGfx(Gfx& g)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
        D3D11_SDK_VERSION, &g.device, nullptr, &g.ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0,
            D3D11_SDK_VERSION, &g.device, nullptr, &g.ctx);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory5> factory;
    if (FAILED(hr = g.device.As(&dxgi))) return hr;
    dxgi->SetMaximumFrameLatency(1);
    if (FAILED(hr = dxgi->GetAdapter(&adapter))) return hr;
    if (FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory)))) return hr;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing)))
        g.tearing = tearing != FALSE;

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.Scaling = DXGI_SCALING_NONE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (FAILED(hr = factory->CreateSwapChainForHwnd(g.device.Get(), g_hwnd, &sd, nullptr, nullptr, &g.swap))) return hr;
    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    if (FAILED(hr = g.device->CreateVertexShader(g_VSMain, sizeof g_VSMain, nullptr, &g.vs))) return hr;
    if (FAILED(hr = g.device->CreatePixelShader(g_PSConvert, sizeof g_PSConvert, nullptr, &g.psConvert))) return hr;
    if (FAILED(hr = g.device->CreatePixelShader(g_PSScale, sizeof g_PSScale, nullptr, &g.psScale))) return hr;
    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(hr = g.device->CreateSamplerState(&samp, &g.sampler))) return hr;
    CD3D11_BUFFER_DESC bd(48, D3D11_BIND_CONSTANT_BUFFER);
    if (FAILED(hr = g.device->CreateBuffer(&bd, nullptr, &g.cb))) return hr;

    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1Device> d2dDevice;
    if (FAILED(hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2dFactory)))) return hr;
    if (FAILED(hr = d2dFactory->CreateDevice(dxgi.Get(), &d2dDevice))) return hr;
    if (FAILED(hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g.d2d))) return hr;
    return DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(g.dwrite.GetAddressOf()));
}

static HRESULT EnsureBackBuffer(Gfx& g, int w, int h)
{
    if (g.backRtv && g.w == w && g.h == h) return S_OK;
    g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    g.d2d->SetTarget(nullptr);
    g.d2dTarget.Reset();
    g.backRtv.Reset();
    HRESULT hr = g.swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D11Texture2D> back;
    ComPtr<IDXGISurface> surface;
    if (FAILED(hr = g.swap->GetBuffer(0, IID_PPV_ARGS(&back)))) return hr;
    if (FAILED(hr = g.device->CreateRenderTargetView(back.Get(), nullptr, &g.backRtv))) return hr;
    if (FAILED(hr = back.As(&surface))) return hr;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(hr = g.d2d->CreateBitmapFromDxgiSurface(surface.Get(), &props, &g.d2dTarget))) return hr;
    g.d2d->SetTarget(g.d2dTarget.Get());
    g.w = w;
    g.h = h;
    return S_OK;
}

size_t FrameBytes(const FrameFormat& f)
{
    const size_t row = size_t(std::abs(f.stride));
    return f.pixels == Pixels::NV12 ? row * f.height * 3 / 2 : row * f.height;
}

static HRESULT MakePlane(Gfx& g, DXGI_FORMAT format, int w, int h, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv)
{
    CD3D11_TEXTURE2D_DESC desc(format, w, h, 1, 1, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    HRESULT hr = g.device->CreateTexture2D(&desc, nullptr, &tex);
    return FAILED(hr) ? hr : g.device->CreateShaderResourceView(tex.Get(), nullptr, &srv);
}

static HRESULT EnsureSource(Gfx& g, const FrameFormat& f)
{
    if (g.yuv && g.srcW == f.width && g.srcH == f.height && g.pixels == f.pixels) return S_OK;
    HRESULT hr;
    ComPtr<ID3D11Texture2D> rgb;
    g.yuv.Reset(); g.chroma.Reset(); g.yuvSrv.Reset(); g.chromaSrv.Reset(); g.rgbSrv.Reset(); g.rgbRtv.Reset();
    g.hasPicture = false;
    CD3D11_TEXTURE2D_DESC rd(DXGI_FORMAT_R8G8B8A8_UNORM, f.width, f.height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    if (FAILED(hr = g.device->CreateTexture2D(&rd, nullptr, &rgb))) return hr;
    if (FAILED(hr = g.device->CreateShaderResourceView(rgb.Get(), nullptr, &g.rgbSrv))) return hr;
    if (FAILED(hr = g.device->CreateRenderTargetView(rgb.Get(), nullptr, &g.rgbRtv))) return hr;
    if (f.pixels == Pixels::NV12)
    {
        if (FAILED(hr = MakePlane(g, DXGI_FORMAT_R8G8_UNORM, f.width / 2, f.height / 2, g.chroma, g.chromaSrv))) return hr;
        hr = MakePlane(g, DXGI_FORMAT_R8_UNORM, f.width, f.height, g.yuv, g.yuvSrv);
    }
    else if (f.pixels == Pixels::RGB32 || f.pixels == Pixels::RGB24)
        hr = MakePlane(g, DXGI_FORMAT_B8G8R8A8_UNORM, f.width, f.height, g.yuv, g.yuvSrv);
    else
        hr = MakePlane(g, DXGI_FORMAT_R8G8B8A8_UNORM, f.width / 2, f.height, g.yuv, g.yuvSrv);
    if (FAILED(hr)) return hr;
    g.pixels = f.pixels;
    g.srcW = f.width;
    g.srcH = f.height;
    return S_OK;
}

static HRESULT CopyPlane(Gfx& g, ID3D11Texture2D* tex, const BYTE* src, ptrdiff_t pitch, size_t row, int rows, bool expand24)
{
    D3D11_MAPPED_SUBRESOURCE map{};
    HRESULT hr = g.ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
    if (FAILED(hr)) return hr;
    BYTE* dst = static_cast<BYTE*>(map.pData);
    if (expand24)
    {
        for (int y = 0; y < rows; y++)
        {
            const BYTE* s = src + y * pitch;
            UINT32* d = reinterpret_cast<UINT32*>(dst + size_t(y) * map.RowPitch);
            for (size_t x = 0; x < row / 3; x++, s += 3) d[x] = 0xFF000000u | UINT32(s[2]) << 16 | UINT32(s[1]) << 8 | s[0];
        }
    }
    else if (pitch == ptrdiff_t(row) && map.RowPitch == row) memcpy(dst, src, row * rows);
    else for (int y = 0; y < rows; y++) memcpy(dst + size_t(y) * map.RowPitch, src + y * pitch, row);
    g.ctx->Unmap(tex, 0);
    return S_OK;
}

static HRESULT UploadPixels(Gfx& g, const FrameFormat& f, const BYTE* top, ptrdiff_t pitch)
{
    HRESULT hr;
    size_t row = size_t(f.width) * 2;
    if (f.pixels == Pixels::NV12)
    {
        row = f.width;
        if (FAILED(hr = CopyPlane(g, g.chroma.Get(), top + pitch * f.height, pitch, row, f.height / 2, false))) return hr;
    }
    else if (f.pixels == Pixels::RGB32) row = size_t(f.width) * 4;
    else if (f.pixels == Pixels::RGB24) row = size_t(f.width) * 3;
    hr = CopyPlane(g, g.yuv.Get(), top, pitch, row, f.height, f.pixels == Pixels::RGB24);
    if (SUCCEEDED(hr)) g.hasPicture = true;
    return hr;
}

static HRESULT Upload(Gfx& g, const Frame& frame)
{
    const FrameFormat& f = frame.format;
    HRESULT hr = EnsureSource(g, f);
    if (FAILED(hr)) return hr;
    // Bottom-up pictures start at the last row in memory and are read backwards.
    const ptrdiff_t start = f.stride < 0 ? -ptrdiff_t(f.stride) * (f.height - 1) : 0;
    if (frame.bytes)
        return frame.bytes->size() < FrameBytes(f) ? S_FALSE : UploadPixels(g, f, frame.bytes->data() + start, f.stride);

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(frame.sample->GetBufferByIndex(0, &buffer))) return S_FALSE;
    BYTE* src = nullptr;
    LONG pitch = 0;
    ComPtr<IMF2DBuffer> buffer2d;
    if (SUCCEEDED(buffer.As(&buffer2d)) && SUCCEEDED(buffer2d->Lock2D(&src, &pitch)))
    {
        hr = UploadPixels(g, f, src, pitch);
        buffer2d->Unlock2D();
        return hr;
    }
    DWORD length = 0;
    if (FAILED(buffer->Lock(&src, nullptr, &length))) return S_FALSE;
    hr = length < FrameBytes(f) ? S_FALSE : UploadPixels(g, f, src + start, f.stride);   // too short = torn frame: keep the last one
    buffer->Unlock();
    return hr;
}

static void Draw(Gfx& g, ID3D11RenderTargetView* rtv, ID3D11PixelShader* ps, ID3D11ShaderResourceView* srv, ID3D11ShaderResourceView* srv2,
    float x, float y, float w, float h)
{
    D3D11_VIEWPORT vp{ x, y, w, h, 0, 1 };
    ID3D11ShaderResourceView* none[2] = {};
    ID3D11ShaderResourceView* views[2] = { srv, srv2 };
    g.ctx->PSSetShaderResources(0, 2, none);
    g.ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g.ctx->RSSetViewports(1, &vp);
    g.ctx->PSSetShader(ps, nullptr, 0);
    g.ctx->PSSetShaderResources(0, 2, views);
    g.ctx->Draw(3, 0);
}

static void DrawPicture(Gfx& g)
{
    const bool full = g_settings.fullRange, sd = g_settings.bt601;
    struct { float v[8]; int mode; float height, pad[2]; } cb = { {
        full ? 0.0f : 16.0f / 255, full ? 1.0f : 255.0f / 219, full ? 1.0f : 255.0f / 224, float(g.srcW),
        sd ? 1.402f : 1.5748f, sd ? 0.344136f : 0.187324f, sd ? 0.714136f : 0.468124f, sd ? 1.772f : 1.8556f }, (int)g.pixels, float(g.srcH), {} };
    g.ctx->UpdateSubresource(g.cb.Get(), 0, nullptr, &cb, 0, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->VSSetShader(g.vs.Get(), nullptr, 0);
    g.ctx->PSSetConstantBuffers(0, 1, g.cb.GetAddressOf());
    g.ctx->PSSetSamplers(0, 1, g.sampler.GetAddressOf());

    Draw(g, g.rgbRtv.Get(), g.psConvert.Get(), g.yuvSrv.Get(), g.chromaSrv.Get(), 0, 0, float(g.srcW), float(g.srcH));
    // Whole-pixel fit, so a 1080p picture on a 1080p screen is shown exactly 1:1.
    const double scale = std::min(double(g.w) / g.srcW, double(g.h) / g.srcH);
    const double w = std::round(g.srcW * scale), h = std::round(g.srcH * scale);
    Draw(g, g.backRtv.Get(), g.psScale.Get(), g.rgbSrv.Get(), nullptr,
        float(std::floor((g.w - w) / 2)), float(std::floor((g.h - h) / 2)), float(w), float(h));
}

static void DrawLabel(Gfx& g, const std::wstring& text, float size, DWRITE_TEXT_ALIGNMENT align, D2D1_POINT_2F at, bool centred)
{
    ComPtr<IDWriteTextFormat> format;
    ComPtr<IDWriteTextLayout> layout;
    ComPtr<ID2D1SolidColorBrush> white, shade;
    if (FAILED(g.dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, size, L"", &format))) return;
    format->SetTextAlignment(align);
    const float maxW = std::max(1.0f, float(g.w) - size * 3);
    if (FAILED(g.dwrite->CreateTextLayout(text.c_str(), UINT32(text.size()), format.Get(), maxW, float(g.h), &layout))) return;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    const float tw = m.widthIncludingTrailingWhitespace, pad = size * 0.6f;
    D2D1_POINT_2F p = at;      // top left of the text block
    if (centred) p = { at.x - tw / 2, at.y - m.height / 2 };
    g.d2d->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &white);
    g.d2d->CreateSolidColorBrush(D2D1::ColorF(0x000000, 0.72f), &shade);
    D2D1_ROUNDED_RECT box{ { p.x - pad, p.y - pad * 0.6f, p.x + tw + pad, p.y + m.height + pad * 0.6f }, pad * 0.6f, pad * 0.6f };
    g.d2d->FillRoundedRectangle(box, shade.Get());
    g.d2d->DrawTextLayout({ p.x - m.left, p.y }, layout.Get(), white.Get());
}

static std::wstring StatsText()
{
    VideoDevice card;
    wchar_t buf[500];
    std::wstring text = GetCurrentCard(card) ? DescribeDevice(card) : L"No capture card";
    swprintf_s(buf, L"\n%d\x00D7%d  %.1f fps  %s\nVideo: %.1f ms %s\n",
        g_stats.width.load(), g_stats.height.load(), g_stats.fps.load(), g_stats.compressed ? L"MJPEG" : L"uncompressed",
        g_stats.videoMs.load(), g_stats.driverStamp ? L"from card to display queue" : L"in this app");
    text += buf;
    if (!g_stats.audioRunning) return text + L"Audio: no sound input (right-click > Take sound from)";
    swprintf_s(buf, L"Audio: %.1f ms buffered (card %.1f ms, output %.1f ms)\nAudio dropouts: %d",
        g_stats.audioMs.load(), g_stats.capPeriodMs.load(), g_stats.renPeriodMs.load(), g_stats.audioDropouts.load());
    return text + buf;
}

static HRESULT Paint(Gfx& g, const std::wstring& status, const std::wstring& toast)
{
    const float black[4] = { 0, 0, 0, 1 };
    g.ctx->ClearRenderTargetView(g.backRtv.Get(), black);
    if (g.hasPicture) DrawPicture(g);

    const bool stats = g_settings.showStats;
    if (!g.hasPicture || !toast.empty() || stats)
    {
        const float dpi = GetDpiForWindow(g_hwnd) / 96.0f;
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g.d2d->BeginDraw();
        if (!g.hasPicture)
            DrawLabel(g, status, 20 * dpi, DWRITE_TEXT_ALIGNMENT_CENTER, { g.w / 2.0f, g.h / 2.0f }, true);
        if (stats) DrawLabel(g, StatsText(), 14 * dpi, DWRITE_TEXT_ALIGNMENT_LEADING, { 20 * dpi, 16 * dpi }, false);
        if (!toast.empty())
            DrawLabel(g, toast, 17 * dpi, DWRITE_TEXT_ALIGNMENT_CENTER, { g.w / 2.0f, g.h - 44 * dpi }, true);
        g.d2d->EndDraw();
    }
    // Interval 0 never waits. With the tearing flag the frame goes out mid-refresh; without it
    // Windows shows the newest frame at the next refresh.
    const int64_t t0 = QpcNow();
    HRESULT hr = g.swap->Present(0, g.tearing && !g_settings.tearFree ? DXGI_PRESENT_ALLOW_TEARING : 0);
    const float ms = float(double(QpcNow() - t0) * 1000 / QpcFreq());
    g_stats.presentMs = g_stats.presentMs * 0.95f + ms * 0.05f;
    return hr;
}

static void RenderThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Games", &task);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);

    Gfx g;
    bool ready = false;
    int frames = 0;
    double since = QpcSeconds();
    HANDLE waits[] = { g_quit, g_wake };
    while (WaitForMultipleObjects(2, waits, FALSE, ready ? INFINITE : 500) != WAIT_OBJECT_0)
    {
        if (!ready)
        {
            g = Gfx();
            HRESULT hr = CreateGfx(g);
            ready = SUCCEEDED(hr);
            if (!ready) { Log(L"render: init failed 0x%08X", (unsigned)hr); continue; }
        }
        Frame frame;
        bool haveFrame;
        std::wstring status, toast;
        int w, h;
        {
            std::lock_guard<std::mutex> guard(g_lock);
            frame = std::move(g_pending);
            haveFrame = g_havePending;
            g_pending = Frame();
            g_havePending = false;
            w = g_winW; h = g_winH;
            status = g_status;
            if (QpcSeconds() < g_toastUntil) toast = g_toast;
            if (g_dropPicture) { g.hasPicture = false; g_dropPicture = false; }
        }
        if (w <= 0 || h <= 0) continue;    // minimised

        HRESULT hr = EnsureBackBuffer(g, w, h);
        if (SUCCEEDED(hr) && haveFrame) hr = Upload(g, frame);
        if (SUCCEEDED(hr)) hr = Paint(g, status, toast);
        if (FAILED(hr))
        {
            Log(L"render: device reset 0x%08X", (unsigned)hr);   // driver update, sleep, GPU reset
            ready = false;
            SetEvent(g_wake);
            continue;
        }
        if (!haveFrame) continue;

        UINT64 stamp = 0;    // when the driver received the frame, on the QPC clock in 100 ns units
        if (frame.sample) frame.sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &stamp);
        const double now100 = double(QpcNow()) / QpcFreq() * 1e7;
        const double from100 = stamp ? double(stamp) : double(frame.arrived) / QpcFreq() * 1e7;
        const float ms = float((now100 - from100) / 1e4);
        g_stats.driverStamp = stamp != 0;
        if (ms > -50 && ms < 1000) g_stats.videoMs = g_stats.videoMs * 0.95f + ms * 0.05f;
        frames++;
        const double now = QpcSeconds();
        if (now - since >= 1)
        {
            g_stats.fps = float(frames / (now - since));
            frames = 0;
            since = now;
            Log(L"fps %.2f  video %.2f ms  present %.2f ms  audio %.2f ms  dropouts %d  peak %.4f",
                g_stats.fps.load(), g_stats.videoMs.load(), g_stats.presentMs.load(), g_stats.audioMs.load(),
                g_stats.audioDropouts.load(), g_stats.audioPeak.exchange(0));
        }
    }
    g = Gfx();
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

bool RendererStart(HWND hwnd)
{
    g_hwnd = hwnd;
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wake = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    g_thread = std::thread(RenderThread);
    return true;
}

void RendererStop()
{
    SetEvent(g_quit);
    if (g_thread.joinable()) g_thread.join();
    RendererDropFrame();
}

void RendererSubmit(Frame&& frame)
{
    Frame old;    // released after the lock
    {
        std::lock_guard<std::mutex> guard(g_lock);
        old = std::move(g_pending);
        g_pending = std::move(frame);
        g_havePending = true;
    }
    SetEvent(g_wake);
}

void RendererDropFrame()
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_pending = Frame();
    g_havePending = false;
}

void RendererResize(int width, int height)
{
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_winW = width;
        g_winH = height;
    }
    SetEvent(g_wake);
}

void RendererRedraw() { SetEvent(g_wake); }

void RendererSetStatus(const std::wstring& text)
{
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_status = text;
        g_dropPicture = true;
        g_pending = Frame();
        g_havePending = false;
    }
    SetEvent(g_wake);
}

void RendererToast(const std::wstring& text, double seconds)
{
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_toast = text;
        g_toastUntil = QpcSeconds() + seconds;
    }
    SetEvent(g_wake);
}
