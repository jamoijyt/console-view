// Opens a capture card through DirectShow, the older Windows capture system. Many PCIe cards
// only have drivers for this one. A minimal filter of our own sits directly on the card's
// output, with no clock attached, so each frame is taken the moment the driver delivers it.
#include "video.h"
#include <dshow.h>
#include <dvdmedia.h>
#include <algorithm>
#include <cmath>

// Not in any import library: HD variant of UYVY used by professional cards.
static const GUID kHDYC = { 0x43594448, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

static void ClearType(AM_MEDIA_TYPE& mt)
{
    if (mt.cbFormat) CoTaskMemFree(mt.pbFormat);
    if (mt.pUnk) mt.pUnk->Release();
    mt = {};
}
static void FreeType(AM_MEDIA_TYPE* mt) { if (mt) { ClearType(*mt); CoTaskMemFree(mt); } }
static HRESULT CopyType(AM_MEDIA_TYPE& to, const AM_MEDIA_TYPE& from)
{
    to = from;
    if (from.cbFormat)
    {
        to.pbFormat = (BYTE*)CoTaskMemAlloc(from.cbFormat);
        if (!to.pbFormat) { to = {}; return E_OUTOFMEMORY; }
        memcpy(to.pbFormat, from.pbFormat, from.cbFormat);
    }
    if (to.pUnk) to.pUnk->AddRef();
    return S_OK;
}

struct ParsedType
{
    FrameFormat format;
    double fps = 0;
    bool bt601 = false, fullRange = false, interlaced = false;
};

static bool ParseType(const AM_MEDIA_TYPE& mt, ParsedType& out)
{
    if (mt.majortype != MEDIATYPE_Video || !mt.pbFormat) return false;
    FrameFormat& f = out.format;
    if (mt.subtype == MEDIASUBTYPE_YUY2) f.pixels = Pixels::YUY2;
    else if (mt.subtype == MEDIASUBTYPE_UYVY || mt.subtype == kHDYC) f.pixels = Pixels::UYVY;
    else if (mt.subtype == MEDIASUBTYPE_NV12) f.pixels = Pixels::NV12;
    else if (mt.subtype == MEDIASUBTYPE_RGB32 || mt.subtype == MEDIASUBTYPE_ARGB32) f.pixels = Pixels::RGB32;
    else if (mt.subtype == MEDIASUBTYPE_RGB24) f.pixels = Pixels::RGB24;
    else if (mt.subtype == MEDIASUBTYPE_MJPG) f.pixels = Pixels::MJPEG;
    else return false;

    const BITMAPINFOHEADER* bih;
    RECT target;
    REFERENCE_TIME interval;
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER))
    {
        auto v = reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
        bih = &v->bmiHeader; target = v->rcTarget; interval = v->AvgTimePerFrame;
    }
    else if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2))
    {
        auto v = reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat);
        bih = &v->bmiHeader; target = v->rcTarget; interval = v->AvgTimePerFrame;
        out.interlaced = (v->dwInterlaceFlags & AMINTERLACE_IsInterlaced) != 0;
        if (v->dwControlFlags & AMCONTROL_COLORINFO_PRESENT)
        {
            // Layout of DXVA_ExtendedFormat: range in bits 12-14, matrix in bits 15-17.
            out.fullRange = ((v->dwControlFlags >> 12) & 7) == 1;
            out.bt601 = ((v->dwControlFlags >> 15) & 7) == 2;
        }
    }
    else return false;

    const LONG rows = std::abs(bih->biHeight);
    if (bih->biWidth <= 0 || rows <= 0 || bih->biWidth > 16384 || rows > 16384) return false;
    f.width = bih->biWidth;
    f.height = rows;
    // biWidth is the row length; the picture itself can be narrower.
    if (target.right - target.left > 0 && target.right - target.left < f.width) f.width = target.right - target.left;
    f.width &= ~1;
    switch (f.pixels)
    {
    case Pixels::NV12: f.stride = bih->biWidth; break;
    case Pixels::RGB32: f.stride = bih->biWidth * 4; break;
    case Pixels::RGB24: f.stride = (bih->biWidth * 3 + 3) & ~3; break;
    default: f.stride = bih->biWidth * 2; break;
    }
    if ((f.pixels == Pixels::RGB32 || f.pixels == Pixels::RGB24) && bih->biHeight > 0) f.stride = -f.stride;
    if (rows < 720 && !(mt.formattype == FORMAT_VideoInfo2)) out.bt601 = true;
    out.fps = interval > 0 ? 1e7 / double(interval) : 0;
    return true;
}

