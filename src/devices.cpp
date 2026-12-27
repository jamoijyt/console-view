// Finds capture cards and works out what they are from the description Windows holds for the
// hardware: its name, maker, which bus it sits on, and which other devices are the same card.
#include "common.h"
#include <dshow.h>
#include <mfapi.h>
#include <mfidl.h>
#include <cfgmgr32.h>
#include <algorithm>
#include <cwctype>
#include <initguid.h>
#include <devpkey.h>
#include <pciprop.h>

static std::mutex g_lock;
static VideoDevice g_card;
static bool g_haveCard;

static std::wstring Lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

static std::wstring NodeText(DEVINST node, const DEVPROPKEY& key)
{
    wchar_t buf[1024] = {};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof buf - sizeof(wchar_t);
    if (CM_Get_DevNode_PropertyW(node, &key, &type, reinterpret_cast<PBYTE>(buf), &size, 0) != CR_SUCCESS) return L"";
    return type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST ? buf : L"";
}

template <class T> static bool NodeValue(DEVINST node, const DEVPROPKEY& key, DEVPROPTYPE want, T& value)
{
    DEVPROPTYPE type = 0;
    ULONG size = sizeof value;
    return CM_Get_DevNode_PropertyW(node, &key, &type, reinterpret_cast<PBYTE>(&value), &size, 0) == CR_SUCCESS && type == want;
}

Hardware ReadHardware(const std::wstring& interfacePath)
{
    Hardware hw;
    wchar_t instance[512] = {};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof instance;
    DEVINST node = 0;
    if (interfacePath.empty() ||
        CM_Get_Device_Interface_PropertyW(interfacePath.c_str(), &DEVPKEY_Device_InstanceId, &type,
            reinterpret_cast<PBYTE>(instance), &size, 0) != CR_SUCCESS ||
        CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return hw;

    hw.known = true;
    hw.instance = instance;
    hw.description = NodeText(node, DEVPKEY_Device_DeviceDesc);
    hw.busDescription = NodeText(node, DEVPKEY_Device_BusReportedDeviceDesc);
    hw.maker = NodeText(node, DEVPKEY_Device_Manufacturer);
    NodeValue(node, DEVPKEY_Device_ContainerId, DEVPROP_TYPE_GUID, hw.container);
    DEVINST parent = 0;
    if (CM_Get_Parent(&parent, node, 0) == CR_SUCCESS) hw.parentDescription = NodeText(parent, DEVPKEY_Device_DeviceDesc);

    // A card's driver may add layers of its own, so climb until a real bus is reached.
    // USB is checked at each step before PCI, because every USB port eventually hangs off PCI.
    for (int depth = 0; depth < 6; depth++)
    {
        const std::wstring bus = Lower(NodeText(node, DEVPKEY_Device_EnumeratorName));
        if (depth == 0) hw.bus = NodeText(node, DEVPKEY_Device_EnumeratorName);
        if (bus == L"usb") { hw.bus = L"USB"; break; }
        if (bus == L"root" || bus == L"swd" || bus == L"sw") { hw.bus = L"Virtual"; break; }
        if (bus == L"pci")
        {
            UINT32 value = 0;
            hw.bus = NodeValue(node, DEVPKEY_PciDevice_CurrentLinkWidth, DEVPROP_TYPE_UINT32, value) && value ? L"PCIe" : L"PCI";
            if (NodeValue(node, DEVPKEY_Device_BusNumber, DEVPROP_TYPE_UINT32, value)) hw.pciBus = (int)value;
            break;
        }
        if (CM_Get_Parent(&node, node, 0) != CR_SUCCESS) break;
    }
    return hw;
}

static bool OnPci(const Hardware& hw) { return hw.bus == L"PCIe" || hw.bus == L"PCI"; }

// Judges by what the device does, never by brand alone: UGREEN, Elgato and others also sell
// headsets and webcams.
static int DescriptionScore(const std::wstring& text)
{
    const std::wstring s = L" " + Lower(text) + L" ";
    auto any = [&](std::initializer_list<const wchar_t*> words)
    { return std::any_of(words.begin(), words.end(), [&](const wchar_t* w) { return s.find(w) != std::wstring::npos; }); };

    if (any({ L"virtual", L"camo ", L"broadcast", L"droidcam", L"ndi " })) return 0;
    const bool capture = any({ L"capture" }), hdmi = any({ L"hdmi", L" sdi" });
    if (capture && hdmi) return 50;
    if (capture || hdmi || any({ L"cam link", L"live gamer", L"decklink", L"intensity pro", L"intensity shuttle",
        L"magewell", L"4k60 pro", L"hd60", L"colossus", L"video grabber", L"usb3 video", L"usb3.0 video",
        L"macrosilicon", L"vid_345f", L"vid_534d" })) return 40;
    if (any({ L"cam ", L"camera", L"webcam", L"facecam", L"imaging", L"sensor", L"scanner" })) return -1;
    return 0;
}

static int VideoScore(const VideoDevice& d)
{
    // The name is judged first, so "Something Webcam" is ruled out whatever its driver is called.
    const int byName = DescriptionScore(d.name);
    if (byName < 0 || d.hw.bus == L"Virtual") return 0;
    int score = std::max(byName, DescriptionScore(d.hw.busDescription));
    score = std::max(score, DescriptionScore(d.hw.description + L" " + d.hw.maker + L" " + d.hw.parentDescription + L" " + d.hw.instance));
    // A video source fitted straight onto PCI is a capture card even if its name says nothing useful.
    // Laptop cameras can sit there too, but those describe themselves as cameras.
    if (OnPci(d.hw) && DescriptionScore(d.hw.description) >= 0) score = std::max(score, 0) + 45;
    return std::max(score, 0);
}

// The same device has a different class GUID in each API; the rest of the path matches.
static std::wstring PathKey(const std::wstring& path)
{
    const std::wstring s = Lower(path);
    const size_t open = s.find(L"#{"), close = s.find(L'}', open == std::wstring::npos ? 0 : open);
    if (open == std::wstring::npos || close == std::wstring::npos) return s;
    return s.substr(0, open) + s.substr(close + 1);
}

static std::wstring BagText(IPropertyBag* bag, const wchar_t* name)
{
    VARIANT v;
    VariantInit(&v);
    std::wstring s;
    if (SUCCEEDED(bag->Read(name, &v, nullptr)) && v.vt == VT_BSTR && v.bstrVal) s = v.bstrVal;
    VariantClear(&v);
    return s;
}

static VideoDevice& Entry(std::vector<VideoDevice>& list, const std::wstring& key)
{
    for (auto& d : list) if (d.key == key) return d;
    list.emplace_back();
    list.back().key = key;
    return list.back();
}

std::vector<VideoDevice> ListVideoDevices()
{
    std::vector<VideoDevice> list;

    ComPtr<IMFAttributes> attrs;
    IMFActivate** found = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1)) &&
        SUCCEEDED(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) &&
        SUCCEEDED(MFEnumDeviceSources(attrs.Get(), &found, &count)))
    {
        for (UINT32 i = 0; i < count; i++)
        {
            wchar_t *name = nullptr, *link = nullptr;
            UINT32 len = 0;
            found[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
            found[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &len);
            if (name && link)
            {
                VideoDevice& d = Entry(list, PathKey(link));
                d.name = name;
                d.mfLink = link;
            }
            CoTaskMemFree(name);
            CoTaskMemFree(link);
            found[i]->Release();
        }
        CoTaskMemFree(found);
    }

    // DirectShow also sees cards whose drivers predate Media Foundation, which many PCIe cards' do.
    ComPtr<ICreateDevEnum> devEnum;
    ComPtr<IEnumMoniker> monikers;
    if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devEnum))) &&
        devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &monikers, 0) == S_OK)
    {
        ComPtr<IMoniker> moniker;
        while (monikers->Next(1, moniker.ReleaseAndGetAddressOf(), nullptr) == S_OK)
        {
            ComPtr<IPropertyBag> bag;
            wchar_t* display = nullptr;
            if (FAILED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) continue;
            if (FAILED(moniker->GetDisplayName(nullptr, nullptr, &display)) || !display) continue;
            const std::wstring path = BagText(bag.Get(), L"DevicePath"), name = BagText(bag.Get(), L"FriendlyName");
            VideoDevice& d = Entry(list, path.empty() ? Lower(display) : PathKey(path));
            if (d.name.empty()) d.name = name;
            d.dshowMoniker = display;
            if (d.mfLink.empty() && !path.empty()) d.hw = ReadHardware(path);
            CoTaskMemFree(display);
        }
    }

    for (auto& d : list)
    {
        if (!d.hw.known) d.hw = ReadHardware(d.mfLink);
        d.score = VideoScore(d);
    }
    std::stable_sort(list.begin(), list.end(), [](const VideoDevice& a, const VideoDevice& b) { return a.score > b.score; });
    return list;
}

