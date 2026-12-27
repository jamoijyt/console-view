// Window, keyboard, mouse, menu and saved settings.
#include "common.h"
#include <windowsx.h>
#include <dbt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <cwctype>
#include <cmath>
#include <algorithm>

Settings g_settings;
Stats g_stats;

static const wchar_t* kClass = L"ConsoleViewWindow";
static const wchar_t* kTitle = L"Console View";
static HWND g_hwnd;
static bool g_fullscreen, g_onTop, g_cursorHidden, g_menuOpen;
static WINDOWPLACEMENT g_placement{ sizeof(WINDOWPLACEMENT) };
static std::wstring g_ini, g_logPath;
static std::mutex g_logLock;
static double g_lastMouse;
static POINT g_lastPoint{ -1, -1 };

enum { ID_FULLSCREEN = 1, ID_MUTE, ID_TEARFREE, ID_ONTOP, ID_STATS, ID_QUIT, ID_709, ID_601, ID_LIMITED, ID_FULL,
    ID_OUTPUT = 1000, ID_INPUT = 2000, ID_CARD = 3000, ID_MODE = 4000 };

void Log(const wchar_t* fmt, ...)
{
    if (g_logPath.empty()) return;
    std::lock_guard<std::mutex> guard(g_logLock);
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a, ccs=UTF-8") || !f) return;
    va_list args;
    va_start(args, fmt);
    fwprintf(f, L"[%8.3f] ", QpcSeconds());
    vfwprintf(f, fmt, args);
    fwprintf(f, L"\n");
    va_end(args);
    fclose(f);
}

static std::wstring IniGet(const wchar_t* key, const wchar_t* def)
{
    wchar_t buf[512];
    GetPrivateProfileStringW(L"ConsoleView", key, def, buf, 512, g_ini.c_str());
    return buf;
}
static void IniSet(const wchar_t* key, const std::wstring& v) { WritePrivateProfileStringW(L"ConsoleView", key, v.c_str(), g_ini.c_str()); }

static void LoadSettings()
{
    wchar_t* dir = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &dir)))
    {
        g_ini = std::wstring(dir) + L"\\ConsoleView";
        CreateDirectoryW(g_ini.c_str(), nullptr);
        g_ini += L"\\settings.ini";
    }
    CoTaskMemFree(dir);
    g_settings.volume = std::clamp(_wtoi(IniGet(L"Volume", L"100").c_str()), 0, 100) / 100.0f;
    g_settings.tearFree = IniGet(L"TearFree", L"0") == L"1";
    g_settings.bt601 = IniGet(L"BT601", L"0") == L"1";
    g_settings.fullRange = IniGet(L"FullRange", L"0") == L"1";
    g_settings.coloursChosen = IniGet(L"ColoursChosen", L"0") == L"1";
    g_settings.audioOutputId = IniGet(L"AudioOutput", L"");
    g_settings.audioInputId = IniGet(L"AudioInput", L"");
    g_settings.videoDevice = IniGet(L"CaptureCard", L"");
    g_settings.videoMode = IniGet(L"PictureMode", L"");
    g_onTop = IniGet(L"AlwaysOnTop", L"0") == L"1";
}

static void SaveSettings()
{
    IniSet(L"Volume", std::to_wstring((int)std::lround(g_settings.volume * 100)));
    IniSet(L"TearFree", g_settings.tearFree ? L"1" : L"0");
    IniSet(L"BT601", g_settings.bt601 ? L"1" : L"0");
    IniSet(L"FullRange", g_settings.fullRange ? L"1" : L"0");
    IniSet(L"ColoursChosen", g_settings.coloursChosen ? L"1" : L"0");
    IniSet(L"AudioOutput", g_settings.audioOutputId);
    IniSet(L"AudioInput", g_settings.audioInputId);
    IniSet(L"CaptureCard", g_settings.videoDevice);
    IniSet(L"PictureMode", g_settings.videoMode);
    IniSet(L"AlwaysOnTop", g_onTop ? L"1" : L"0");
    IniSet(L"Fullscreen", g_fullscreen ? L"1" : L"0");
    WINDOWPLACEMENT wp{ sizeof wp };
    if (g_fullscreen) wp = g_placement; else GetWindowPlacement(g_hwnd, &wp);
    const RECT& r = wp.rcNormalPosition;
    wchar_t buf[80];
    swprintf_s(buf, L"%ld,%ld,%ld,%ld,%d", r.left, r.top, r.right, r.bottom, wp.showCmd == SW_SHOWMAXIMIZED);
    IniSet(L"Window", buf);
}