static void SetInterval(AM_MEDIA_TYPE& mt, REFERENCE_TIME interval)
{
    if (mt.formattype == FORMAT_VideoInfo) reinterpret_cast<VIDEOINFOHEADER*>(mt.pbFormat)->AvgTimePerFrame = interval;
    else if (mt.formattype == FORMAT_VideoInfo2) reinterpret_cast<VIDEOINFOHEADER2*>(mt.pbFormat)->AvgTimePerFrame = interval;
}

// ---- The filter that receives frames: one filter with one input pin -------------------------

class Receiver;

class NoTypes : public IEnumMediaTypes     // we list no preferred types; upstream proposes its own
{
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || iid == IID_IEnumMediaTypes) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --m_ref; if (!r) delete this; return r; }
    STDMETHODIMP Next(ULONG, AM_MEDIA_TYPE**, ULONG* got) override { if (got) *got = 0; return S_FALSE; }
    STDMETHODIMP Skip(ULONG) override { return S_FALSE; }
    STDMETHODIMP Reset() override { return S_OK; }
    STDMETHODIMP Clone(IEnumMediaTypes** out) override { *out = new NoTypes(); return S_OK; }
private:
    virtual ~NoTypes() = default;
    std::atomic<ULONG> m_ref{ 1 };
};

