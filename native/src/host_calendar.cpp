#include "guest_process.h"

#include <cstring>
#ifdef _WIN32
#include <windows.h>
#include <functional>
#include <future>
#endif

namespace ipa {
#ifdef _WIN32
// Windows broadcasts WM_TIMECHANGE to top-level windows. A message-only
// window would miss it. This listener never shows or activates its window.
class HostCalendarListener {
public:
    explicit HostCalendarListener(std::function<void(bool)> changed) : changed_(std::move(changed)) {
        std::promise<HWND> started;
        auto ready = started.get_future();
        thread_ = std::thread([this, started = std::move(started)]() mutable {
            constexpr wchar_t class_name[] = L"IPAWorkbench.HostCalendar";
            WNDCLASSW type{};
            type.lpfnWndProc = procedure;
            type.hInstance = GetModuleHandleW(nullptr);
            type.lpszClassName = class_name;
            if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                started.set_value(nullptr);
                return;
            }
            HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, class_name, L"",
                                          WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, type.hInstance, nullptr);
            if (window) SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            started.set_value(window);
            if (!window) return;
            MSG message;
            while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            DestroyWindow(window);
        });
        window_ = ready.get();
    }
    bool available() const { return window_ != nullptr; }
    ~HostCalendarListener() {
        if (window_) PostThreadMessageW(GetWindowThreadProcessId(window_, nullptr), WM_QUIT, 0, 0);
        thread_.join();
    }
private:
    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM value, LPARAM detail) {
        auto* self = reinterpret_cast<HostCalendarListener*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self && message == WM_TIMECHANGE) self->changed_(true);
        if (self && message == WM_POWERBROADCAST && value == PBT_APMRESUMEAUTOMATIC) {
            self->changed_(false);
            return TRUE;
        }
        return DefWindowProcW(window, message, value, detail);
    }
    std::function<void(bool)> changed_;
    HWND window_ = nullptr;
    std::thread thread_;
};
#endif

void Kernel::retire_calendar_ports() {
    std::lock_guard lock(mutex_);
    domain_->continuous_timer_owners.erase(this);
    for (auto& requests : domain_->calendar_requests)
        requests.remove_if([this](const auto& port) { return port->receiver == this; });
}

bool Kernel::ensure_calendar_listener() {
#ifdef _WIN32
    if (!domain_->calendar_listener) {
        auto listener = std::make_shared<HostCalendarListener>([domain = domain_.get()](bool clock_set) {
            send_calendar_notifications(*domain, clock_set);
        });
        if (!listener->available()) return false;
        domain_->calendar_listener = std::move(listener);
    }
    return true;
#else
    return false;
#endif
}

bool Kernel::register_calendar_notification(Cpu& cpu, const std::shared_ptr<Port>& port, unsigned type) {
    // xnu-10002.81.5 osfmk/kern/host_notify.c::host_request_notification.
    if (!ensure_calendar_listener()) {
        cpu.fault("host_request_notification: host calendar events unavailable", cpu.pc()-4, 0);
        return false;
    }
    domain_->calendar_requests[type].push_back(port);
    port->immovable_receive = true;
    return true;
}

void Kernel::send_calendar_notifications(IpcDomain& domain, bool clock_set) {
    // clock.c::clock_set_calendar_microtime sends CHANGE then SET. Wake
    // resynchronizes the calendar and sends CHANGE. host_notify_all removes
    // each reservation and sends a header-only 950/951 message to that port.
    std::lock_guard lock(domain.mutex);
    // QPC includes time spent suspended, but a relative Win32 condition
    // variable wait can exclude sleep. Re-evaluate continuous deadlines on wake.
    if (!clock_set)
        for (auto* kernel : domain.continuous_timer_owners) kernel->timer_cv_.notify_one();
    for (unsigned type = 0; type <= unsigned(clock_set); ++type) {
        auto& requests = domain.calendar_requests[type];
        for (const auto& port : requests) {
            uint32_t header[] = {18u << 8, 24, 0, 0, 0, 950 + type};
            MachMessage message;
            message.bytes.resize(sizeof(header));
            std::memcpy(message.bytes.data(), header, sizeof(header));
            queue_message(*port, std::move(message));
            if (auto* owner = port->receiver; owner && !owner->process_.exiting && !owner->notify_event_queues())
                owner->process_.record_fault(Fault{"host calendar notification could not schedule receiver"});
        }
        requests.clear();
    }
    domain.changed.notify_all();
}
} // namespace ipa
