// Capture card audio -> speakers, using WASAPI with the smallest buffers the devices accept.
//
// The card and the speakers run on separate clocks, so their speeds differ by a tiny amount.
// Without correction the buffer would slowly grow (more delay) or run dry (crackle). The loop
// below nudges the playback speed by a fraction of a percent to hold the buffer at a small target.
#include "common.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <devicetopology.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <thread>

static std::thread g_thread;
static HANDLE g_quit, g_recheck;

static std::wstring DeviceName(IMMDevice* dev)
{
    ComPtr<IPropertyStore> props;
    std::wstring name;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)))
    {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) name = v.pwszVal;
        PropVariantClear(&v);
    }
    return name;
}

static std::wstring DeviceId(IMMDevice* dev)
{
    wchar_t* id = nullptr;
    std::wstring s;
    if (SUCCEEDED(dev->GetId(&id))) { s = id; CoTaskMemFree(id); }
    return s;
}

// The path of the hardware behind a Windows sound device.
static std::wstring HardwarePath(IMMDevice* dev)
{
    ComPtr<IDeviceTopology> topology;
    ComPtr<IConnector> connector;
    wchar_t* id = nullptr;
    std::wstring path;
    if (SUCCEEDED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, &topology)) &&
        SUCCEEDED(topology->GetConnector(0, &connector)) && SUCCEEDED(connector->GetDeviceIdConnectedTo(&id)) && id)
    {
        path = id;    // looks like {2}.\\?\usb#vid_...
        const size_t start = path.find(L"\\\\?\\");
        path = start == std::wstring::npos ? L"" : path.substr(start);
    }
    CoTaskMemFree(id);
    return path;
}

static ComPtr<IMMDevice> ActiveDevice(IMMDeviceEnumerator* en, const std::wstring& id)
{
    ComPtr<IMMDevice> dev;
    DWORD state = 0;
    if (id.empty() || FAILED(en->GetDevice(id.c_str(), &dev)) || FAILED(dev->GetState(&state)) || state != DEVICE_STATE_ACTIVE)
        dev.Reset();
    return dev;
}

static ComPtr<IMMDevice> FindInput(IMMDeviceEnumerator* en)
{
    std::wstring wanted;
    {
        std::lock_guard<std::mutex> guard(g_settings.lock);
        wanted = g_settings.audioInputId;
    }
    ComPtr<IMMDevice> best;
    VideoDevice card;
    if (!GetCurrentCard(card)) return best;      // no card, no sound: never listen to a microphone instead
    if ((best = ActiveDevice(en, wanted))) return best;

    ComPtr<IMMDeviceCollection> list;
    int bestScore = 0;
    UINT count = 0;
    if (FAILED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &list))) return best;
    list->GetCount(&count);
    for (UINT i = 0; i < count; i++)
    {
        ComPtr<IMMDevice> dev;
        if (FAILED(list->Item(i, &dev))) continue;
        const int score = AudioMatchScore(HardwarePath(dev.Get()), DeviceName(dev.Get()), card);
        if (score > bestScore) { bestScore = score; best = dev; }
    }
    return best;
}

static ComPtr<IMMDevice> FindOutput(IMMDeviceEnumerator* en)
{
    std::wstring wanted;
    {
        std::lock_guard<std::mutex> guard(g_settings.lock);
        wanted = g_settings.audioOutputId;
    }
    ComPtr<IMMDevice> dev = ActiveDevice(en, wanted);
    if (!dev) en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    return dev;
}

std::vector<AudioDevice> AudioListDevices(bool inputs)
{
    std::vector<AudioDevice> out;
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> list;
    UINT count = 0;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    if (FAILED(en->EnumAudioEndpoints(inputs ? eCapture : eRender, DEVICE_STATE_ACTIVE, &list))) return out;
    list->GetCount(&count);
    for (UINT i = 0; i < count; i++)
    {
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(list->Item(i, &dev))) out.push_back({ DeviceId(dev.Get()), DeviceName(dev.Get()) });
    }
    return out;
}