class ReceiverPin : public IPin, public IMemInputPin    // lives inside Receiver and shares its reference count
{
public:
    explicit ReceiverPin(Receiver* owner) : m_owner(owner) {}
    ~ReceiverPin() { ClearType(m_type); }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || iid == IID_IPin) *out = static_cast<IPin*>(this);
        else if (iid == IID_IMemInputPin) *out = static_cast<IMemInputPin*>(this);
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    STDMETHODIMP Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }   // only outputs start a connection
    STDMETHODIMP ReceiveConnection(IPin* from, const AM_MEDIA_TYPE* mt) override
    {
        if (!from || !mt) return E_POINTER;
        if (m_peer) return VFW_E_ALREADY_CONNECTED;
        if (QueryAccept(mt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        ClearType(m_type);
        HRESULT hr = CopyType(m_type, *mt);
        if (FAILED(hr)) return hr;
        ParseType(*mt, m_parsed);
        m_peer = from;
        return S_OK;
    }
    STDMETHODIMP Disconnect() override
    {
        if (!m_peer) return S_FALSE;
        m_peer.Reset();
        return S_OK;
    }
    STDMETHODIMP ConnectedTo(IPin** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        return m_peer ? m_peer.CopyTo(out) : VFW_E_NOT_CONNECTED;
    }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* out) override
    {
        if (!out) return E_POINTER;
        *out = {};
        return m_peer ? CopyType(*out, m_type) : VFW_E_NOT_CONNECTED;
    }
    STDMETHODIMP QueryPinInfo(PIN_INFO* info) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* dir) override { *dir = PINDIR_INPUT; return S_OK; }
    STDMETHODIMP QueryId(LPWSTR* id) override
    {
        *id = (LPWSTR)CoTaskMemAlloc(3 * sizeof(wchar_t));
        if (!*id) return E_OUTOFMEMORY;
        wcscpy_s(*id, 3, L"In");
        return S_OK;
    }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* mt) override
    {
        ParsedType p;
        return ParseType(*mt, p) && p.format.pixels != Pixels::MJPEG ? S_OK : S_FALSE;
    }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** out) override { *out = new NoTypes(); return S_OK; }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { if (m_active) VideoFailed(E_FAIL); return S_OK; }
    STDMETHODIMP BeginFlush() override { return S_OK; }
    STDMETHODIMP EndFlush() override { return S_OK; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    STDMETHODIMP GetAllocator(IMemAllocator** out) override { *out = nullptr; return VFW_E_NO_ALLOCATOR; }   // use the card's
    STDMETHODIMP NotifyAllocator(IMemAllocator*, BOOL) override { return S_OK; }
    STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override { return E_NOTIMPL; }
    STDMETHODIMP Receive(IMediaSample* sample) override
    {
        if (!sample) return E_POINTER;
        if (!m_active) return S_FALSE;
        AM_MEDIA_TYPE* changed = nullptr;
        if (sample->GetMediaType(&changed) == S_OK && changed)    // the console changed resolution mid-stream
        {
            ParsedType p;
            const bool ok = ParseType(*changed, p) && p.format.pixels != Pixels::MJPEG;
            FreeType(changed);
            if (!ok) { VideoFailed(VFW_E_TYPE_NOT_ACCEPTED); return S_FALSE; }
            m_parsed = p;
            g_stats.width = p.format.width;
            g_stats.height = p.format.height;
        }
        const size_t need = FrameBytes(m_parsed.format);
        BYTE* data = nullptr;
        if (size_t(std::max(0L, sample->GetActualDataLength())) < need || FAILED(sample->GetPointer(&data))) return S_OK;

        // The driver owns only a few buffers, so copy and hand its one back at once.
        std::shared_ptr<std::vector<BYTE>> buffer;
        for (auto& b : m_pool) if (b.use_count() == 1) { buffer = b; break; }
        if (!buffer) { buffer = std::make_shared<std::vector<BYTE>>(); m_pool.push_back(buffer); }
        buffer->resize(need);
        memcpy(buffer->data(), data, need);
        Frame frame;
        frame.bytes = std::move(buffer);
        frame.format = m_parsed.format;
        VideoDeliver(std::move(frame));
        return S_OK;
    }
    STDMETHODIMP ReceiveMultiple(IMediaSample** samples, long count, long* done) override
    {
        HRESULT hr = S_OK;
        for (*done = 0; *done < count; ++*done) if ((hr = Receive(samples[*done])) != S_OK) break;
        return hr;
    }
    STDMETHODIMP ReceiveCanBlock() override { return S_FALSE; }

    std::atomic<bool> m_active{ false };
    ParsedType m_parsed;
private:
    Receiver* m_owner;
    ComPtr<IPin> m_peer;
    AM_MEDIA_TYPE m_type{};
    std::vector<std::shared_ptr<std::vector<BYTE>>> m_pool;
};

class OnePin : public IEnumPins
{
public:
    OnePin(IPin* pin, bool done) : m_pin(pin), m_done(done) {}
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || iid == IID_IEnumPins) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --m_ref; if (!r) delete this; return r; }
    STDMETHODIMP Next(ULONG count, IPin** pins, ULONG* got) override
    {
        const ULONG n = count && !m_done ? 1 : 0;
        if (n) { m_pin.CopyTo(pins); m_done = true; }
        if (got) *got = n;
        return n == count ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG count) override { const bool ok = count <= (m_done ? 0u : 1u); if (count) m_done = true; return ok ? S_OK : S_FALSE; }
    STDMETHODIMP Reset() override { m_done = false; return S_OK; }
    STDMETHODIMP Clone(IEnumPins** out) override { *out = new OnePin(m_pin.Get(), m_done); return S_OK; }
private:
    virtual ~OnePin() = default;
    std::atomic<ULONG> m_ref{ 1 };
    ComPtr<IPin> m_pin;
    bool m_done;
};

class Receiver : public IBaseFilter
{
public:
    ReceiverPin pin{ this };

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (iid == IID_IUnknown || iid == IID_IPersist || iid == IID_IMediaFilter || iid == IID_IBaseFilter)
        {
            *out = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --m_ref; if (!r) delete this; return r; }

