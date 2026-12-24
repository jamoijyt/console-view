# Console View

A tiny Windows app that shows your HDMI capture card's picture and plays its sound the moment you open it, with as little delay as possible. Play your console on your PC screen without setting up OBS.

![Windows 10/11](https://img.shields.io/badge/Windows-10%20%2F%2011-blue)

## Download

**[Download ConsoleView.exe](https://github.com/jamoijyt/console-view/releases/latest/download/ConsoleView.exe)** and double-click it. It is a single file with nothing to install.

The app is not code-signed, so Windows may warn about an unknown publisher the first time.

## Controls

| Action | How |
|---|---|
| Full screen | Double-click, F11, F or Alt+Enter (Esc to leave) |
| Volume | Mouse wheel or up/down arrows |
| Mute | M |
| Prevent tearing (adds a few ms) | V |
| Always on top | T |
| Show live delay figures | I |
| Sound output, colours and everything else | Right-click |

## Tips for the lowest delay

- Use wired headphones or speakers. Bluetooth adds a delay that no app can remove.
- Plug the capture card into a USB 3 port, so it can send uncompressed 1080p60.
- Leave "Prevent tearing" off unless you notice tearing.
- Close OBS first. Only one app can use the card at a time.

## Supported cards

Built for and tested with the UGREEN HDMI Capture Card. It also looks for other cards with "HDMI" and "capture" in their name, or generic "USB3 Video" devices, but those are untested. It never opens ordinary webcams.

## How it works

- **Video:** Media Foundation hands each frame to Direct3D 11, which converts and shows it immediately. Frames are never queued; if a newer one arrives, the older one is dropped.
- **Audio:** WASAPI reads the card in exclusive mode where possible and plays through the normal shared output. Playback speed is adjusted by a fraction of a percent to keep the buffer small without it running dry.

With the UGREEN card, the app measured about 17 ms from the start of a frame's USB transfer to handing it to the display, and about 13-15 ms of audio buffering. This excludes delay inside the card, the monitor and the audio device.

## Building

Install Visual Studio 2022 with "Desktop development with C++", then run `build.bat`.

To record a diagnostic log, run `"Console View.exe" --log log.txt`.
