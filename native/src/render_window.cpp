#include "render_window.h"
#include "guest_process.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <stdexcept>
#include <dwmapi.h>
#include <string>
#include <utility>
#pragma comment(lib, "dwmapi.lib")

namespace ipa {
// One Mach wakeup per pending batch. CFRunLoop drains the host queue on the
// guest main thread; input delivery has no polling or per-frame dependencies.
bool Kernel::subscribe_pointer(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    pointer_port_ = e->port;
    pointer_events_.clear();
    return true;
}

void Kernel::post_pointer(const IPAPointerEvent& event) {
    std::lock_guard lock(mutex_);
    auto port = pointer_port_.lock();
    if (!port || !port->active || port->receiver != this || process_.exiting) return;
    const bool wake = pointer_events_.empty();
    // UIKit can coalesce HID samples and expose their history to gesture
    // consumers. Preserve short bursts (including reversals) even when the
    // guest main loop is busy. Keep the latest position on sustained overload
    // without ever replacing a contact boundary.
    constexpr size_t move_backlog_limit = 256;
    if (pointer_events_.size() >= move_backlog_limit &&
        event.phase == IPAPointerMove && pointer_events_.back().phase == IPAPointerMove)
        pointer_events_.back() = event;
    else pointer_events_.push_back(event);
    if (!wake) return;
    // Header-only private bridge message. copy_message supplies the receiver
    // port name and trailer, as for a host calendar notification.
    const uint32_t header[]{17u << 8, 24, 0, 0, 0, 1};
    MachMessage msg;
    msg.bytes.resize(sizeof(header));
    std::memcpy(msg.bytes.data(), header, sizeof(header));
    queue_message(*port, std::move(msg));
    if (!notify_event_queues()) process_.record_fault(Fault{"pointer notification could not schedule receiver"});
}

bool Kernel::next_pointer(IPAPointerEvent& event) {
    std::lock_guard lock(mutex_);
    if (pointer_events_.empty()) return false;
    event = pointer_events_.front();
    pointer_events_.pop_front();
    return true;
}

namespace {
struct WindowState {
    Process& process;
    std::wstring title;
    bool active = false;
    HWND picture = nullptr;
    RECT viewport{};
    double drawable_aspect = 0;
    bool dragging = false;
    double x = 0, y = 0;
    COLORREF back = 0, ink = 0; // of the title bar
    HICON icon = nullptr;
    LRESULT hover = HTNOWHERE, pressed = HTNOWHERE; // a button of the title bar
    double aspect() const {
        return double(process.opts.display.width_points) / process.opts.display.height_points;
    }
    void send(uint32_t phase) {
        process.kernel.post_pointer({x, y, Cpu::counter_ticks(), phase, 0});
    }
};

std::wstring game_title(const Process& process) {
    std::string title = process.display_name.empty() ? process.bundle_identifier : process.display_name;
    if (title.empty()) title = "iOS";
    const int length = MultiByteToWideChar(CP_UTF8, 0, title.data(), int(title.size()), nullptr, 0);
    std::wstring wide(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, title.data(), int(title.size()), wide.data(), length);
    return wide;
}

COLORREF blend(COLORREF from, COLORREF to, double amount) {
    const auto part = [&](int a, int b) { return int(std::lround(a + (b - a) * amount)); };
    return RGB(part(GetRValue(from), GetRValue(to)), part(GetGValue(from), GetGValue(to)),
               part(GetBValue(from), GetBValue(to)));
}

void choose_colors(WindowState& state) {
    if (state.process.opts.window_tint) {
        const uint32_t rgb = *state.process.opts.window_tint;
        state.back = RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255);
    } else {
        DWORD light = 1, size = sizeof light;
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
        state.back = light ? RGB(243, 245, 248) : RGB(22, 25, 30);
    }
    const double luminance = .299 * GetRValue(state.back) + .587 * GetGValue(state.back) + .114 * GetBValue(state.back);
    state.ink = luminance > 140 ? RGB(22, 26, 33) : RGB(242, 245, 249);
}

// --- The title bar ------------------------------------------------------------
// It is the upper part of the client area of the window. Windows keeps the
// shadow, the resize borders, Snap, the system menu and the drag tracking.
LONG bar_height(HWND window) { return MulDiv(38, GetDpiForWindow(window), 96); }

LONG button_width(HWND window, LONG width) { return std::min<LONG>(MulDiv(46, GetDpiForWindow(window), 96), width / 3); }

LONG sizing_border(HWND window) {
    const UINT dpi = GetDpiForWindow(window);
    return GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

void paint_bar(HWND window, HDC target, const WindowState& state) {
    RECT client{};
    GetClientRect(window, &client);
    const UINT dpi = GetDpiForWindow(window);
    const auto scaled = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const LONG width = client.right, height = std::min(bar_height(window), client.bottom);
    if (width <= 0 || height <= 0) return;
    const HDC dc = CreateCompatibleDC(target);
    const HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
    const auto old_bitmap = SelectObject(dc, bitmap);
    const auto fill = [dc](RECT rect, COLORREF color) {
        SetDCBrushColor(dc, color);
        FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    };
    const auto font = [](const wchar_t* face, int pixels, int weight) {
        return CreateFontW(-pixels, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    };
    fill({0, 0, width, height}, state.back);
    SetBkMode(dc, TRANSPARENT);
    const LONG button = button_width(window, width);

    const HFONT symbols = font(L"Segoe MDL2 Assets", scaled(10), FW_NORMAL);
    const auto old_font = SelectObject(dc, symbols);
    const struct { LRESULT hit; wchar_t symbol; } buttons[] = {
        {HTMINBUTTON, L'\xE921'}, {HTMAXBUTTON, IsZoomed(window) ? L'\xE923' : L'\xE922'}, {HTCLOSE, L'\xE8BB'}};
    for (int i = 0; i < 3; ++i) {
        RECT area{width - (3 - i) * button, 0, width - (2 - i) * button, height};
        const bool over = state.hover == buttons[i].hit, close = buttons[i].hit == HTCLOSE;
        if (over)
            fill(area, close ? RGB(224, 54, 48)
                             : blend(state.back, state.ink, state.pressed == buttons[i].hit ? .18 : .1));
        SetTextColor(dc, over && close ? RGB(255, 255, 255) : state.active || over ? state.ink : blend(state.back, state.ink, .6));
        DrawTextW(dc, &buttons[i].symbol, 1, &area, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    // The title stays in the middle of the window, so both ends keep the width of the buttons free.
    const HFONT words = font(L"Microsoft YaHei UI", scaled(13), FW_NORMAL);
    SelectObject(dc, words);
    SIZE size{};
    GetTextExtentPoint32W(dc, state.title.c_str(), int(state.title.size()), &size);
    const LONG picture = state.icon ? scaled(18) : 0, gap = picture ? scaled(8) : 0;
    const LONG room = width - 2 * (3 * button + scaled(10)) - picture - gap;
    if (room > scaled(24)) {
        const LONG text = std::min<LONG>(size.cx + 1, room);
        LONG x = (width - text - picture - gap) / 2;
        if (state.icon) {
            DrawIconEx(dc, x, (height - picture) / 2, state.icon, picture, picture, 0, nullptr, DI_NORMAL);
            x += picture + gap;
        }
        RECT area{x, 0, x + text, height};
        SetTextColor(dc, state.active ? state.ink : blend(state.back, state.ink, .62));
        DrawTextW(dc, state.title.c_str(), int(state.title.size()), &area,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    BitBlt(target, 0, 0, width, height, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old_font);
    SelectObject(dc, old_bitmap);
    DeleteObject(words);
    DeleteObject(symbols);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

void repaint_bar(HWND window) {
    RECT bar{};
    GetClientRect(window, &bar);
    bar.bottom = std::min(bar.bottom, bar_height(window));
    InvalidateRect(window, &bar, FALSE);
}

LRESULT hit_bar(HWND window, LPARAM where) {
    POINT at{int16_t(LOWORD(where)), int16_t(HIWORD(where))};
    RECT client{};
    ScreenToClient(window, &at);
    GetClientRect(window, &client);
    if (at.y < 0 || at.y >= bar_height(window)) return HTCLIENT;
    const LONG button = button_width(window, client.right), from_right = client.right - at.x;
    if (from_right <= 3 * button)
        return from_right <= button ? HTCLOSE : from_right <= 2 * button ? HTMAXBUTTON : HTMINBUTTON;
    const LONG edge = sizing_border(window);
    if (!IsZoomed(window) && at.y < edge) return at.x < edge ? HTTOPLEFT : HTTOP;
    return HTCAPTION;
}

bool is_button(LRESULT hit) { return hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE; }

// Returns false for messages that the rest of the window handles.
bool handle_frame(HWND window, WindowState& state, UINT message, WPARAM wparam, LPARAM lparam, LRESULT& result) {
    result = 0;
    switch (message) {
    case WM_CREATE: {
        // One row of the frame belongs to the client area: it draws the upper border line.
        const MARGINS line{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(window, &line);
        const BOOL dark = GetRValue(state.ink) > 128;
        DwmSetWindowAttribute(window, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
        return false;
    }
    case WM_NCCALCSIZE: {
        auto& area = *reinterpret_cast<RECT*>(lparam); // also the first member of NCCALCSIZE_PARAMS
        const LONG top = area.top;
        DefWindowProcW(window, message, wparam, lparam);
        // Windows puts the borders of a maximized window outside the screen.
        area.top = top + (IsZoomed(window) ? sizing_border(window) : 0);
        return true;
    }
    case WM_NCHITTEST:
        result = DefWindowProcW(window, message, wparam, lparam);
        if (result == HTCLIENT) result = hit_bar(window, lparam);
        return true;
    case WM_NCACTIVATE:
        state.active = wparam != 0;
        repaint_bar(window);
        result = DefWindowProcW(window, message, wparam, -1); // the borders are drawn by DWM
        return true;
    case WM_SETTEXT:
        result = DefWindowProcW(window, message, wparam, lparam);
        if (result) state.title = lparam ? reinterpret_cast<const wchar_t*>(lparam) : L"";
        repaint_bar(window);
        return true;
    case WM_ERASEBKGND: {
        RECT rest{};
        GetClientRect(window, &rest);
        rest.top = std::min(rest.bottom, bar_height(window));
        FillRect(reinterpret_cast<HDC>(wparam), &rest, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        result = 1;
        return true;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        paint_bar(window, BeginPaint(window, &paint), state);
        EndPaint(window, &paint);
        return true;
    }
    case WM_PRINTCLIENT:
        paint_bar(window, reinterpret_cast<HDC>(wparam), state);
        return true;
    case WM_NCMOUSEMOVE: {
        const LRESULT over = is_button(LRESULT(wparam)) ? LRESULT(wparam) : HTNOWHERE;
        if (over != state.hover) {
            state.hover = over;
            repaint_bar(window);
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE | TME_NONCLIENT, window, 0};
            TrackMouseEvent(&track);
        }
        return over != HTNOWHERE;
    }
    case WM_NCMOUSELEAVE:
        state.hover = state.pressed = HTNOWHERE;
        repaint_bar(window);
        return false;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        // DefWindowProc would draw the buttons of the classic frame while it tracks them.
        if (!is_button(LRESULT(wparam))) return false;
        state.hover = state.pressed = LRESULT(wparam);
        repaint_bar(window);
        return true;
    case WM_NCLBUTTONUP: {
        const LRESULT pressed = std::exchange(state.pressed, HTNOWHERE);
        if (!is_button(LRESULT(wparam))) return false;
        if (pressed == LRESULT(wparam))
            PostMessageW(window, WM_SYSCOMMAND, pressed == HTCLOSE ? SC_CLOSE : pressed == HTMINBUTTON ? SC_MINIMIZE
                                                : IsZoomed(window) ? SC_RESTORE : SC_MAXIMIZE, lparam);
        repaint_bar(window);
        return true;
    }
    }
    return false;
}

void load_icons(HWND window, WindowState& state) {
    const auto& file = state.process.opts.window_icon;
    if (file.empty()) return;
    const UINT dpi = GetDpiForWindow(window);
    const auto load = [&](int size) {
        return static_cast<HICON>(LoadImageW(nullptr, file.c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE));
    };
    // A missing picture must not keep an application from opening.
    state.icon = load(MulDiv(18, dpi, 96));
    if (const HICON title = load(GetSystemMetricsForDpi(SM_CXSMICON, dpi)))
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(title));
    if (const HICON taskbar = load(MulDiv(32, dpi, 96) * 2))
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(taskbar));
}

void fit_picture(HWND window, WindowState& state) {
    RECT client{};
    if (!GetClientRect(window, &client)) return;
    const LONG bar = bar_height(window);
    client.bottom -= bar;
    if (client.right <= 0 || client.bottom <= 0) return;
    const double aspect = state.aspect();
    const LONG screen_width = std::clamp<LONG>(std::lround(client.bottom * aspect), 1, client.right);
    const LONG screen_height = std::clamp<LONG>(std::lround(client.right / aspect), 1, client.bottom);
    // Respect both the emulated screen and the actual submitted frame.
    // DXGI stretches into this child HWND, so its ratio must match the drawable.
    const double source = state.drawable_aspect ? state.drawable_aspect : aspect;
    const LONG width = std::clamp<LONG>(std::lround(screen_height * source), 1, screen_width);
    const LONG height = std::clamp<LONG>(std::lround(screen_width / source), 1, screen_height);
    const LONG x = (client.right - width) / 2, y = bar + (client.bottom - height) / 2;
    state.viewport = {x, y, x + width, y + height};
    SetWindowPos(state.picture, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
}

bool size_to_aspect(HWND window, const WindowState& state, WPARAM edge, RECT& proposed) {
    RECT outer{}, client{};
    if (!GetWindowRect(window, &outer) || !GetClientRect(window, &client)) return false;
    const LONG border_width = outer.right - outer.left - client.right;
    const LONG border_height = outer.bottom - outer.top - client.bottom + bar_height(window); // and the title bar
    const double aspect = state.aspect();
    const double wanted_width = proposed.right - proposed.left - border_width;
    const double wanted_height = proposed.bottom - proposed.top - border_height;
    const bool left = edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT;
    const bool top = edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT;
    double height = wanted_height;
    if (edge == WMSZ_LEFT || edge == WMSZ_RIGHT) height = wanted_width / aspect;
    else if (edge != WMSZ_TOP && edge != WMSZ_BOTTOM) {
        // Keep the opposite corner fixed and snap the dragged corner to the
        // closest point on the aspect-ratio diagonal.
        height = (aspect * wanted_width + wanted_height) / (aspect * aspect + 1);
    }
    const UINT dpi = GetDpiForWindow(window);
    const LONG min_width = GetSystemMetricsForDpi(SM_CXMINTRACK, dpi) - border_width;
    const LONG min_height = GetSystemMetricsForDpi(SM_CYMINTRACK, dpi) - border_height;
    height = std::max({height, 1.0, double(min_height), double(min_width) / aspect});
    const LONG w = std::max(1L, std::lround(height * aspect)) + border_width;
    const LONG h = std::lround(height) + border_height;
    if (left) proposed.left = proposed.right - w;
    else proposed.right = proposed.left + w;
    if (top) proposed.top = proposed.bottom - h;
    else proposed.bottom = proposed.top + h;
    return true;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    } else if (state && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        LRESULT result = 0;
        if (handle_frame(window, *state, message, wparam, lparam, result)) return result;
    }
    if (state && window == state->picture && message == drawable_size_message) {
        state->drawable_aspect = double(wparam) / double(lparam);
        fit_picture(GetParent(window), *state);
        return 1;
    }
    if (state && state->picture && window != state->picture && message == WM_SIZING) {
        return size_to_aspect(window, *state, wparam, *reinterpret_cast<RECT*>(lparam));
    } else if (state && state->picture && window != state->picture && message == WM_SIZE && wparam != SIZE_MINIMIZED) {
        fit_picture(window, *state);
        repaint_bar(window);
    } else if (state && (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_MOUSEMOVE)) {
        if (message != WM_LBUTTONDOWN && !state->dragging) return 0;
        RECT rect = state->viewport;
        if (window == state->picture && !GetClientRect(window, &rect)) return 0;
        if (rect.right <= rect.left || rect.bottom <= rect.top) return 0;
        const LONG x = int16_t(LOWORD(lparam)), y = int16_t(HIWORD(lparam));
        if (message == WM_LBUTTONDOWN) {
            if (state->dragging || x < rect.left || x >= rect.right || y < rect.top || y >= rect.bottom) return 0;
        }
        state->x = double(x - rect.left) / (rect.right - rect.left);
        state->y = double(y - rect.top) / (rect.bottom - rect.top);
        if (message == WM_LBUTTONDOWN) {
            state->dragging = true;
            SetCapture(window);
            state->send(IPAPointerDown);
        } else if (message == WM_LBUTTONUP) {
            state->dragging = false;
            state->send(IPAPointerUp);
            if (GetCapture() == window) ReleaseCapture();
        } else state->send(IPAPointerMove);
        return 0;
    } else if (state && (message == WM_CAPTURECHANGED || message == WM_CANCELMODE) && state->dragging) {
        state->dragging = false;
        state->send(IPAPointerCancel);
        if (message == WM_CANCELMODE && GetCapture() == window) ReleaseCapture();
        return 0;
    } else if (message == WM_CLOSE && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        if (state) state->process.request_exit(0);
        // The render thread may still be creating or presenting a swap chain.
        // Keep its HWND valid until the process tears down RenderWindow.
        ShowWindow(window, SW_HIDE);
        return 0;
    } else if (message == WM_DESTROY && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

RenderWindow::RenderWindow(Process& process) {
    std::promise<HWND> started;
    auto ready = started.get_future();
    thread_ = std::thread([this, &process, started=std::move(started)]() mutable {
        thread_id_ = GetCurrentThreadId();
        constexpr wchar_t class_name[] = L"IPAWorkbench.NativeFrame";
        WNDCLASSW cls{};
        cls.lpfnWndProc = window_proc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = class_name;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { started.set_value(nullptr); return; }
        const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        const double width = process.opts.display.width_points, height = process.opts.display.height_points;
        RECT frame{};
        if (!AdjustWindowRect(&frame, style, FALSE)) { started.set_value(nullptr); return; }
        WindowState state{process, game_title(process)};
        choose_colors(state);
        auto window = CreateWindowExW(0, class_name, state.title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                                      0, 0, nullptr, nullptr, cls.hInstance, &state);
        if (!window) { started.set_value(nullptr); return; }
        // DXGI scales into this child only. Maximize, Snap and programmatic
        // sizing may give the parent a differently shaped client area.
        state.picture = CreateWindowExW(0, class_name, nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 0, 0,
                                       window, nullptr, cls.hInstance, &state);
        if (!state.picture) { DestroyWindow(window); started.set_value(nullptr); return; }
        load_icons(window, state);
        const LONG border_width = frame.right - frame.left, border_height = frame.bottom + bar_height(window);
        POINT pointer{};
        GetCursorPos(&pointer);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromPoint(pointer, MONITOR_DEFAULTTOPRIMARY), &monitor);
        const RECT& desk = monitor.rcWork;
        double scale = process.opts.window_scale;
        if (!process.opts.hide_window) // the whole window has to fit on the screen
            scale = std::min({scale, (desk.right - desk.left - border_width) / width,
                              (desk.bottom - desk.top - border_height) / height});
        const LONG outer_width = std::lround(width * scale) + border_width;
        const LONG outer_height = std::lround(height * scale) + border_height;
        SetWindowPos(window, nullptr, (desk.left + desk.right - outer_width) / 2,
                     std::max(desk.top, (desk.top + desk.bottom - outer_height) / 2), outer_width, outer_height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        fit_picture(window, state);
        if (!process.opts.hide_window) ShowWindow(window, SW_SHOWNOACTIVATE);
        started.set_value(state.picture);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (IsWindow(window)) DestroyWindow(window);
    });
    handle_ = ready.get();
    if (!handle_) {
        thread_.join();
        throw std::runtime_error("cannot create ipa-runner Win32 window");
    }
}
RenderWindow::~RenderWindow() {
    if (thread_.joinable()) {
        PostThreadMessageW(thread_id_, WM_QUIT, 0, 0);
        thread_.join();
    }
}
}