    STDMETHODIMP GetClassID(CLSID* id) override { *id = GUID_NULL; return S_OK; }
    STDMETHODIMP Stop() override { pin.m_active = false; m_state = State_Stopped; return S_OK; }
    STDMETHODIMP Pause() override { pin.m_active = true; m_state = State_Paused; return S_OK; }
    STDMETHODIMP Run(REFERENCE_TIME) override { pin.m_active = true; m_state = State_Running; return S_OK; }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* state) override { *state = m_state; return S_OK; }
    STDMETHODIMP SetSyncSource(IReferenceClock* clock) override { m_clock = clock; return S_OK; }
    STDMETHODIMP GetSyncSource(IReferenceClock** out) override { *out = nullptr; return m_clock ? m_clock.CopyTo(out) : S_OK; }
    STDMETHODIMP EnumPins(IEnumPins** out) override { *out = new OnePin(&pin, false); return S_OK; }
    STDMETHODIMP FindPin(LPCWSTR id, IPin** out) override
    {
        *out = nullptr;
        if (wcscmp(id, L"In")) return VFW_E_NOT_FOUND;
        *out = &pin;
        pin.AddRef();
        return S_OK;
    }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* info) override
    {
        wcscpy_s(info->achName, L"Console View");
        info->pGraph = m_graph;
        if (m_graph) m_graph->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* graph, LPCWSTR) override { m_graph = graph; return S_OK; }   // not counted, by design
    STDMETHODIMP QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }
private:
    virtual ~Receiver() = default;
    std::atomic<ULONG> m_ref{ 1 };
    std::atomic<FILTER_STATE> m_state{ State_Stopped };
    IFilterGraph* m_graph = nullptr;
    ComPtr<IReferenceClock> m_clock;
};

ULONG ReceiverPin::AddRef() { return m_owner->AddRef(); }
ULONG ReceiverPin::Release() { return m_owner->Release(); }
HRESULT ReceiverPin::QueryPinInfo(PIN_INFO* info)
{
    info->pFilter = m_owner;
    m_owner->AddRef();
    info->dir = PINDIR_INPUT;
    wcscpy_s(info->achName, L"In");
    return S_OK;
}

// ---- Opening the card -----------------------------------------------------------------------

class DirectShowSource : public VideoSource
{
public:
    ComPtr<IGraphBuilder> graph;
    ComPtr<ICaptureGraphBuilder2> builder;
    ComPtr<IBaseFilter> card;
    ComPtr<Receiver> receiver;
    ~DirectShowSource() override
    {
        ComPtr<IMediaControl> control;
        if (receiver) receiver->pin.m_active = false;
        if (graph && SUCCEEDED(graph.As(&control))) control->Stop();
        if (graph && receiver) graph->RemoveFilter(receiver.Get());
        if (graph && card) graph->RemoveFilter(card.Get());
    }
};

struct Candidate
{
    AM_MEDIA_TYPE* type = nullptr;
    VideoMode mode;
};
struct Candidates : std::vector<Candidate>
{
    ~Candidates() { for (auto& c : *this) FreeType(c.type); }
    int Add(const AM_MEDIA_TYPE& mt, REFERENCE_TIME interval)
    {
        ParsedType p;
        if (!ParseType(mt, p) || p.interlaced) return -1;
        Candidate c;
        c.type = (AM_MEDIA_TYPE*)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
        if (!c.type) return -1;
        if (FAILED(CopyType(*c.type, mt))) { CoTaskMemFree(c.type); return -1; }
        if (interval > 0) SetInterval(*c.type, interval);
        c.mode.width = p.format.width;
        c.mode.height = p.format.height;
        c.mode.pixels = p.format.pixels;
        c.mode.fps = interval > 0 ? 1e7 / double(interval) : p.fps;
        push_back(c);
        return (int)size() - 1;
    }
};

static ComPtr<IPin> FindVideoPin(DirectShowSource& s)
{
    ComPtr<IPin> pin;
    for (const GUID* category : { &PIN_CATEGORY_CAPTURE, &PIN_CATEGORY_PREVIEW, (const GUID*)nullptr })
        if (SUCCEEDED(s.builder->FindPin(s.card.Get(), PINDIR_OUTPUT, category, &MEDIATYPE_Video, FALSE, 0, &pin)) && pin) break;
    return pin;
}

