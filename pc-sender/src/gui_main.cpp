#include "session.h"
#include "audio_wasapi.h"
#include "usbmux.h"
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <objbase.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {
using namespace ts;
using std::wstring;
using std::to_wstring;

enum Id {
    Transport = 100, Usb, Tcp, DeviceLabel, Devices, Scan, PortLabel, Port, HostLabel, Host,
    Media, ScreenLabel, Screen, Refresh, SizeLabel, Resolution, FpsLabel, Fps, RateLabel, Rate,
    ModeLabel, SoundMode, StrictHardware, TargetLabel, SoundTarget, RefreshApps,
    Start, Test, Tray, Status, State, Codec, Metrics, History, Clear, Log,
    ShowWindowItem, StopItem, ExitItem
};
constexpr UINT MessagesReady = WM_APP + 1, SessionDone = WM_APP + 2,
               ScanDone = WM_APP + 3, TrayEvent = WM_APP + 4;
constexpr wchar_t Title[] = L"TS6 USB Stream  ·  电脑推流端";
constexpr COLORREF Accent = RGB(21, 90, 167);
constexpr struct { const wchar_t* text; uint16_t width, height; } sizes[] = {
    {L"原画 (跟随显示器)", 0, 0}, {L"1920x1080", 1920, 1080},
    {L"1280x720", 1280, 720}, {L"2560x1440", 2560, 1440}
};
constexpr uint16_t rates[] = {60, 30, 90, 120};
constexpr const wchar_t* audioModes[] = {
    L"排除指定应用 (防TS回声)", L"仅录制指定应用 (纯净游戏音)", L"全部系统声音", L"关闭音频"
};

wstring Wide(const std::string& value) {
    wstring result(value.size(), 0);
    result.resize(MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()),
                                     result.data(), int(result.size())));
    return result;
}
std::string Utf8(const wstring& value) {
    std::string result(value.size()*3, 0);
    result.resize(WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()),
                                     result.data(), int(result.size()), nullptr, nullptr));
    return result;
}
uint16_t Number(const wstring& input, const char* error) {
    auto digits = Utf8(input);
    uint16_t value{};
    auto end = digits.data() + digits.size();
    auto [p, ec] = std::from_chars(digits.data(), end, value);
    if (ec != std::errc{} || p != end || !value) throw std::invalid_argument(error);
    return value;
}

struct Settings {
    wstring path;
    Settings() {
        wchar_t root[MAX_PATH]{};
        DWORD len = GetEnvironmentVariableW(L"APPDATA", root, MAX_PATH);
        if (!len || len >= MAX_PATH) return;
        wstring dir = wstring(root) + L"\\TS6USBStream";
        if (CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
            path = dir + L"\\gui.ini";
    }
    wstring Read(const wchar_t* key, const wchar_t* fallback = L"") const {
        if (path.empty()) return fallback;
        wchar_t value[512]{};
        GetPrivateProfileStringW(L"Sender", key, fallback, value, DWORD(std::size(value)), path.c_str());
        return value;
    }
    int Index(const wchar_t* key, int count) const {
        int value = path.empty() ? 0 : int(GetPrivateProfileIntW(L"Sender", key, 0, path.c_str()));
        return value >= 0 && value < count ? value : 0;
    }
    bool Write(const wchar_t* key, const wstring& value) const {
        return !path.empty() && WritePrivateProfileStringW(L"Sender", key, value.c_str(), path.c_str());
    }
};

// Workers only post notifications. The window owns pending data until both
// completion messages have arrived, including when closed during startup.
struct App {
    HWND window{};
    UINT dpi = 96;
    HFONT font{}, bold{};
    Settings settings;
    NOTIFYICONDATAW icon{};
    UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    bool hidden{}, closing{}, testing{};
    std::atomic_bool stop{}, cancelScan{};
    std::jthread worker, discovery;
    std::vector<Device> found;
    std::vector<AudioAppInfo> audioApps;
    std::string scanError;
    std::mutex mutex;
    std::vector<std::string> pending;
    LiveStats latest;
    uint64_t idrTotal{}, opusTotal{};
    bool changed{};

