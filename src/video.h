// Shared by the two ways of opening a card: Media Foundation (video.cpp) and DirectShow (dshow.cpp).
#pragma once
#include "common.h"

struct VideoMode
{
    int width = 0, height = 0;
    double fps = 0;
    Pixels pixels = Pixels::YUY2;
};

class VideoSource { public: virtual ~VideoSource() = default; };   // destroying it closes the card

std::wstring ModeName(const VideoMode& m);
// Index of the mode to use, or -1. "current" is the driver's present mode, or -1 if unknown.
int ChooseMode(const std::vector<VideoMode>& modes, int current);
void VideoOpened(const VideoMode& mode, bool bt601, bool fullRange, const wchar_t* api);
void VideoDeliver(Frame&& frame);
void VideoFailed(HRESULT hr);

HRESULT OpenDirectShow(const VideoDevice& dev, std::unique_ptr<VideoSource>& out);