HRESULT OpenDirectShow(const VideoDevice& dev, std::unique_ptr<VideoSource>& out)
{
    auto s = std::make_unique<DirectShowSource>();
    HRESULT hr;
    ComPtr<IBindCtx> bind;
    ComPtr<IMoniker> moniker;
    ULONG eaten = 0;
    if (FAILED(hr = CreateBindCtx(0, &bind))) return hr;
    if (FAILED(hr = MkParseDisplayName(bind.Get(), dev.dshowMoniker.c_str(), &eaten, &moniker))) return hr;
    if (FAILED(hr = moniker->BindToObject(bind.Get(), nullptr, IID_PPV_ARGS(&s->card)))) return hr;
    if (FAILED(hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s->graph)))) return hr;
    if (FAILED(hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s->builder)))) return hr;
    s->receiver.Attach(new Receiver());
    if (FAILED(hr = s->builder->SetFiltergraph(s->graph.Get()))) return hr;
    if (FAILED(hr = s->graph->AddFilter(s->card.Get(), L"Capture card"))) return hr;
    if (FAILED(hr = s->graph->AddFilter(s->receiver.Get(), L"Console View"))) return hr;

    ComPtr<IPin> pin = FindVideoPin(*s);
    if (!pin) return VFW_E_NOT_FOUND;

    Candidates list;
    int current = -1;
    ComPtr<IAMStreamConfig> config;
    if (SUCCEEDED(pin.As(&config)))
    {
        // PCIe drivers normally report the mode matching the incoming HDMI signal as the present one.
        AM_MEDIA_TYPE* mt = nullptr;
        if (SUCCEEDED(config->GetFormat(&mt)) && mt) { current = list.Add(*mt, 0); FreeType(mt); }
        int count = 0, size = 0;
        config->GetNumberOfCapabilities(&count, &size);
        std::vector<BYTE> caps(std::max<size_t>(size_t(std::max(size, 0)), sizeof(VIDEO_STREAM_CONFIG_CAPS)));
        for (int i = 0; i < count; i++)
        {
            mt = nullptr;
            if (config->GetStreamCaps(i, &mt, caps.data()) != S_OK || !mt) continue;
            const auto& c = *reinterpret_cast<const VIDEO_STREAM_CONFIG_CAPS*>(caps.data());
            const REFERENCE_TIME sixty = 166667;
            list.Add(*mt, 0);
            if (c.MinFrameInterval > 0) list.Add(*mt, c.MinFrameInterval);
            if (c.MinFrameInterval > 0 && c.MinFrameInterval < sixty && c.MaxFrameInterval >= sixty) list.Add(*mt, sixty);
            FreeType(mt);
        }
    }
    std::vector<VideoMode> modes;
    for (auto& c : list) modes.push_back(c.mode);
    const int pick = ChooseMode(modes, current);

    AM_MEDIA_TYPE* wanted = pick >= 0 ? list[pick].type : nullptr;
    const bool compressed = pick >= 0 && modes[pick].pixels == Pixels::MJPEG;
    if (wanted && config && FAILED(hr = config->SetFormat(wanted))) Log(L"dshow: SetFormat 0x%08X", (unsigned)hr);
    if (compressed) hr = s->graph->Connect(pin.Get(), &s->receiver->pin);    // lets Windows add its MJPEG decoder
    else
    {
        hr = s->graph->ConnectDirect(pin.Get(), &s->receiver->pin, wanted);
        if (FAILED(hr) && wanted) hr = s->graph->ConnectDirect(pin.Get(), &s->receiver->pin, nullptr);
    }
    if (FAILED(hr)) return hr;

    ComPtr<IMediaFilter> clock;
    ComPtr<IMediaControl> control;
    if (SUCCEEDED(s->graph.As(&clock))) clock->SetSyncSource(nullptr);
    if (FAILED(hr = s->graph.As(&control))) return hr;

    const ParsedType& p = s->receiver->pin.m_parsed;
    VideoMode mode;
    mode.width = p.format.width;
    mode.height = p.format.height;
    mode.pixels = compressed ? Pixels::MJPEG : p.format.pixels;
    mode.fps = p.fps;
    VideoOpened(mode, p.bt601, p.fullRange, L"DirectShow");
    if (FAILED(hr = control->Run())) return hr;
    out = std::move(s);
    return S_OK;
}