static void SetFullscreen(bool on)
{
    if (on == g_fullscreen) return;
    g_fullscreen = on;
    LONG_PTR style = GetWindowLongPtrW(g_hwnd, GWL_STYLE);
    if (on)
    {
        GetWindowPlacement(g_hwnd, &g_placement);
        MONITORINFO mi{ sizeof mi };
        GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& r = mi.rcMonitor;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(g_hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_NOZORDER);
    }
    else
    {
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &g_placement);
        SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
}

static void ToastVolume()
{
    wchar_t buf[40];
    swprintf_s(buf, g_settings.muted ? L"Muted" : L"Volume %d%%", (int)std::lround(g_settings.volume * 100));
    RendererToast(buf, 1.2);
}

static void ChangeVolume(int percent)
{
    int v = std::clamp((int)std::lround(g_settings.volume * 100) + percent, 0, 100);
    g_settings.volume = v / 100.0f;
    g_settings.muted = false;
    ToastVolume();
}

// The lists shown in the last menu. The first entry of each is "automatic" and stores nothing.
static std::vector<std::wstring> g_outputIds, g_inputIds, g_cardIds, g_modeIds;

static bool Choose(int id, int base, const std::vector<std::wstring>& ids, std::wstring& setting)
{
    if (id < base || id >= base + (int)ids.size()) return false;
    std::lock_guard<std::mutex> guard(g_settings.lock);
    setting = ids[id - base];
    return true;
}

