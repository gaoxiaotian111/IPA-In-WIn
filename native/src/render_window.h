#pragma once
#include <windows.h>
#include <thread>
#include <stdexcept>

namespace ipa {
struct Process;
inline constexpr UINT drawable_size_message = WM_APP + 1;
class RenderWindow {
public:
    explicit RenderWindow(Process&);
    ~RenderWindow();
    HWND handle() const { return handle_; }
    HWND fit_drawable(UINT width, UINT height) {
        if (!width || !height || !SendMessageW(handle_, drawable_size_message, width, height))
            throw std::runtime_error("cannot fit the submitted drawable to its host window");
        return handle_;
    }
private:
    std::thread thread_;
    DWORD thread_id_ = 0;
    HWND handle_ = nullptr;
};
}
