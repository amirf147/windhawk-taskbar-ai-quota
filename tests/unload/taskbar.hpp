// A stand-in for Explorer's primary or secondary taskbar: a window on a thread of its own, with a XAML tree
// that has the parts the mod looks for, reached through the fake taskbar.dll symbols of mod.cpp.
#pragma once

#include <windows.h>
#include <unknwn.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Media.h>

#include <functional>
#include <stdexcept>
#include <string>

#include "api.hpp"

namespace xaml = winrt::Windows::UI::Xaml;

struct IXamlSourceNative : ::IUnknown {
    virtual HRESULT STDMETHODCALLTYPE AttachToWindow(HWND parent) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_WindowHandle(HWND* window) = 0;
};
__CRT_UUID_DECL(IXamlSourceNative, 0x3cbcf1bf, 0x2f76, 0x4e9c, 0x96, 0xab, 0xe8, 0x4b, 0x37, 0x97, 0x25, 0x54)

class Taskbar {
public:
    explicit Taskbar(PCWSTR windowClass = L"Shell_TrayWnd") : windowClass_(windowClass) {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ready_ = ready;
        thread_ = CreateThread(nullptr, 0, [](LPVOID self) WINAPI -> DWORD { return static_cast<Taskbar*>(self)->Main(); }, this, 0, nullptr);
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
        if (!window_) throw std::runtime_error("No stand-in taskbar: " + error_);
    }

    HWND Window() const { return window_; }

    // Don't let the first real XAML layout look like a taskbar resize in a display-change scenario.
    bool LaidOut() const {
        bool ready = false;
        Do([&] {
            root_.UpdateLayout();
            ready = frame_.ActualWidth() > 0 && frame_.ActualHeight() > 0;
        });
        return ready;
    }

    // Runs `work` on the taskbar's thread, once that is done with what it is doing.
    void Do(const std::function<void()>& work) const { SendMessageW(window_, kDo, 0, reinterpret_cast<LPARAM>(&work)); }

    // Calls `work` there every `ms`; without it, no more.
    void Every(UINT ms, std::function<void()> work = {}) {
        Do([&] {
            tick_ = std::move(work);
            tick_ ? (void)SetTimer(window_, 1, ms, nullptr) : (void)KillTimer(window_, 1);
        });
    }

    // What a taskbar goes through all day: a new thickness, a display change, a theme and a format change.
    void Use() const {
        for (int i = 0; i < 6; i++) {
            Do([&] {
                frame_.Height(frame_.Height() > 50 ? 48 : 60);
                root_.UpdateLayout();
            });
            SendMessageW(window_, WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));
            SendMessageW(window_, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
            SendMessageW(window_, WM_SETTINGCHANGE, SPI_SETHIGHCONTRAST, 0);
            Sleep(50);
        }
    }

    // The mod's tiles in the tray.
    int Tiles() const {
        int count = 0;
        Do([&] {
            for (auto const& child : tray_.Children()) count += child.as<xaml::FrameworkElement>().Name() == L"AiQuota_Root";
        });
        return count;
    }

    // Its thread ends with the window and the XAML still there, as in a crash of the taskbar alone.
    void EndThread() {
        PostMessageW(window_, kEnd, 0, 0);
        Join();
    }

    // The orderly end: the window goes first.
    void Close() {
        PostMessageW(window_, kClose, 0, 0);
        Join();
    }

private:
    static constexpr UINT kDo = WM_APP + 100, kEnd = WM_APP + 101, kClose = WM_APP + 102;

    void Join() {
        WaitForSingleObject(thread_, INFINITE);
        CloseHandle(thread_);
        thread_ = nullptr;
    }

