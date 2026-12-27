// Chooses the capture card, keeps it open, and passes every frame straight to the renderer.
// Media Foundation is tried first; DirectShow is used for cards it cannot see or cannot start.
#include "video.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <algorithm>
#include <cmath>
#include <thread>

static std::thread g_thread;
static HANDLE g_quit, g_wake, g_failed, g_reopen;
static std::atomic<HRESULT> g_streamError{ S_OK };
static std::atomic<int64_t> g_lastFrame{ 0 };
static std::mutex g_modeLock;
static std::vector<std::wstring> g_modeNames;

void VideoDeliver(Frame&& frame)
{
    frame.arrived = QpcNow();
    g_lastFrame = frame.arrived;
    RendererSubmit(std::move(frame));
}

void VideoFailed(HRESULT hr)
{
    g_streamError = FAILED(hr) ? hr : E_FAIL;
    SetEvent(g_failed);
}

std::wstring ModeName(const VideoMode& m)
{
    wchar_t buf[64];
    swprintf_s(buf, L"%dx%d@%.0f", m.width, m.height, m.fps);
    return buf;
}

// Smoothness first (50+ fps), then the most pixels, then 60 fps, then uncompressed over MJPEG,
// because MJPEG has to be decoded on the PC and looks worse.
static double ScoreMode(const VideoMode& m)
{
    double format = 0;
    switch (m.pixels)
    {
    case Pixels::YUY2:  format = 0.10; break;
    case Pixels::UYVY:  format = 0.09; break;
    case Pixels::RGB32: format = 0.06; break;
    case Pixels::NV12:  format = 0.05; break;
    case Pixels::RGB24: format = 0.03; break;
    case Pixels::MJPEG: break;
    }
    // Above 60 is only used when asked for: cards offer it even when the console sends 60.
    const double speed = m.fps <= 61 ? 0.5 * m.fps / 61 : 0.3;
    return (m.fps >= 49 ? 1e9 : m.fps * 1e6) + double(m.width) * m.height + speed + format;
}

int ChooseMode(const std::vector<VideoMode>& modes, int current)
{
    std::vector<int> order(modes.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = (int)i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return ScoreMode(modes[a]) > ScoreMode(modes[b]); });

    std::vector<std::wstring> names;
    for (int i : order)
    {
        const std::wstring name = ModeName(modes[i]);
        if (modes[i].fps >= 23 && names.size() < 40 && std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(name);
    }
    {
        std::lock_guard<std::mutex> guard(g_modeLock);
        g_modeNames = names;
    }
    std::wstring wanted;
    {
        std::lock_guard<std::mutex> guard(g_settings.lock);
        wanted = g_settings.videoMode;
    }
    for (int i : order) if (ModeName(modes[i]) == wanted) return i;
    if (current >= 0 && modes[current].fps >= 49 && modes[current].height >= 720 && modes[current].pixels != Pixels::MJPEG)
        return current;
    return order.empty() ? -1 : order.front();
}

void VideoOpened(const VideoMode& mode, bool bt601, bool fullRange, const wchar_t* api)
{
    static const wchar_t* names[] = { L"YUY2", L"UYVY", L"NV12", L"RGB32", L"RGB24", L"MJPEG" };
    Log(L"video: opened with %s, %dx%d @ %.2f %s, %s %s", api, mode.width, mode.height, mode.fps, names[(int)mode.pixels],
        bt601 ? L"BT.601" : L"BT.709", fullRange ? L"full range" : L"limited range");
    if (!g_settings.coloursChosen)
    {
        g_settings.bt601 = bt601;
        g_settings.fullRange = fullRange;
    }
    g_stats.width = mode.width;
    g_stats.height = mode.height;
    g_stats.compressed = mode.pixels == Pixels::MJPEG;
}

class FrameCallback : public IMFSourceReaderCallback
{
public:
    std::mutex lock;
    ComPtr<IMFSourceReader> reader;    // cleared on close, which stops the request loop
    FrameFormat format;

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
            VideoFailed(hr);
            return S_OK;
        }
        if (flags & (MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
        {
            VideoFailed(MF_E_TRANSFORM_STREAM_CHANGE);    // the console changed resolution: open again to match
            return S_OK;
        }
        if (sample)
        {
            Frame frame;
            frame.sample = sample;
            frame.format = format;
            VideoDeliver(std::move(frame));
        }
        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr)) VideoFailed(hr);
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
private:
    std::atomic<ULONG> m_ref{ 1 };
};

