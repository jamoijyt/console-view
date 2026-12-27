#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfobjects.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

inline int64_t QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
inline int64_t QpcFreq() { static int64_t f = [] { LARGE_INTEGER t; QueryPerformanceFrequency(&t); return t.QuadPart; }(); return f; }
inline double QpcSeconds() { return double(QpcNow()) / double(QpcFreq()); }

void Log(const wchar_t* fmt, ...);   // only writes when started with --log <file>

struct Settings
{
    std::atomic<float> volume{ 1.0f };
    std::atomic<bool>  muted{ false };
    std::atomic<bool>  tearFree{ false };
    std::atomic<bool>  bt601{ false };
    std::atomic<bool>  fullRange{ false };
    std::atomic<bool>  coloursChosen{ false };   // false = use what the card reports
    std::atomic<bool>  showStats{ false };
    std::mutex   lock;               // guards the strings; only the window thread writes them
    std::wstring audioOutputId;      // empty = follow the Windows default
    std::wstring audioInputId;       // empty = the capture card's own sound
    std::wstring videoDevice;        // empty = automatic
    std::wstring videoMode;          // empty = automatic, otherwise like "1920x1080@60"
};
extern Settings g_settings;

struct Stats
{
    std::atomic<int>   width{ 0 }, height{ 0 };
    std::atomic<bool>  compressed{ false };
    std::atomic<float> fps{ 0 };
    std::atomic<float> videoMs{ 0 };         // frame timestamp -> handed to the display
    std::atomic<bool>  driverStamp{ false }; // true: timed from the driver, false: from arrival in this app
    std::atomic<float> presentMs{ 0 };
    std::atomic<float> audioMs{ 0 };         // audio waiting inside this app
    std::atomic<int>   audioDropouts{ 0 };
    std::atomic<bool>  audioRunning{ false };
    std::atomic<float> capPeriodMs{ 0 }, renPeriodMs{ 0 };
    std::atomic<float> audioPeak{ 0 };
};
extern Stats g_stats;

// devices.cpp
struct Hardware
{
    bool known = false;
    std::wstring instance;         // e.g. PCI\VEN_1CD7&DEV_0010...
    std::wstring description;      // what the driver calls it
    std::wstring busDescription;   // what the hardware itself reports
    std::wstring maker;
    std::wstring parentDescription;
    std::wstring bus;              // "PCIe", "PCI", "USB", "Virtual" or the raw bus name
    int  pciBus = -1;              // PCI bus number of the card, for cards on PCI
    GUID container{};              // the same for every function of one USB device
};

struct VideoDevice
{
    std::wstring key;              // stable id used to remember the choice
    std::wstring name;
    std::wstring mfLink;           // set when Media Foundation can open it
    std::wstring dshowMoniker;     // set when DirectShow can open it
    Hardware hw;
    int score = 0;                 // 0 = not a capture card, so never opened automatically
};

std::vector<VideoDevice> ListVideoDevices();
const VideoDevice* PickVideoDevice(const std::vector<VideoDevice>& list, const std::wstring& chosenKey);
Hardware ReadHardware(const std::wstring& interfacePath);
// How surely a recording device is the sound of this card. 0 = unrelated (a headset mic, say).
int AudioMatchScore(const std::wstring& interfacePath, const std::wstring& name, const VideoDevice& card);
std::wstring DescribeDevice(const VideoDevice& dev);    // "UGREEN HDMI Capture (USB)"
void SetCurrentCard(const VideoDevice* dev);
bool GetCurrentCard(VideoDevice& dev);

// renderer.cpp
enum class Pixels { YUY2, UYVY, NV12, RGB32, RGB24, MJPEG };
struct FrameFormat
{
    Pixels pixels = Pixels::YUY2;
    int width = 0, height = 0;
    int stride = 0;                // bytes per row; negative when the rows are stored bottom-up
};
size_t FrameBytes(const FrameFormat& f);
struct Frame                       // holds either a Media Foundation sample or a copied buffer
{
    ComPtr<IMFSample> sample;
    std::shared_ptr<std::vector<BYTE>> bytes;
    FrameFormat format;
    int64_t arrived = 0;
};
bool RendererStart(HWND hwnd);
void RendererStop();
void RendererSubmit(Frame&& frame);
void RendererDropFrame();
void RendererResize(int width, int height);
void RendererRedraw();
void RendererSetStatus(const std::wstring& text);   // centre message shown when there is no picture
void RendererToast(const std::wstring& text, double seconds);

// video.cpp
void VideoStart();
void VideoStop();
void VideoDevicesChanged();
void VideoReopen();                                 // after the card or picture mode was changed
std::vector<std::wstring> VideoModeNames();         // modes of the open card, best first

// audio.cpp
struct AudioDevice { std::wstring id, name; };
void AudioStart();
void AudioStop();
void AudioRecheck();
std::vector<AudioDevice> AudioListDevices(bool inputs);
