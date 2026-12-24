#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

inline int64_t QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
inline int64_t QpcFreq() { static int64_t f = [] { LARGE_INTEGER t; QueryPerformanceFrequency(&t); return t.QuadPart; }(); return f; }
inline double QpcSeconds() { return double(QpcNow()) / double(QpcFreq()); }

// How strongly a device name looks like the capture card. 0 = not a capture card,
// so an ordinary webcam or microphone is never opened by accident.
int CaptureCardScore(const std::wstring& name);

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
    std::mutex   lock;
    std::wstring audioOutputId;      // empty = follow the Windows default
};
extern Settings g_settings;

struct Stats
{
    std::atomic<int>   width{ 0 }, height{ 0 };
    std::atomic<bool>  compressed{ false };
    std::atomic<float> fps{ 0 };
    std::atomic<float> videoMs{ 0 };      // frame timestamp -> handed to the display
    std::atomic<float> presentMs{ 0 };
    std::atomic<float> audioMs{ 0 };      // audio waiting inside this app
    std::atomic<int>   audioDropouts{ 0 };
    std::atomic<bool>  audioRunning{ false };
    std::atomic<bool>  audioExclusive{ false };
    std::atomic<float> capPeriodMs{ 0 }, renPeriodMs{ 0 };
    std::atomic<float> audioPeak{ 0 };
};
extern Stats g_stats;

// renderer.cpp
struct IMFSample;
bool RendererStart(HWND hwnd);
void RendererStop();
void RendererSubmit(IMFSample* sample, int width, int height, int stride);
void RendererResize(int width, int height);
void RendererRedraw();
void RendererSetStatus(const std::wstring& text);   // centre message shown when there is no picture
void RendererToast(const std::wstring& text, double seconds);

// video.cpp
void VideoStart();
void VideoStop();
void VideoDevicesChanged();

// audio.cpp
struct AudioOutput { std::wstring id, name; };
void AudioStart();
void AudioStop();
void AudioRecheck();
std::vector<AudioOutput> AudioListOutputs();