class MediaFoundationSource : public VideoSource
{
public:
    ComPtr<IMFMediaSource> source;
    ComPtr<FrameCallback> callback;
    ~MediaFoundationSource() override
    {
        if (callback)
        {
            ComPtr<IMFSourceReader> reader;
            {
                std::lock_guard<std::mutex> guard(callback->lock);
                reader.Swap(callback->reader);
            }
            // released here, outside the lock, since the final release waits for callbacks
        }
        if (source) source->Shutdown();
    }
};

static bool ReadPixels(const GUID& sub, Pixels& p)
{
    if (sub == MFVideoFormat_YUY2) p = Pixels::YUY2;
    else if (sub == MFVideoFormat_UYVY) p = Pixels::UYVY;
    else if (sub == MFVideoFormat_NV12) p = Pixels::NV12;
    else if (sub == MFVideoFormat_RGB32 || sub == MFVideoFormat_ARGB32) p = Pixels::RGB32;
    else if (sub == MFVideoFormat_RGB24) p = Pixels::RGB24;
    else if (sub == MFVideoFormat_MJPG) p = Pixels::MJPEG;
    else return false;
    return true;
}

static HRESULT StartReader(MediaFoundationSource& dev)
{
    HRESULT hr;
    dev.callback.Attach(new FrameCallback());
    ComPtr<IMFAttributes> attrs;
    if (FAILED(hr = MFCreateAttributes(&attrs, 3))) return hr;
    attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, dev.callback.Get());
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    attrs->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(hr = MFCreateSourceReaderFromMediaSource(dev.source.Get(), attrs.Get(), &reader))) return hr;
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;

    std::vector<VideoMode> modes;
    std::vector<ComPtr<IMFMediaType>> types;
    for (DWORD i = 0;; i++)
    {
        ComPtr<IMFMediaType> type;
        if (FAILED(reader->GetNativeMediaType(stream, i, &type))) break;
        GUID sub{};
        UINT32 w = 0, h = 0, num = 0, den = 0;
        VideoMode m;
        type->GetGUID(MF_MT_SUBTYPE, &sub);
        MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den);
        if (!ReadPixels(sub, m.pixels) || !w || !h || !den) continue;
        m.width = (int)w;
        m.height = (int)h;
        m.fps = double(num) / den;
        modes.push_back(m);
        types.push_back(type);
    }
    const int pick = ChooseMode(modes, -1);
    if (pick < 0) return MF_E_INVALIDMEDIATYPE;
    const VideoMode mode = modes[pick];
    IMFMediaType* type = types[pick].Get();

    ComPtr<IMFSourceReaderEx> readerEx;
    if (FAILED(hr = reader.As(&readerEx))) return hr;
    DWORD flags = 0;
    if (FAILED(hr = readerEx->SetNativeMediaType(stream, type, &flags))) return hr;

    FrameFormat format;
    format.pixels = mode.pixels;
    format.width = mode.width;
    format.height = mode.height;
    if (mode.pixels == Pixels::MJPEG)
    {
        ComPtr<IMFMediaType> out;
        if (FAILED(hr = MFCreateMediaType(&out))) return hr;
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_YUY2);
        if (FAILED(hr = reader->SetCurrentMediaType(stream, nullptr, out.Get()))) return hr;
        format.pixels = Pixels::YUY2;
        format.stride = mode.width * 2;
    }
    else
    {
        GUID sub{};
        LONG stride = 0;
        type->GetGUID(MF_MT_SUBTYPE, &sub);
        if (FAILED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32*>(&stride))) || !stride)
            MFGetStrideForBitmapInfoHeader(sub.Data1, (DWORD)mode.width, &stride);
        format.stride = stride;
    }

    UINT32 matrix = 0, range = 0;
    type->GetUINT32(MF_MT_YUV_MATRIX, &matrix);
    type->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range);
    VideoOpened(mode, matrix == MFVideoTransferMatrix_BT601, range == MFNominalRange_0_255, L"Media Foundation");

    std::lock_guard<std::mutex> guard(dev.callback->lock);
    dev.callback->format = format;
    dev.callback->reader = reader;
    return reader->ReadSample(stream, 0, nullptr, nullptr, nullptr, nullptr);
}

static HRESULT OpenMediaFoundation(const VideoDevice& dev, std::unique_ptr<VideoSource>& out)
{
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) return hr;
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, dev.mfLink.c_str());
    auto source = std::make_unique<MediaFoundationSource>();
    if (FAILED(hr = MFCreateDeviceSource(attrs.Get(), &source->source))) return hr;
    hr = StartReader(*source);
    out = std::move(source);
    return hr;
}

static bool IsBusy(HRESULT hr)
{
    return hr == MF_E_HW_MFT_FAILED_START_STREAMING || hr == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED ||
        hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || hr == HRESULT_FROM_WIN32(ERROR_BUSY) ||
        hr == HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES);
}