class DeviceWatcher : public IMMNotificationClient   // lives for the whole audio thread
{
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { SetEvent(g_recheck); return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { SetEvent(g_recheck); return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { SetEvent(g_recheck); return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { SetEvent(g_recheck); return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};

struct Stream
{
    ComPtr<IAudioClient> client;
    HANDLE event = nullptr;
    UINT32 rate = 0, channels = 0, bits = 0, period = 0, buffer = 0;
    bool isFloat = false, exclusive = false;
    ~Stream() { if (client) client->Stop(); client.Reset(); if (event) CloseHandle(event); }
};

static void ReadFormat(Stream& s, const WAVEFORMATEX* f)
{
    s.rate = f->nSamplesPerSec;
    s.channels = f->nChannels;
    s.bits = f->wBitsPerSample;
    s.isFloat = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT);
}

// Exclusive mode skips the Windows mixer on the way in. Only the card's input is taken
// exclusively; the speakers stay shared so Discord, music and so on keep working.
static HRESULT OpenExclusiveCapture(IMMDevice* dev, Stream& s)
{
    HRESULT hr = E_FAIL;
    for (DWORD rate : { 48000u, 44100u })
    {
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = 2;
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = 16;
        f.nBlockAlign = 4;
        f.nAvgBytesPerSec = rate * 4;
        ComPtr<IAudioClient> client;
        if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) return hr;
        if (FAILED(hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &f, nullptr))) continue;
        REFERENCE_TIME def = 0, minimum = 0;
        client->GetDevicePeriod(&def, &minimum);
        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minimum, minimum, &f, nullptr);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
        {
            UINT32 frames = 0;
            client->GetBufferSize(&frames);
            REFERENCE_TIME aligned = (REFERENCE_TIME)(10000000.0 * frames / rate + 0.5);
            client.Reset();
            if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) return hr;
            hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, aligned, aligned, &f, nullptr);
        }
        if (FAILED(hr)) continue;
        client->GetBufferSize(&s.buffer);
        ReadFormat(s, &f);
        s.period = s.buffer;
        s.exclusive = true;
        s.client = client;
        return S_OK;
    }
    return hr;
}

static HRESULT OpenShared(IMMDevice* dev, Stream& s)
{
    HRESULT hr;
    ComPtr<IAudioClient3> client3;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, &client3)))
    {
        WAVEFORMATEX* mix = nullptr;
        UINT32 def = 0, fundamental = 0, minimum = 0, maximum = 0;
        hr = client3->GetMixFormat(&mix);
        if (SUCCEEDED(hr)) hr = client3->GetSharedModeEnginePeriod(mix, &def, &fundamental, &minimum, &maximum);
        if (SUCCEEDED(hr)) hr = client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minimum, mix, nullptr);
        if (SUCCEEDED(hr))
        {
            ReadFormat(s, mix);
            s.period = minimum;
            client3.As(&s.client);
        }
        if (mix) CoTaskMemFree(mix);
        if (SUCCEEDED(hr)) return s.client->GetBufferSize(&s.buffer);
    }
    ComPtr<IAudioClient> client;
    if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) return hr;
    WAVEFORMATEX* mix = nullptr;
    if (FAILED(hr = client->GetMixFormat(&mix))) return hr;
    REFERENCE_TIME def = 0, minimum = 0;
    client->GetDevicePeriod(&def, &minimum);
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr);
    if (SUCCEEDED(hr))
    {
        ReadFormat(s, mix);
        s.period = (UINT32)(double(def) * s.rate / 1e7 + 0.5);
        s.client = client;
        hr = client->GetBufferSize(&s.buffer);
    }
    CoTaskMemFree(mix);
    return hr;
}

// Small stereo queue. One thread both fills and drains it, so it needs no locking.
class Queue
{
public:
    static constexpr uint64_t Size = 1 << 16, Mask = Size - 1;
    Queue() : m_data(Size * 2) {}
    void Push(float l, float r) { auto i = (m_write++ & Mask) * 2; m_data[i] = l; m_data[i + 1] = r; }
    double Available() const { return double(m_write) - m_read - 2; }   // interpolation looks 2 frames ahead
    void Advance(double n) { m_read += n; }
    void SkipTo(double frames) { m_read = std::max(1.0, double(m_write) - 2 - frames); }
    void Read(float& l, float& r) const    // cubic interpolation at the current position
    {
        uint64_t i = (uint64_t)m_read;
        float t = float(m_read - double(i));
        l = Cubic(i, t, 0);
        r = Cubic(i, t, 1);
    }
private:
    float Cubic(uint64_t i, float t, int ch) const
    {
        float a = At(i - 1, ch), b = At(i, ch), c = At(i + 1, ch), d = At(i + 2, ch);
        float c1 = 0.5f * (c - a), c2 = a - 2.5f * b + 2 * c - 0.5f * d, c3 = 0.5f * (d - a) + 1.5f * (b - c);
        return ((c3 * t + c2) * t + c1) * t + b;
    }
    float At(uint64_t i, int ch) const { return m_data[(i & Mask) * 2 + ch]; }
    std::vector<float> m_data;
    uint64_t m_write = 4;
    double m_read = 1;
};