static void Command(int id)
{
    switch (id)
    {
    case ID_FULLSCREEN: SetFullscreen(!g_fullscreen); break;
    case ID_MUTE: g_settings.muted = !g_settings.muted; ToastVolume(); break;
    case ID_TEARFREE:
        g_settings.tearFree = !g_settings.tearFree;
        RendererToast(g_settings.tearFree ? L"Tear-free" : L"Lowest latency", 1.5);
        break;
    case ID_ONTOP:
        g_onTop = !g_onTop;
        SetWindowPos(g_hwnd, g_onTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        break;
    case ID_STATS: g_settings.showStats = !g_settings.showStats; RendererRedraw(); break;
    case ID_709: case ID_601: case ID_LIMITED: case ID_FULL:
        if (id == ID_709 || id == ID_601) g_settings.bt601 = id == ID_601;
        else g_settings.fullRange = id == ID_FULL;
        g_settings.coloursChosen = true;
        RendererRedraw();
        break;
    case ID_QUIT: DestroyWindow(g_hwnd); return;
    default:
        if (Choose(id, ID_OUTPUT, g_outputIds, g_settings.audioOutputId) ||
            Choose(id, ID_INPUT, g_inputIds, g_settings.audioInputId)) AudioRecheck();
        else if (Choose(id, ID_MODE, g_modeIds, g_settings.videoMode)) VideoReopen();
        else if (Choose(id, ID_CARD, g_cardIds, g_settings.videoDevice))
        {
            // A mode or sound input picked for one card makes no sense for another.
            std::lock_guard<std::mutex> guard(g_settings.lock);
            g_settings.videoMode.clear();
            g_settings.audioInputId.clear();
            VideoReopen();
        }
        else return;
    }
    SaveSettings();
}

static void ShowMenu(POINT at)
{
    HMENU menu = CreatePopupMenu(), sound = CreatePopupMenu(), colour = CreatePopupMenu();
    HMENU input = CreatePopupMenu(), cards = CreatePopupMenu(), modes = CreatePopupMenu();
    auto add = [](HMENU m, int id, const wchar_t* text, bool checked)
    { AppendMenuW(m, MF_STRING | (checked ? MF_CHECKED : 0), id, text); };

    // Each list starts with an automatic entry, then the actual choices.
    auto begin = [&](HMENU m, int base, std::vector<std::wstring>& ids, const wchar_t* automatic, const std::wstring& chosen)
    {
        ids.assign(1, L"");
        add(m, base, automatic, chosen.empty());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    };
    auto item = [&](HMENU m, int base, std::vector<std::wstring>& ids, const std::wstring& id, const std::wstring& text, const std::wstring& chosen)
    {
        add(m, base + (int)ids.size(), text.c_str(), id == chosen);
        ids.push_back(id);
    };
    begin(sound, ID_OUTPUT, g_outputIds, L"Windows default", g_settings.audioOutputId);
    for (auto& d : AudioListDevices(false)) item(sound, ID_OUTPUT, g_outputIds, d.id, d.name, g_settings.audioOutputId);
    begin(input, ID_INPUT, g_inputIds, L"The capture card", g_settings.audioInputId);
    for (auto& d : AudioListDevices(true)) item(input, ID_INPUT, g_inputIds, d.id, d.name, g_settings.audioInputId);
    begin(cards, ID_CARD, g_cardIds, L"Find automatically", g_settings.videoDevice);
    for (auto& d : ListVideoDevices()) item(cards, ID_CARD, g_cardIds, d.key, DescribeDevice(d), g_settings.videoDevice);
    begin(modes, ID_MODE, g_modeIds, L"Automatic", g_settings.videoMode);
    for (auto& name : VideoModeNames()) item(modes, ID_MODE, g_modeIds, name, name + L" fps", g_settings.videoMode);

    add(colour, ID_709, L"HD colours (BT.709)", !g_settings.bt601);
    add(colour, ID_601, L"SD colours (BT.601)", g_settings.bt601);
    AppendMenuW(colour, MF_SEPARATOR, 0, nullptr);
    add(colour, ID_LIMITED, L"Limited range", !g_settings.fullRange);
    add(colour, ID_FULL, L"Full range (if the picture is too dark or too contrasty)", g_settings.fullRange);

    add(menu, ID_FULLSCREEN, L"Full screen\tF11", g_fullscreen);
    add(menu, ID_MUTE, L"Mute\tM", g_settings.muted);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)cards, L"Capture card");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)modes, L"Picture mode");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)input, L"Take sound from");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)sound, L"Play sound through");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    add(menu, ID_TEARFREE, L"Prevent tearing (adds a few ms)\tV", g_settings.tearFree);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)colour, L"Colours");
    add(menu, ID_ONTOP, L"Always on top\tT", g_onTop);
    add(menu, ID_STATS, L"Show latency\tI", g_settings.showStats);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    add(menu, ID_QUIT, L"Quit", false);

    g_menuOpen = true;
    int id = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, g_hwnd, nullptr);
    g_menuOpen = false;
    g_lastMouse = QpcSeconds();
    DestroyMenu(menu);
    if (id) Command(id);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_SIZE:
        RendererResize(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        ValidateRect(hwnd, nullptr);
        RendererRedraw();
        return 0;
    case WM_DPICHANGED:
        if (!g_fullscreen)
        {
            auto r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = { 320, 220 };
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_UP) { ChangeVolume(5); return 0; }
        if (wp == VK_DOWN) { ChangeVolume(-5); return 0; }
        if (lp & (1 << 30)) return 0;    // ignore auto-repeat
        switch (wp)
        {
        case VK_F11: case 'F': Command(ID_FULLSCREEN); break;
        case VK_ESCAPE: if (g_fullscreen) Command(ID_FULLSCREEN); break;
        case 'M': Command(ID_MUTE); break;
        case 'V': Command(ID_TEARFREE); break;
        case 'T': Command(ID_ONTOP); RendererToast(g_onTop ? L"Always on top" : L"Not on top", 1.5); break;
        case 'I': Command(ID_STATS); break;
        }
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { if (!(lp & (1 << 30))) Command(ID_FULLSCREEN); return 0; }
        break;
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0;   // no beep on Alt+Enter
        break;
    case WM_LBUTTONDBLCLK:
        Command(ID_FULLSCREEN);
        return 0;
    case WM_MOUSEWHEEL:
        ChangeVolume(GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 5 : -5);
        return 0;
    case WM_CONTEXTMENU:
    {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (p.x == -1 && p.y == -1) { p = { 40, 40 }; ClientToScreen(hwnd, &p); }
        ShowMenu(p);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (p.x != g_lastPoint.x || p.y != g_lastPoint.y)    // Windows also sends this without real movement
        {
            g_lastPoint = p;
            g_lastMouse = QpcSeconds();
            if (g_cursorHidden) { g_cursorHidden = false; SetCursor(LoadCursorW(nullptr, IDC_ARROW)); }
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT)
        {
            SetCursor(g_cursorHidden ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_TIMER:
    {
        // Clears expired messages when no video is arriving, refreshes stats and hides an idle mouse pointer.
        RendererRedraw();
        POINT p;
        GetCursorPos(&p);
        if (!g_cursorHidden && !g_menuOpen && GetForegroundWindow() == hwnd && WindowFromPoint(p) == hwnd &&
            QpcSeconds() - g_lastMouse > 2)
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            ScreenToClient(hwnd, &p);
            if (PtInRect(&rc, p)) { g_cursorHidden = true; SetCursor(nullptr); }
        }
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_SCREENSAVE || (wp & 0xFFF0) == SC_KEYMENU) return 0;
        break;
    case WM_DEVICECHANGE:
        if (wp == DBT_DEVNODES_CHANGED) VideoDevicesChanged();
        return TRUE;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_ENDSESSION:
        if (wp) SaveSettings();
        return 0;
    case WM_DESTROY:
        SaveSettings();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static RECT StartRect(bool& maximised)
{
    RECT r{};
    int max = 0;
    maximised = false;
    if (swscanf_s(IniGet(L"Window", L"").c_str(), L"%ld,%ld,%ld,%ld,%d", &r.left, &r.top, &r.right, &r.bottom, &max) == 5 &&
        r.right - r.left >= 320 && r.bottom - r.top >= 200 && MonitorFromRect(&r, MONITOR_DEFAULTTONULL))
    {
        maximised = max != 0;
        return r;
    }
    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    const UINT dpi = GetDpiForSystem();
    RECT want{ 0, 0, MulDiv(1280, dpi, 96), MulDiv(720, dpi, 96) };
    AdjustWindowRectExForDpi(&want, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const RECT& wa = mi.rcWork;
    const int w = std::min(want.right - want.left, wa.right - wa.left), h = std::min(want.bottom - want.top, wa.bottom - wa.top);
    r.left = wa.left + (wa.right - wa.left - w) / 2;
    r.top = wa.top + (wa.bottom - wa.top - h) / 2;
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i + 1 < argc; i++)
        if (!_wcsicmp(argv[i], L"--log")) g_logPath = argv[++i];
    LocalFree(argv);

    CreateMutexW(nullptr, FALSE, L"ConsoleViewSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        if (HWND other = FindWindowW(kClass, nullptr))
        {
            if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE power{ PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0 };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof power);   // stay fast when not focused
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);          // a controller does not keep the PC awake

    LoadSettings();
    // The card needs a moment to start, so begin opening it before the window exists.
    VideoStart();
    AudioStart();

    WNDCLASSEXW wc{ sizeof wc };
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    bool maximised = false;
    const RECT r = StartRect(maximised);
    g_hwnd = CreateWindowExW(0, kClass, kTitle, WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return 1;
    WINDOWPLACEMENT place{ sizeof place };
    GetWindowPlacement(g_hwnd, &place);
    place.rcNormalPosition = r;
    place.showCmd = SW_HIDE;
    SetWindowPlacement(g_hwnd, &place);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);

    g_lastMouse = QpcSeconds();
    RendererStart(g_hwnd);
    if (g_onTop) SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    ShowWindow(g_hwnd, maximised ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    if (IniGet(L"Fullscreen", L"0") == L"1") SetFullscreen(true);
    SetForegroundWindow(g_hwnd);
    SetTimer(g_hwnd, 1, 500, nullptr);
    RendererToast(L"Double-click for full screen  \x00B7  Scroll for volume  \x00B7  Right-click for options", 5);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    RendererStop();
    VideoStop();
    AudioStop();
    CoUninitialize();
    return 0;
}