static std::wstring Explain(HRESULT hr)
{
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        return L"Capture card not found\nPlug it in and the picture will appear here\nIf it is already in, right-click > Capture card";
    if (hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
        return L"No picture from the capture card\nCheck that the console is on and the HDMI cable is in";
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE)
        return L"Picture size changed\x2026";
    if (hr == E_ACCESSDENIED)
        return L"Windows is blocking the capture card\nTurn on Settings > Privacy & security > Camera > Let desktop apps access your camera";
    if (IsBusy(hr))
        return L"Another app is using the capture card\nClose OBS (or whichever app has it open) and the picture will appear here";
    wchar_t buf[160];
    swprintf_s(buf, L"Could not start the capture card (0x%08X)\nTrying again\x2026", (unsigned)hr);
    return buf;
}

static void LogDevices(const std::vector<VideoDevice>& list)
{
    static std::wstring last;
    std::wstring keys;
    for (auto& d : list) keys += d.key + L"|";
    if (keys == last) return;     // only when something was plugged in or removed
    last = keys;
    for (auto& d : list)
        Log(L"device: score %d \"%s\" bus=%s desc=\"%s\" reports=\"%s\" maker=\"%s\" api=%s%s id=%s", d.score, d.name.c_str(),
            d.hw.bus.c_str(), d.hw.description.c_str(), d.hw.busDescription.c_str(), d.hw.maker.c_str(),
            d.mfLink.empty() ? L"" : L"MF ", d.dshowMoniker.empty() ? L"" : L"DShow", d.hw.instance.c_str());
}

static void VideoThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    HANDLE idle[] = { g_quit, g_wake, g_reopen };
    HANDLE running[] = { g_quit, g_failed, g_reopen };
    bool quit = false, otherApi = false;
    std::wstring lastKey;
    while (!quit)
    {
        std::wstring chosen;
        {
            std::lock_guard<std::mutex> guard(g_settings.lock);
            chosen = g_settings.videoDevice;
        }
        const std::vector<VideoDevice> list = ListVideoDevices();
        LogDevices(list);
        const VideoDevice* card = PickVideoDevice(list, chosen);
        SetCurrentCard(card);

        HRESULT hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        bool reopen = false;
        if (card)
        {
            if (card->key != lastKey) { lastKey = card->key; otherApi = false; }
            const bool both = !card->mfLink.empty() && !card->dshowMoniker.empty();
            const bool directShow = card->mfLink.empty() || (both && otherApi);
            g_streamError = S_OK;
            g_lastFrame = 0;
            ResetEvent(g_failed);

            std::unique_ptr<VideoSource> source;
            hr = directShow ? OpenDirectShow(*card, source) : OpenMediaFoundation(*card, source);
            if (SUCCEEDED(hr))
            {
                const int64_t opened = QpcNow();
                for (;;)
                {
                    DWORD w = WaitForMultipleObjects(3, running, FALSE, 500);
                    if (w == WAIT_OBJECT_0) { quit = true; break; }
                    if (w == WAIT_OBJECT_0 + 1) { hr = g_streamError; break; }
                    if (w == WAIT_OBJECT_0 + 2) { reopen = true; break; }
                    const int64_t last = g_lastFrame;
                    const double quiet = double(QpcNow() - (last ? last : opened)) / QpcFreq();
                    if (quiet > (last ? 2.5 : 6.0)) { hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
                }
            }
            source.reset();
            // If a card never produced a frame one way, try the other way next time.
            if (both && !quit && !reopen && !g_lastFrame && !IsBusy(hr) && hr != E_ACCESSDENIED) otherApi = !otherApi;
        }
        if (quit) break;
        g_stats.fps = 0;
        if (reopen) { RendererSetStatus(L"Starting\x2026"); continue; }
        Log(L"video: stopped 0x%08X", (unsigned)hr);
        RendererSetStatus(Explain(hr));
        if (WaitForMultipleObjects(3, idle, FALSE, hr == MF_E_TRANSFORM_STREAM_CHANGE ? 50 : 1000) == WAIT_OBJECT_0) break;
    }
    RendererDropFrame();    // let go of the last frame before Media Foundation closes
    MFShutdown();
    CoUninitialize();
}

void VideoStart()
{
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_failed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_reopen = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = std::thread(VideoThread);
}

void VideoStop()
{
    SetEvent(g_quit);
    if (g_thread.joinable()) g_thread.join();
}

void VideoDevicesChanged() { SetEvent(g_wake); }
void VideoReopen() { SetEvent(g_reopen); }

std::vector<std::wstring> VideoModeNames()
{
    std::lock_guard<std::mutex> guard(g_modeLock);
    return g_modeNames;
}