    static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Taskbar*>(GetPropW(window, L"Test"));
        if (message == kDo) {
            (*reinterpret_cast<const std::function<void()>*>(lParam))();
            return 0;
        }
        if (message == WM_TIMER && self && self->tick_) self->tick_();
        if (message == kEnd) ExitThread(0);
        if (message == kClose) DestroyWindow(window);
        if (message == WM_DESTROY) PostQuitMessage(0);
        return DefWindowProcW(window, message, wParam, lParam);
    }

    DWORD Main() {
        try {
            winrt::init_apartment(winrt::apartment_type::single_threaded);
            WNDCLASSW taskbar{};
            taskbar.lpfnWndProc = Proc;
            taskbar.hInstance = GetModuleHandleW(nullptr);
            taskbar.lpszClassName = windowClass_.c_str();
            RegisterClassW(&taskbar);
            WNDCLASSW band{};
            band.lpfnWndProc = DefWindowProcW;
            band.hInstance = taskbar.hInstance;
            band.lpszClassName = windowClass_ == L"Shell_SecondaryTrayWnd" ? L"WorkerW" : L"TestTaskBand";
            band.cbWndExtra = sizeof(void*);
            RegisterClassW(&band);
            HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, taskbar.lpszClassName, L"", WS_POPUP, 0, 0, 1200, 48,
                                          nullptr, nullptr, taskbar.hInstance, nullptr);
            HWND bandWindow = CreateWindowExW(0, band.lpszClassName, L"", WS_CHILD, 0, 0, 0, 0, window, nullptr, band.hInstance, nullptr);
            if (!bandWindow) winrt::throw_last_error();

            auto manager = xaml::Hosting::WindowsXamlManager::InitializeForCurrentThread();
            xaml::Hosting::DesktopWindowXamlSource source;
            auto native = source.as<IXamlSourceNative>();
            winrt::check_hresult(native->AttachToWindow(window));
            HWND island = nullptr;
            winrt::check_hresult(native->get_WindowHandle(&island));
            SetWindowPos(island, nullptr, 0, 0, 1200, 48, SWP_SHOWWINDOW | SWP_NOACTIVATE);

            root_ = xaml::Controls::Grid();
            frame_ = xaml::Controls::Grid();
            frame_.Name(L"TaskbarFrame");
            frame_.Height(48);
            xaml::Controls::Grid rootGrid;
            rootGrid.Name(L"RootGrid");
            frame_.Children().Append(rootGrid);
            root_.Children().Append(frame_);
            tray_ = xaml::Controls::StackPanel();
            tray_.Name(L"SystemTrayFrameGrid");
            tray_.Orientation(xaml::Controls::Orientation::Horizontal);
            tray_.HorizontalAlignment(xaml::HorizontalAlignment::Right);
            xaml::Controls::StackPanel clock;
            clock.Name(L"NotificationCenterButton");
            tray_.Children().Append(clock);
            root_.Children().Append(tray_);
            source.Content(root_);
            ShowWindow(window, SW_SHOWNOACTIVATE);

            *reinterpret_cast<void**>(host_ + kElementOffset) = winrt::get_unknown(root_);
            band_ = {reinterpret_cast<void*>(kFakeVftable), host_};
            SetWindowLongPtrW(bandWindow, 0, reinterpret_cast<LONG_PTR>(&band_));
            SetPropW(window, L"Test", this);
            SetPropW(window, L"TaskbandHWND", bandWindow);
            window_ = window;
            SetEvent(ready_);

            MSG message;
            while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            source.Content(nullptr);
            root_ = nullptr;
            frame_ = nullptr;
            tray_ = nullptr;
            source.Close();
            manager.Close();
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        } catch (const winrt::hresult_error& error) {
            error_ = winrt::to_string(error.message());
            SetEvent(ready_);
        }
        return 0;
    }

    const std::wstring windowClass_;
    HANDLE thread_ = nullptr, ready_ = nullptr;
    std::atomic<HWND> window_{nullptr};
    std::string error_;
    std::function<void()> tick_;
    xaml::Controls::Grid root_{nullptr}, frame_{nullptr};
    xaml::Controls::StackPanel tray_{nullptr};
    BYTE host_[kElementOffset + sizeof(void*)]{};
    FakeTaskBand band_{};
};