static double g_extraMargin = 0;   // seconds; grows only if this PC proves to need more buffer

static HRESULT Run(IMMDeviceEnumerator* en, bool& quit)
{
    ComPtr<IMMDevice> inDev = FindInput(en), outDev = FindOutput(en);
    if (!inDev || !outDev) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    const std::wstring inId = DeviceId(inDev.Get()), outId = DeviceId(outDev.Get());

    Stream in, out;
    HRESULT hr = OpenExclusiveCapture(inDev.Get(), in);
    if (FAILED(hr))
    {
        Log(L"audio: exclusive capture unavailable 0x%08X, using shared", (unsigned)hr);
        if (FAILED(hr = OpenShared(inDev.Get(), in))) return hr;
    }
    if (FAILED(hr = OpenShared(outDev.Get(), out))) return hr;
    if (!out.isFloat || out.bits != 32) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (!((in.isFloat && in.bits == 32) || (!in.isFloat && in.bits == 16))) return AUDCLNT_E_UNSUPPORTED_FORMAT;

    in.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    out.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<IAudioCaptureClient> capture;
    ComPtr<IAudioRenderClient> render;
    if (FAILED(hr = in.client->SetEventHandle(in.event))) return hr;
    if (FAILED(hr = out.client->SetEventHandle(out.event))) return hr;
    if (FAILED(hr = in.client->GetService(IID_PPV_ARGS(&capture)))) return hr;
    if (FAILED(hr = out.client->GetService(IID_PPV_ARGS(&render)))) return hr;

    const double inPeriod = double(in.period) / in.rate, outPeriod = double(out.period) / out.rate;
    // Keep one device period queued at the speakers, or two when periods are very short.
    const UINT32 queueFrames = std::min(out.buffer, outPeriod < 0.005 ? out.period * 2 : out.period);
    const double ratio = double(in.rate) / out.rate;
    g_stats.capPeriodMs = float(inPeriod * 1000);
    g_stats.renPeriodMs = float(outPeriod * 1000);
    Log(L"audio: in \"%s\" %u Hz %u ch, period %.2f ms, %s", DeviceName(inDev.Get()).c_str(), in.rate, in.channels,
        inPeriod * 1000, in.exclusive ? L"exclusive" : L"shared");
    Log(L"audio: out \"%s\" %u Hz %u ch, period %.2f ms, buffer %u, queue %u", DeviceName(outDev.Get()).c_str(),
        out.rate, out.channels, outPeriod * 1000, out.buffer, queueFrames);

    Queue queue;
    bool primed = false;
    double smoothed = 0;
    float gain = 0;
    double lastInput = QpcSeconds(), lastOutput = lastInput;

    BYTE* data = nullptr;
    if (SUCCEEDED(render->GetBuffer(queueFrames, &data))) render->ReleaseBuffer(queueFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(hr = in.client->Start())) return hr;
    if (FAILED(hr = out.client->Start())) return hr;
    g_stats.audioRunning = true;

    HANDLE waits[] = { g_quit, in.event, out.event, g_recheck };
    for (;;)
    {
        DWORD w = WaitForMultipleObjects(4, waits, FALSE, 200);
        if (w == WAIT_OBJECT_0) { quit = true; return S_OK; }
        if (w == WAIT_OBJECT_0 + 3)
        {
            ComPtr<IMMDevice> nowOut = FindOutput(en), nowIn = FindInput(en);
            if ((nowOut && DeviceId(nowOut.Get()) != outId) || !nowIn || DeviceId(nowIn.Get()) != inId)
                return S_OK;   // reopen on the new device
            continue;
        }

        // Take everything the card has, whichever event woke us, so playback uses the newest audio.
        for (;;)
        {
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY || (SUCCEEDED(hr) && !frames)) break;
            if (FAILED(hr)) return hr;
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            const UINT32 right = in.channels > 1 ? 1 : 0;
            float peak = g_stats.audioPeak;
            for (UINT32 i = 0; i < frames; i++)
            {
                float l = 0, r = 0;
                if (!silent && in.isFloat)
                {
                    auto p = reinterpret_cast<const float*>(data) + size_t(i) * in.channels;
                    l = p[0]; r = p[right];
                }
                else if (!silent)
                {
                    auto p = reinterpret_cast<const int16_t*>(data) + size_t(i) * in.channels;
                    l = p[0] / 32768.0f; r = p[right] / 32768.0f;
                }
                queue.Push(l, r);
                peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
            }
            g_stats.audioPeak = peak;
            capture->ReleaseBuffer(frames);
            lastInput = QpcSeconds();
        }

        const double now = QpcSeconds();
        if (now - lastInput > 3 || now - lastOutput > 3) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (w != WAIT_OBJECT_0 + 2) continue;
        lastOutput = now;

        UINT32 padding = 0;
        if (FAILED(hr = out.client->GetCurrentPadding(&padding))) return hr;
        if (padding >= queueFrames) continue;
        const UINT32 frames = queueFrames - padding;
        if (FAILED(hr = render->GetBuffer(frames, &data))) return hr;
        float* dst = reinterpret_cast<float*>(data);

        const double target = (outPeriod + inPeriod * 0.5 + 0.0015 + g_extraMargin) * in.rate;
        double fill = queue.Available();
        if (!primed && fill >= target) { queue.SkipTo(target); fill = smoothed = target; primed = true; gain = 0; }
        if (primed && fill > target + 0.040 * in.rate) { queue.SkipTo(target); fill = smoothed = target; }
        smoothed += (fill - smoothed) * std::min(1.0, outPeriod / 0.25);

        const double nudge = std::clamp((smoothed - target) / in.rate * 0.5, -0.003, 0.003);
        const double step = ratio * (1 + nudge);
        const float wanted = g_settings.muted ? 0.0f : g_settings.volume.load();
        const float glide = 1.0f - std::exp(-1.0f / (0.005f * out.rate));   // avoids clicks when the volume moves
        for (UINT32 i = 0; i < frames; i++, dst += out.channels)
        {
            float l = 0, r = 0;
            if (primed && queue.Available() < step)
            {
                primed = false;
                g_stats.audioDropouts++;
                if (now - lastInput < 0.05) g_extraMargin = std::min(g_extraMargin + 0.002, 0.030);
            }
            if (primed)
            {
                queue.Read(l, r);
                queue.Advance(step);
                gain += (wanted - gain) * glide;
            }
            for (UINT32 c = 0; c < out.channels; c++) dst[c] = 0;
            if (out.channels == 1) dst[0] = (l + r) * 0.5f * gain;
            else { dst[0] = l * gain; dst[1] = r * gain; }
        }
        render->ReleaseBuffer(frames, 0);
        g_stats.audioMs = float((smoothed / in.rate + double(padding) / out.rate) * 1000);
    }
}

static void AudioThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);
    {
        ComPtr<IMMDeviceEnumerator> en;
        DeviceWatcher watcher;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
        {
            en->RegisterEndpointNotificationCallback(&watcher);
            bool quit = false;
            while (!quit)
            {
                HRESULT hr = Run(en.Get(), quit);
                g_stats.audioRunning = false;
                g_stats.audioMs = 0;
                if (quit) break;
                if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) Log(L"audio: restarting 0x%08X", (unsigned)hr);
                HANDLE waits[] = { g_quit, g_recheck };    // a newly found card starts its sound at once
                if (WaitForMultipleObjects(2, waits, FALSE, hr == S_OK ? 20 : 700) == WAIT_OBJECT_0) break;
            }
            en->UnregisterEndpointNotificationCallback(&watcher);
        }
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

void AudioStart()
{
    g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_recheck = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = std::thread(AudioThread);
}

void AudioStop()
{
    SetEvent(g_quit);
    if (g_thread.joinable()) g_thread.join();
}

void AudioRecheck() { SetEvent(g_recheck); }
