// Opens the capture card with Media Foundation and passes every frame straight to the renderer.
#include "common.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <thread>

static std::thread g_thread;
static HANDLE g_quit, g_wake, g_failed;
static std::atomic<HRESULT> g_streamError{ S_OK };
static std::atomic<int64_t> g_lastFrame{ 0 };

class FrameCallback : public IMFSourceReaderCallback
{
public:
    std::mutex lock;
    ComPtr<IMFSourceReader> reader;    // cleared on close, which stops the request loop
    int width = 0, height = 0, stride = 0;

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback))
        {
            *out = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --m_ref; if (!r) delete this; return r; }

    STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG, IMFSample* sample) override
    {
        std::lock_guard<std::mutex> guard(lock);
        if (!reader) return S_OK;
        if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)))
        {
            g_streamError = FAILED(hr) ? hr : E_FAIL;
            SetEvent(g_failed);
            return S_OK;
        }
        if (sample)
        {
            g_lastFrame = QpcNow();
            RendererSubmit(sample, width, height, stride);
        }
        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr)) { g_streamError = hr; SetEvent(g_failed); }
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
private:
    std::atomic<ULONG> m_ref{ 1 };
};

struct OpenDevice
{
    ComPtr<IMFMediaSource> source;
    ComPtr<FrameCallback> callback;
};

static HRESULT FindCard(ComPtr<IMFActivate>& found, std::wstring& foundName)
{
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 1);
    if (FAILED(hr)) return hr;
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** list = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attrs.Get(), &list, &count);
    if (FAILED(hr)) return hr;
    int best = 0;
    for (UINT32 i = 0; i < count; i++)
    {
        wchar_t* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(list[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len)))
        {
            int score = CaptureCardScore(name);
            if (score > best) { best = score; found = list[i]; foundName = name; }
            CoTaskMemFree(name);
        }
        list[i]->Release();
    }
    CoTaskMemFree(list);
    return found ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

// Smoothness first (50+ fps), then the most pixels, then uncompressed over MJPEG,
// because MJPEG has to be decoded on the PC and looks worse.
static double ScoreMode(int w, int h, double fps, bool raw)
{
    return (fps >= 49 ? 1e9 : fps * 1e6) + double(w) * h + (raw ? 0.5 : 0.0);
}

static HRESULT OpenCard(OpenDevice& dev)
{
    ComPtr<IMFActivate> activate;
    std::wstring name;
    HRESULT hr = FindCard(activate, name);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = activate->ActivateObject(IID_PPV_ARGS(&dev.source)))) return hr;

    dev.callback.Attach(new FrameCallback());
    ComPtr<IMFAttributes> attrs;
    if (FAILED(hr = MFCreateAttributes(&attrs, 3))) return hr;
    attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, dev.callback.Get());
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    attrs->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(hr = MFCreateSourceReaderFromMediaSource(dev.source.Get(), attrs.Get(), &reader))) return hr;
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

    ComPtr<IMFMediaType> bestType;
    double bestScore = -1;
    bool bestRaw = false;
    UINT32 bestW = 0, bestH = 0;
    for (DWORD i = 0;; i++)
    {
        ComPtr<IMFMediaType> type;
        if (FAILED(reader->GetNativeMediaType(stream, i, &type))) break;
        GUID sub{};
        UINT32 w = 0, h = 0, num = 0, den = 0;
        type->GetGUID(MF_MT_SUBTYPE, &sub);
        MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den);
        bool raw = sub == MFVideoFormat_YUY2;
        if ((!raw && sub != MFVideoFormat_MJPG) || !w || !h || !den) continue;
        double score = ScoreMode(w, h, double(num) / den, raw);
        if (score > bestScore) { bestScore = score; bestType = type; bestRaw = raw; bestW = w; bestH = h; }
    }
    if (!bestType) return MF_E_INVALIDMEDIATYPE;

    ComPtr<IMFSourceReaderEx> readerEx;
    if (FAILED(hr = reader.As(&readerEx))) return hr;
    DWORD flags = 0;
    if (FAILED(hr = readerEx->SetNativeMediaType(stream, bestType.Get(), &flags))) return hr;
    if (!bestRaw)
    {
        ComPtr<IMFMediaType> out;
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_YUY2);
        if (FAILED(hr = reader->SetCurrentMediaType(stream, nullptr, out.Get()))) return hr;
    }

    UINT32 matrix = 0, range = 0, num = 0, den = 1;
    bestType->GetUINT32(MF_MT_YUV_MATRIX, &matrix);
    bestType->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range);
    MFGetAttributeRatio(bestType.Get(), MF_MT_FRAME_RATE, &num, &den);
    Log(L"video: \"%s\" %ux%u @ %.2f %s matrix=%u range=%u", name.c_str(), bestW, bestH,
        double(num) / den, bestRaw ? L"YUY2" : L"MJPEG", matrix, range);

    if (!g_settings.coloursChosen)
    {
        g_settings.bt601 = matrix == MFVideoTransferMatrix_BT601;
        g_settings.fullRange = range == MFNominalRange_0_255;
    }
    g_stats.width = (int)bestW;
    g_stats.height = (int)bestH;
    g_stats.compressed = !bestRaw;
    g_streamError = S_OK;
    g_lastFrame = 0;
    ResetEvent(g_failed);

    std::lock_guard<std::mutex> guard(dev.callback->lock);
    dev.callback->width = (int)bestW;
    dev.callback->height = (int)bestH;
    dev.callback->stride = (int)bestW * 2;
    dev.callback->reader = reader;
    return reader->ReadSample(stream, 0, nullptr, nullptr, nullptr, nullptr);
}