    HWND Item(int id) const { return GetDlgItem(window, id); }
    void Text(int id, const wstring& value) { SetWindowTextW(Item(id), value.c_str()); }
    wstring Text(int id) const {
        HWND h = Item(id);
        wstring result(size_t(GetWindowTextLengthW(h)) + 1, 0);
        result.resize(GetWindowTextW(h, result.data(), int(result.size())));
        return result;
    }
    bool Checked(int id) const { return IsDlgButtonChecked(window, id) == BST_CHECKED; }
    int Selection(int id) const { return int(SendDlgItemMessageW(window, id, CB_GETCURSEL, 0, 0)); }
    void Select(int id, int index) {
        if (SendDlgItemMessageW(window, id, CB_SETCURSEL, index, 0) == CB_ERR)
            SendDlgItemMessageW(window, id, CB_SETCURSEL, 0, 0);
    }
    int Add(int id, const wstring& label) {
        return int(SendDlgItemMessageW(window, id, CB_ADDSTRING, 0, LPARAM(label.c_str())));
    }
    void Append(wstring line) {
        HWND edit = Item(Log);
        int len = GetWindowTextLengthW(edit);
        if (len > 28000) {
            int row = int(SendMessageW(edit, EM_LINEFROMCHAR, 8000, 0));
            LRESULT cut = SendMessageW(edit, EM_LINEINDEX, row + 1, 0);
            SendMessageW(edit, EM_SETSEL, 0, cut);
            SendMessageW(edit, EM_REPLACESEL, FALSE, LPARAM(L""));
            len = GetWindowTextLengthW(edit);
        }
        line += L"\r\n";
        SendMessageW(edit, EM_SETSEL, len, len);
        SendMessageW(edit, EM_REPLACESEL, FALSE, LPARAM(line.c_str()));
        SendMessageW(edit, EM_SCROLLCARET, 0, 0);
    }
    AudioMode Mode() const {
        int index = Selection(SoundMode);
        return unsigned(index) < std::size(audioModes) ? AudioMode(index) : AudioMode::Off;
    }
    bool Filtering() const {
        return Mode() == AudioMode::ExcludeApp || Mode() == AudioMode::IncludeApp;
    }
    wstring Target() const {
        // A selected row has a descriptive label. Persist only its executable
        // so it still works after relaunch. Typed names and PIDs pass through.
        const auto text = Text(SoundTarget);
        const auto index = SendDlgItemMessageW(window, SoundTarget, CB_FINDSTRINGEXACT,
                                              WPARAM(-1), LPARAM(text.c_str()));
        if (size_t(index) < audioApps.size()) return Wide(audioApps[index].exe);
        return text;
    }
    void RefreshAudioApps() {
        const auto target = Target();
        auto apps = ListAudioApps();
        SendDlgItemMessageW(window, SoundTarget, CB_RESETCONTENT, 0, 0);
        audioApps.clear();
        for (auto& app : apps) {
            wstring label = Wide(app.exe);
            if (!app.title.empty()) label += L" - " + Wide(app.title);
            if (app.hasAudioSession) label += L" (正在发声)";
            if (Add(SoundTarget, label) >= 0) audioApps.push_back(std::move(app));
        }
        Text(SoundTarget, target);
    }
    void Save() {
        bool ok = settings.Write(L"TCP", Checked(Tcp) ? L"1" : L"0");
        ok &= settings.Write(L"Host", Text(Host));
        ok &= settings.Write(L"Port", Text(Port));
        ok &= settings.Write(L"Serial", Selection(Devices) > 0 ? Text(Devices) : L"");
        ok &= settings.Write(L"Monitor", to_wstring(Selection(Screen)));
        ok &= settings.Write(L"Resolution", to_wstring(Selection(Resolution)));
        ok &= settings.Write(L"FPS", to_wstring(Selection(Fps)));
        ok &= settings.Write(L"Bitrate", Text(Rate));
        ok &= settings.Write(L"StrictHardware", Checked(StrictHardware) ? L"1" : L"0");
#ifdef TS6USB_HAVE_OPUS
        ok &= settings.Write(L"AudioMode", to_wstring(int(Mode())));
        ok &= settings.Write(L"AudioTarget", Target());
#endif
        if (!ok) Append(L"无法保存设置，请检查应用数据目录的写入权限。");
    }
    void UpdateControls() {
        bool idle = !worker.joinable() && !closing;
        bool usb = Checked(Usb);
        for (int id : {DeviceLabel, Devices, Scan, PortLabel, Port})
            ShowWindow(Item(id), usb ? SW_SHOW : SW_HIDE);
        for (int id : {HostLabel, Host}) ShowWindow(Item(id), usb ? SW_HIDE : SW_SHOW);
        for (int id : {Usb, Tcp, Devices, Port, Host, Screen, Refresh, Resolution, Fps, Rate,
                       SoundMode, StrictHardware, Test})
            EnableWindow(Item(id), idle);
#ifndef TS6USB_HAVE_OPUS
        EnableWindow(Item(SoundMode), FALSE);
#endif
        for (int id : {TargetLabel, SoundTarget, RefreshApps})
            EnableWindow(Item(id), idle && Filtering());
        EnableWindow(Item(Scan), idle && !discovery.joinable());
        EnableWindow(Item(Start), idle || (!stop && !closing));
        Text(Start, idle ? L"开始推流" : stop ? L"正在停止…" : testing ? L"停止测速" : L"停止推流");
        InvalidateRect(Item(Start), nullptr, FALSE);
    }
    void Screens(int index) {
        SendDlgItemMessageW(window, Screen, CB_RESETCONTENT, 0, 0);
        try {
            for (const auto& m : ListMonitors())
                Add(Screen, L"显示器 " + to_wstring(m.index) + L" - " + to_wstring(m.width)
                    + L"x" + to_wstring(m.height) + L" (" + Wide(m.adapter) + L")");
            Select(Screen, index);
            if (Selection(Screen) < 0) Append(L"未找到显示器，请连接后刷新。");
        } catch (const std::exception& e) { Append(Wide(e.what())); }
    }
    void Populate(const wstring& serial) {
        SendDlgItemMessageW(window, Devices, CB_RESETCONTENT, 0, 0);
        Add(Devices, L"自动选择第一台设备");
        int selected = 0;
        for (const auto& device : found) {
            wstring name = Wide(device.serial);
            int index = Add(Devices, name);
            if (name == serial) selected = index;
        }
        // Keep a pinned device even when temporarily unplugged.
        if (!selected && !serial.empty()) {
            selected = Add(Devices, serial);
            if (Item(Log)) Append(L"上次选择的设备未连接。如需使用其他设备，请在列表中选择。");
        }
        Select(Devices, selected);
    }
    void Discover() {
        if (discovery.joinable()) return;
        scanError.clear();
        found.clear();
        discovery = std::jthread([this] {
            try {
                if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
                    throw std::runtime_error("COM 初始化失败");
                struct Com { ~Com() { CoUninitialize(); } } com;
                found = ListDevices(&cancelScan);
            } catch (const std::exception& e) { scanError = e.what(); }
            PostMessageW(window, ScanDone, 0, 0);
        });
        UpdateControls();
    }
    Options ReadOptions(bool dry) const {
        Options o;
        if (Selection(Screen) < 0) throw std::invalid_argument("请先选择显示器。");
        o.monitor = unsigned(Selection(Screen));
        int preset = Selection(Resolution), fps = Selection(Fps);
        if (unsigned(preset) >= std::size(sizes) || unsigned(fps) >= std::size(rates))
            throw std::invalid_argument("请选择分辨率和帧率。");
        auto& size = sizes[preset];
        o.width = size.width;
        o.height = size.height;
        o.fps = rates[fps];
        o.kbps = Number(Text(Rate), "码率应为 1 至 65535 之间的整数。");
        o.audioMode = Mode();
        o.audioTarget = Utf8(Target());
        if (Filtering() && !ValidAudioTarget(o.audioTarget))
            throw std::invalid_argument("请输入应用程序名或进程 ID。");
        o.strictHardware = Checked(StrictHardware);
        if (dry) o.seconds = 5;
        else if (Checked(Tcp)) {
            auto target = Text(Host);
            auto pos = target.rfind(L':');
            auto host = target.substr(0, pos);
            if (host.starts_with(L'[') && host.ends_with(L']')) host = host.substr(1, host.size()-2);
            if (pos == wstring::npos || host.empty() || host.find_first_of(L" \t/[]") != wstring::npos)
                throw std::invalid_argument("请输入目标地址，例如 127.0.0.1:12345 或 [::1]:12345。");
            o.host = Utf8(host);
            o.tcpPort = Number(target.substr(pos+1), "TCP 端口应为 1 至 65535 之间的整数。");
        } else {
            o.port = Number(Text(Port), "iOS 端口应为 1 至 65535 之间的整数。");
            if (Selection(Devices) > 0) o.serial = Utf8(Text(Devices));
        }
        return o;
    }
    void Queue(const std::string* line, const LiveStats* sample) {
        std::lock_guard lock(mutex);
        bool notify = pending.empty() && !changed;
        if (line && pending.size() < 128) pending.push_back(*line);
        if (sample) {
            latest = *sample;
            if ((sample->droppedVideo || sample->droppedAudio) && pending.size() < 128)
                pending.push_back("发送队列丢弃视频 " + std::to_string(sample->droppedVideo) + " 帧，音频 "
                                  + std::to_string(sample->droppedAudio) + " 包。");
            // Keep GUI counters cumulative across reporting intervals and reconnects.
            idrTotal += sample->idr;
            opusTotal += sample->opus;
            latest.idr = idrTotal;
            latest.opus = opusTotal;
            changed = true;
        }
        if (notify) PostMessageW(window, MessagesReady, 0, 0);
    }
    void Display(const LiveStats& s) {
        const wchar_t* label = L"就绪";
        if (s.state == "testing") label = L"本地测速中";
        if (s.state == "connecting") label = L"正在连接…";
        if (s.state == "reconnecting") label = L"等待重连…";
        if (s.state == "connected") label = L"已连接";
        if (s.state == "streaming") label = s.width ? L"正在推流" : L"等待桌面画面";
        Text(State, label);
        Text(Codec, L"编码器    " + (s.encoder.empty() ? wstring(L"—") :
            s.encoder == "Waiting for desktop" ? wstring(L"等待桌面画面") : Wide(s.encoder)));
        wchar_t metrics[200]{};
        swprintf_s(metrics, L"%u × %u      %.1f FPS      %.1f kbps      IDR  %llu 帧      Opus  %llu 包",
                   unsigned(s.width), unsigned(s.height), s.fps, s.kbps, s.idr, s.opus);
        Text(Metrics, metrics);
    }
    void Drain() {
        std::vector<std::string> lines;
        LiveStats sample;
        {
            std::lock_guard lock(mutex);
            lines.swap(pending);
            if (changed) sample = std::move(latest);
            changed = false;
        }
        for (const auto& line : lines) Append(Wide(line));
        if (!stop && !sample.state.empty()) Display(sample);
    }
    void Begin(bool dry) {
        if (worker.joinable() || closing) return;
        Options o = ReadOptions(dry);
        Save();
        testing = dry;
        idrTotal = opusTotal = 0;
        stop = false;
        worker = std::jthread([this, o] {
            bool failed = false;
            try {
                RunSession(o, stop,
                    [this](const std::string& line) { Queue(&line, nullptr); },
                    [this](const LiveStats& s) { Queue(nullptr, &s); });
            } catch (const std::exception& e) {
                if (!stop) {
                    std::string error = e.what();
                    Queue(&error, nullptr);
                    failed = true;
                }
            }
            PostMessageW(window, SessionDone, failed, 0);
        });
        Display({});
        Text(State, L"正在启动…");
        Append(dry ? L"开始本地测速，持续 5 秒。" : L"开始推流。");
        UpdateControls();
    }
    void Stop() {
        if (!worker.joinable() || stop.exchange(true)) return;
        Text(State, L"正在停止…");
        UpdateControls();
    }
    void Finish(bool failed) {
        worker.join();
        Drain();
        const wchar_t* result = failed ? L"运行失败，请查看日志" :
            testing && !stop ? L"本地测速完成" : L"已停止";
        Text(State, result);
        Append(result);
        UpdateControls();
    }
    void Restore() {
        if (hidden) Shell_NotifyIconW(NIM_DELETE, &icon);
        hidden = false;
        ShowWindow(window, SW_RESTORE);
        SetForegroundWindow(window);
    }
    void ToTray() {
        if (Shell_NotifyIconW(NIM_ADD, &icon)) {
            hidden = true;
            ShowWindow(window, SW_HIDE);
        } else {
            Restore();
            Append(L"无法添加托盘图标。");
        }
    }
    void Menu() {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, ShowWindowItem, L"显示窗口");
        AppendMenuW(menu, worker.joinable() && !stop ? MF_STRING : MF_GRAYED, StopItem, L"停止推流");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ExitItem, L"退出");
        POINT point{};
        GetCursorPos(&point);
        SetForegroundWindow(window);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, window, nullptr);
        DestroyMenu(menu);
        PostMessageW(window, WM_NULL, 0, 0);
    }
    void Command(int id) {
        if (closing) return;
        switch (id) {
        case Usb: case Tcp:
            CheckRadioButton(window, Usb, Tcp, id);
            UpdateControls();
            if (id == Usb) Discover();
            break;
        case Scan: Discover(); break;
        case Refresh: Screens(Selection(Screen)); break;
        case RefreshApps: RefreshAudioApps(); break;
        case Start: if (worker.joinable()) Stop(); else Begin(false); break;
        case Test: Begin(true); break;
        case Tray: ToTray(); break;
        case Clear: Text(Log, L""); break;
        case ShowWindowItem: Restore(); break;
        case StopItem: Stop(); break;
        case ExitItem: PostMessageW(window, WM_CLOSE, 0, 0); break;
        }
    }
    int Px(int value) const { return MulDiv(value, int(dpi), 96); }
    void Fonts() {
        HFONT old = font, oldBold = bold;
        auto make = [&](int height, int weight) {
            return CreateFontW(-Px(height), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        };
        font = make(15, FW_NORMAL);
        bold = make(16, FW_SEMIBOLD);
        for (int id = Transport; id <= Log; ++id) {
            bool heading = id == Transport || id == Media || id == Status || id == History || id == Start;
            SendDlgItemMessageW(window, id, WM_SETFONT, WPARAM(heading ? bold : font), TRUE);
        }
        DeleteObject(old);
        DeleteObject(oldBold);
    }
    void DrawStart(const DRAWITEMSTRUCT& item) {
        HDC dc = item.hDC;
        int saved = SaveDC(dc);
        RECT r = item.rcItem;
        FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        COLORREF color = worker.joinable() ? RGB(177, 54, 49) : Accent;
        if (item.itemState & ODS_SELECTED) color = RGB(25, 51, 84);
        SelectObject(dc, GetStockObject(NULL_PEN));
        SelectObject(dc, GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, disabled ? GetSysColor(COLOR_GRAYTEXT) : color);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, Px(10), Px(10));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255,255,255));
        SelectObject(dc, bold);
        DrawTextW(dc, Text(Start).c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (item.itemState & ODS_FOCUS) {
            InflateRect(&r, -Px(4), -Px(4));
            DrawFocusRect(dc, &r);
        }
        RestoreDC(dc, saved);
    }
    void Layout() {
        if (!Item(Log)) return;
        RECT r{};
        GetClientRect(window, &r);
        int w = MulDiv(r.right, 96, int(dpi)), h = MulDiv(r.bottom, 96, int(dpi));
        auto place = [&](int id, int x, int y, int width, int height = 26) {
            MoveWindow(Item(id), Px(x), Px(y), Px(width), Px(height), TRUE);
        };
        place(Transport, 22, 16, 95);
        place(Usb, 122, 16, 155);
        place(Tcp, 285, 16, 120);
        place(DeviceLabel, 22, 56, 75);
        place(Devices, 101, 55, w-388, 200);
        place(Scan, w-278, 53, 95, 30);
        place(PortLabel, w-164, 56, 69);
        place(Port, w-94, 55, 72);
        place(HostLabel, 22, 56, 75);
        place(Host, 101, 55, w-123);
        place(Media, 22, 102, w-44);
        place(ScreenLabel, 22, 140, 75);
        place(Screen, 101, 139, w-227, 200);
        place(Refresh, w-117, 137, 95, 30);
        place(SizeLabel, 22, 179, 75);
        place(Resolution, 101, 178, w-481, 180);
        place(FpsLabel, w-360, 179, 43);
        place(Fps, w-313, 178, 78, 180);
        place(RateLabel, w-213, 179, 105);
        place(Rate, w-105, 178, 83);
        place(ModeLabel, 22, 216, 75);
        place(SoundMode, 101, 215, w-393, 180);
        place(StrictHardware, w-276, 215, 254);
        place(TargetLabel, 22, 253, 75);
        place(SoundTarget, 101, 252, w-227, 250);
        place(RefreshApps, w-117, 250, 95, 30);
        place(Start, 22, 292, 150, 38);
        place(Test, 182, 292, 150, 38);
        place(Tray, w-172, 292, 150, 38);
        place(Status, 22, 346, 92);
        place(State, 122, 346, w-144);
        place(Codec, 22, 374, w-44);
        place(Metrics, 22, 401, w-44);
        place(History, 22, 437, 130);
        place(Clear, w-117, 434, 95, 30);
        place(Log, 22, 473, w-44, h-493);
    }
    void Init() {
        dpi = GetDpiForWindow(window);
        icon.cbSize = sizeof icon;
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        icon.uCallbackMessage = TrayEvent;
        icon.hIcon = HICON(GetClassLongPtrW(window, GCLP_HICON));
        wcscpy_s(icon.szTip, Title);
        auto add = [&](int id, const wchar_t* label, const wchar_t* type = L"STATIC",
                       DWORD style = SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX, DWORD ex = 0) {
            HWND h = CreateWindowExW(ex, type, label, WS_CHILD | WS_VISIBLE | style,
                0, 0, 0, 0, window, HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
            if (!h) throw std::runtime_error("无法创建窗口控件。");
        };
        auto combo = [&](int id) {
            add(id, L"", L"COMBOBOX", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST);
        };
        auto button = [&](int id, const wchar_t* caption, DWORD style = BS_PUSHBUTTON) {
            add(id, caption, L"BUTTON", WS_TABSTOP | style);
        };
        auto edit = [&](int id, const wchar_t* key, const wchar_t* fallback) {
            add(id, settings.Read(key, fallback).c_str(), L"EDIT",
                WS_TABSTOP | ES_AUTOHSCROLL | WS_GROUP | (id == Host ? 0 : ES_NUMBER), WS_EX_CLIENTEDGE);
            SendDlgItemMessageW(window, id, EM_SETLIMITTEXT, id == Host ? 300 : 5, 0);
        };
        add(Transport, L"传输方式");
        button(Usb, L"USB (usbmuxd)", BS_AUTORADIOBUTTON | WS_GROUP);
        button(Tcp, L"直连 TCP", BS_AUTORADIOBUTTON);
        CheckRadioButton(window, Usb, Tcp, settings.Index(L"TCP", 2) ? Tcp : Usb);
        add(DeviceLabel, L"iOS 设备");
        combo(Devices);
        Populate(settings.Read(L"Serial"));
        button(Scan, L"刷新设备");
        add(PortLabel, L"iOS 端口");
        edit(Port, L"Port", L"12345");
        add(HostLabel, L"目标地址");
        edit(Host, L"Host", L"127.0.0.1:12345");
        add(Media, L"画面与音频设置");
        add(ScreenLabel, L"显示器");
        combo(Screen);
        button(Refresh, L"刷新");
        add(SizeLabel, L"分辨率");
        combo(Resolution);
        for (auto& size : sizes) Add(Resolution, size.text);
        Select(Resolution, settings.Index(L"Resolution", int(std::size(sizes))));
        add(FpsLabel, L"帧率");
        combo(Fps);
        for (auto rate : rates) Add(Fps, to_wstring(rate));
        Select(Fps, settings.Index(L"FPS", int(std::size(rates))));
        add(RateLabel, L"码率 (kbps)");
        edit(Rate, L"Bitrate", L"6000");
        add(ModeLabel, L"音频模式");
        combo(SoundMode);
        for (auto label : audioModes) Add(SoundMode, label);
#ifdef TS6USB_HAVE_OPUS
        const bool legacyOff = settings.Read(L"AudioMode").empty() && settings.Read(L"Audio") == L"0";
        Select(SoundMode, legacyOff ? int(AudioMode::Off) : settings.Index(L"AudioMode", int(std::size(audioModes))));
#else
        Select(SoundMode, int(AudioMode::Off));
#endif
        button(StrictHardware, L"严格硬编模式 (禁止回退软编)", BS_AUTOCHECKBOX);
        CheckDlgButton(window, StrictHardware, settings.Read(L"StrictHardware", L"1") == L"1"
                       ? BST_CHECKED : BST_UNCHECKED);
        add(TargetLabel, L"目标应用");
        add(SoundTarget, L"", L"COMBOBOX", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL);
        button(RefreshApps, L"刷新应用");
        button(Start, L"开始推流", BS_OWNERDRAW);
        button(Test, L"本地测速 (5秒)");
        button(Tray, L"最小化到托盘");
        add(Status, L"实时状态");
        add(State, L"");
        add(Codec, L"");
        add(Metrics, L"");
        add(History, L"运行日志");
        button(Clear, L"清空日志");
        add(Log, L"", L"EDIT", WS_VSCROLL | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            WS_EX_CLIENTEDGE);
        Fonts();
        Layout();
#ifdef TS6USB_HAVE_OPUS
        Text(SoundTarget, settings.Read(L"AudioTarget", Wide(Options{}.audioTarget).c_str()));
        RefreshAudioApps();
#else
        Text(SoundTarget, L"当前版本未启用 Opus，无法录制音频");
#endif
        Display({});
        Screens(settings.Index(L"Monitor", 65536));
        UpdateControls();
        if (Checked(Usb)) Discover();
    }
    void CloseIfReady() {
        if (closing && !discovery.joinable() && !worker.joinable()) DestroyWindow(window);
    }
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == taskbarCreated && hidden) { ToTray(); return 0; }
        switch (msg) {
        case WM_CREATE:
            Init();
            return 0;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && Item(Log)) {
                const auto text = Text(SoundTarget);
                Layout();
                if (Text(SoundTarget) != text) Text(SoundTarget, text);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            RECT bounds{0, 0, Px(650), Px(555)};
            AdjustWindowRectExForDpi(&bounds, DWORD(GetWindowLongW(window, GWL_STYLE)), FALSE, 0, dpi);
            reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize =
                {bounds.right-bounds.left, bounds.bottom-bounds.top};
            return 0;
        }
        case WM_DPICHANGED: {
            const auto text = Text(SoundTarget);
            dpi = HIWORD(wp);
            Fonts();
            auto& r = *reinterpret_cast<RECT*>(lp);
            SetWindowPos(window, nullptr, r.left, r.top, r.right-r.left, r.bottom-r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            Layout();
            Text(SoundTarget, text);
            return 0;
        }
        case WM_DRAWITEM:
            if (wp != Start) break;
            DrawStart(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORSTATIC: {
            HDC dc = HDC(wp);
            int id = GetDlgCtrlID(HWND(lp));
            SetTextColor(dc, id == Transport || id == Media || id == Status || id == History ||
                id == State ? Accent : GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            return LRESULT(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED) Command(LOWORD(wp));
            if (LOWORD(wp) == SoundMode && HIWORD(wp) == CBN_SELCHANGE) UpdateControls();
            return 0;
        case TrayEvent:
            if (lp == WM_LBUTTONDBLCLK) Restore();
            if (lp == WM_RBUTTONUP) Menu();
            return 0;
        case MessagesReady:
            Drain();
            return 0;
        case ScanDone:
            if (!discovery.joinable()) return 0;
            discovery.join();
            if (!closing) {
                Populate(Selection(Devices) > 0 ? Text(Devices) : L"");
                if (!scanError.empty()) Append(L"USB 设备枚举失败  ·  " + Wide(scanError));
                else Append(L"已发现 " + to_wstring(found.size()) + L" 台 USB 设备。");
                UpdateControls();
            }
            CloseIfReady();
            return 0;
        case SessionDone:
            if (worker.joinable()) Finish(wp != 0);
            CloseIfReady();
            return 0;
        case WM_CLOSE:
            if (!closing) {
                closing = true;
                cancelScan = true;
                Stop();
                Save();
                EnableWindow(window, FALSE);
                CloseIfReady();
            }
            return 0;
        case WM_DESTROY:
            if (hidden) Shell_NotifyIconW(NIM_DELETE, &icon);
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, msg, wp, lp);
    }
    ~App() {
        stop = cancelScan = true;
        if (discovery.joinable()) discovery.join();
        if (worker.joinable()) worker.join();
        DeleteObject(font);
        DeleteObject(bold);
    }
};

LRESULT CALLBACK WindowProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto app = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->window = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, LONG_PTR(app));
    }
    if (!app) return DefWindowProcW(h, msg, wp, lp);
    try { return app->Handle(msg, wp, lp); }
    catch (const std::exception& e) {
        MessageBoxW(h, Wide(e.what()).c_str(), Title, MB_OK | MB_ICONWARNING);
        return msg == WM_CREATE ? -1 : 0;
    }
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    struct Com { ~Com() { CoUninitialize(); } } com;
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    SHSTOCKICONINFO computer{};
    computer.cbSize = sizeof computer;
    wc.hIcon = SUCCEEDED(SHGetStockIconInfo(SIID_DESKTOPPC, SHGSI_ICON, &computer))
        ? computer.hIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"TS6USBSender";
    if (!RegisterClassW(&wc)) return 1;
    App app;
    app.dpi = GetDpiForSystem();
    RECT bounds{0, 0, app.Px(700), app.Px(635)};
    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&bounds, style, FALSE, 0, app.dpi);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = bounds.right - bounds.left;
    int height = std::min(bounds.bottom - bounds.top, work.bottom - work.top);
    HWND window = CreateWindowExW(0, wc.lpszClassName, Title, style,
        (work.left + work.right - width)/2, (work.top + work.bottom - height)/2,
        width, height, nullptr, nullptr, instance, &app);
    if (!window) return 1;
    ShowWindow(window, show);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(window, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    UnregisterClassW(wc.lpszClassName, instance);
    if (computer.hIcon) DestroyIcon(computer.hIcon);
    return int(msg.wParam);
}
