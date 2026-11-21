#pragma once
#include "foodeez.h"
#include <CommCtrl.h>
#include <Windowsx.h>

namespace foodeez {

class NativeWindow {
public:
    virtual ~NativeWindow() { destroy(); }
    HWND window() const { return window_; }
    void create(HWND parent) {
        static ATOM atom = [] {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.lpfnWndProc = procedure;
            wc.hInstance = core_api::get_my_instance();
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.lpszClassName = L"Foodeez.NativeWindow.1";
            return RegisterClassExW(&wc);
        }();
        if (!atom) throw exception_io_data("Cannot register Foodeez window");
        if (!CreateWindowExW(WS_EX_CONTROLPARENT, MAKEINTATOM(atom), L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
            0, 0, 400, 300, parent, nullptr, core_api::get_my_instance(), this))
            throw exception_io_data("Cannot create Foodeez window");
    }
protected:
    void destroy() {
        if (window_) {
            SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
            DestroyWindow(window_);
            window_ = nullptr;
        }
    }
    HWND control(const wchar_t* type, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
        HWND result = CreateWindowExW(ex, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10,
            window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), core_api::get_my_instance(), nullptr);
        if (!result) throw exception_io_data("Cannot create Foodeez control");
        SendMessageW(result, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
        return result;
    }
    static std::wstring text(HWND control) {
        std::wstring value(GetWindowTextLengthW(control) + 1, L'\0');
        value.resize(GetWindowTextW(control, value.data(), static_cast<int>(value.size())));
        return value;
    }
    int scale(int value) const {
        auto dc = GetDC(window_);
        int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
        if (dc) ReleaseDC(window_, dc);
        return MulDiv(value, dpi, 96);
    }
    void move(HWND control, int x, int y, int width, int height) {
        MoveWindow(control, x, y, std::max(0, width), std::max(0, height), TRUE);
    }
    virtual LRESULT message(UINT message, WPARAM wp, LPARAM lp) = 0;
    virtual service_base* service_owner() = 0;
    virtual void error(const char* message) {
        console::print((std::string("Foodeez: ") + message).c_str());
    }
private:
    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        auto self = reinterpret_cast<NativeWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<NativeWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wp, lp);
        service_ptr guard = self->service_owner();
        try {
            auto result = self->message(message, wp, lp);
            if (message == WM_NCDESTROY) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); self->window_ = nullptr;
            }
            return result;
        } catch (const std::exception& e) { self->error(e.what()); }
        catch (...) { self->error("Unexpected native UI error"); }
        return message == WM_CREATE ? -1 : 0;
    }
    HWND window_ = nullptr;
};

struct Job {
    abort_callback_impl aborter;
};

// Job cancellation and host shutdown both stop a request.
class JobAbort final : public abort_callback {
public:
    explicit JobAbort(Job& job) : job_(job), host_(fb2k::mainAborter()) {}
    bool is_aborting() const override { return job_.aborter.is_aborting() || host_.is_aborting(); }
    abort_callback_event get_abort_event() const override { return job_.aborter.get_abort_event(); }
private:
    Job& job_;
    abort_callback& host_;
};

} // namespace foodeez