static void CloseCard(OpenDevice& dev)
{
    if (dev.callback)
    {
        ComPtr<IMFSourceReader> reader;
        {
            std::lock_guard<std::mutex> guard(dev.callback->lock);
            reader.Swap(dev.callback->reader);
        }
        // released here, outside the lock, since the final release waits for callbacks
    }
    if (dev.source) dev.source->Shutdown();
    dev.source.Reset();
    dev.callback.Reset();
}

static std::wstring Explain(HRESULT hr)
{
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        return L"Capture card not found\nPlug it in and the picture will appear here";
    if (hr == E_ACCESSDENIED)
        return L"Windows is blocking the capture card\nTurn on Settings > Privacy & security > Camera > Let desktop apps access your camera";
    if (hr == MF_E_HW_MFT_FAILED_START_STREAMING || hr == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED ||
        hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || hr == HRESULT_FROM_WIN32(ERROR_BUSY))
        return L"Another app is using the capture card\nClose OBS (or whichever app has it open) and the picture will appear here";
    wchar_t buf[160];
    swprintf_s(buf, L"Could not start the capture card (0x%08X)\nTrying again\x2026", (unsigned)hr);
    return buf;
}

static void VideoThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    HANDLE idle[] = { g_quit, g_wake };
    HANDLE running[] = { g_quit, g_failed };
    bool quit = false;
    while (!quit)
    {
        OpenDevice dev;
        HRESULT hr = OpenCard(dev);
        if (SUCCEEDED(hr))
        {
            int64_t opened = QpcNow();
            for (;;)
            {
                DWORD w = WaitForMultipleObjects(2, running, FALSE, 500);
                if (w == WAIT_OBJECT_0) { quit = true; break; }
                if (w == WAIT_OBJECT_0 + 1) { hr = g_streamError; break; }
                int64_t last = g_lastFrame;
                double quiet = double(QpcNow() - (last ? last : opened)) / QpcFreq();
                if (quiet > (last ? 2.5 : 6.0)) { hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
            }
        }
        CloseCard(dev);
        if (quit) break;
        g_stats.fps = 0;
        Log(L"video: stopped 0x%08X", (unsigned)hr);
        RendererSetStatus(hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
            ? L"No picture from the capture card\nCheck that the console is on and the HDMI cable is in" : Explain(hr));
        if (WaitForMultipleObjects(2, idle, FALSE, 1000) == WAIT_OBJECT_0) break;
    }
    RendererSubmit(nullptr, 0, 0, 0);    // let go of the last frame before Media Foundation closes
    MFShutdown();
    CoUninitialize();
}

void VideoStart()
{
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_failed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = std::thread(VideoThread);
}

void VideoStop()
{
    SetEvent(g_quit);
    if (g_thread.joinable()) g_thread.join();
}

void VideoDevicesChanged() { SetEvent(g_wake); }