const VideoDevice* PickVideoDevice(const std::vector<VideoDevice>& list, const std::wstring& chosenKey)
{
    if (!chosenKey.empty())
        for (auto& d : list) if (d.key == chosenKey) return &d;
    return !list.empty() && list.front().score > 0 ? &list.front() : nullptr;
}

static bool RealContainer(const GUID& g)
{
    // {00000000-0000-0000-FFFF-FFFFFFFFFFFF} means "part of the computer itself".
    static const GUID computer = { 0, 0, 0, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF } };
    return g != GUID{} && g != computer;
}

int AudioMatchScore(const std::wstring& interfacePath, const std::wstring& name, const VideoDevice& card)
{
    const Hardware hw = ReadHardware(interfacePath);
    if (hw.known && card.hw.known)
    {
        if (RealContainer(hw.container) && hw.container == card.hw.container) return 1000;
        // Each PCIe slot gets its own bus number; bus 0 is the motherboard.
        if (OnPci(hw) && OnPci(card.hw) && hw.pciBus > 0 && hw.pciBus == card.hw.pciBus) return 1000;
        // Definitely a different physical device: never use it, whatever it is called.
        if (hw.bus == L"USB" || hw.bus.rfind(L"BTH", 0) == 0 || hw.bus == L"Virtual") return 0;
    }
    if (card.name.size() >= 4 && Lower(name).find(Lower(card.name)) != std::wstring::npos) return 500;
    return std::max(0, DescriptionScore(name + L" " + hw.description));
}

std::wstring DescribeDevice(const VideoDevice& d)
{
    // "USB Video Device" and the like say nothing; prefer what the hardware calls itself.
    std::wstring name = d.name;
    const std::wstring low = Lower(name);
    if ((low.empty() || low == L"usb video device") && !d.hw.busDescription.empty()) name = d.hw.busDescription;
    if (name.empty()) name = d.hw.description;
    return d.hw.bus.empty() || d.hw.bus == L"Virtual" ? name : name + L" (" + d.hw.bus + L")";
}

void SetCurrentCard(const VideoDevice* dev)
{
    bool changed;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        changed = g_haveCard != (dev != nullptr) || (dev && dev->key != g_card.key);
        g_haveCard = dev != nullptr;
        if (dev) g_card = *dev;
    }
    if (changed) AudioRecheck();
}

bool GetCurrentCard(VideoDevice& dev)
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_haveCard) dev = g_card;
    return g_haveCard;
}
