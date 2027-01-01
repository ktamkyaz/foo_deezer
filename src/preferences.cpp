#include "native_window.h"
#include "storage.h"
#include "deezer_api.h"
#include "native_services.h"
#include <SDK/coreDarkMode.h>

namespace foodeez {
namespace {
constexpr int id_arl = 102, id_test = 105, id_listening_reports = 106;
struct PreferenceLife { class AccountPreferences* owner = nullptr; };

class AccountPreferences : public preferences_page_instance, public NativeWindow {
public:
    explicit AccountPreferences(preferences_page_callback::ptr callback) : callback_(callback) {
        life_->owner = this;
    }
    ~AccountPreferences() override {
        life_->owner = nullptr;
        if (job_) job_->aborter.set();
        destroy();
    }
    HWND get_wnd() override { return window(); }
    t_uint32 get_state() override {
        return preferences_state::resettable | preferences_state::dark_mode_supported |
            (changed_ ? preferences_state::changed : 0) |
            (busy_ ? preferences_state::busy : 0);
    }
    void apply() override {
        auto arl = utf8_from_wide(text(arl_));
        if (arl != Sessions::get().selected().arl) {
            Sessions::get().save(std::move(arl));
            refresh_playlist_audio();
            sync_deezer_favorites();
        }
        set_listening_reports_enabled(SendMessageW(report_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        changed_ = false; callback_->on_state_changed();
        SetWindowTextW(status_, L"Account settings saved.");
    }
    void reset() override {
        if (job_) job_->aborter.set();
        set_busy(false);
        SetWindowTextW(arl_, L"");
        SendMessageW(report_, BM_SETCHECK, BST_UNCHECKED, 0);
        changed();
    }
protected:
    service_base* service_owner() override { return as_service_base(); }
    void error(const char* message) override {
        SetWindowTextW(status_, wide_from_utf8(narrow_to_utf8(message)).c_str());
    }
    LRESULT message(UINT message, WPARAM wp, LPARAM lp) override {
        switch (message) {
        case WM_CREATE:
            arl_label_ = control(L"STATIC", L"ARL", 0, 0);
            arl_ = control(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, id_arl, WS_EX_CLIENTEDGE);
            SendMessageW(arl_, EM_SETLIMITTEXT, 1024, 0);
            test_ = control(L"BUTTON", L"Test Session", WS_TABSTOP, id_test);
            report_ = control(L"BUTTON", L"Send listening data to Deezer for recommendations", BS_AUTOCHECKBOX | WS_TABSTOP, id_listening_reports);
            status_ = control(L"STATIC", L"", SS_LEFT, 0);
            dark_.AddDialogWithControls(window());
            editing_ = true;
            SetWindowTextW(arl_, wide_from_utf8(Sessions::get().selected().arl).c_str());
            SendMessageW(report_, BM_SETCHECK, listening_reports_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            editing_ = false;
            set_busy(false); layout(); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == id_arl && HIWORD(wp) == EN_CHANGE && !editing_) {
                EnableWindow(test_, !busy_ && GetWindowTextLengthW(arl_) > 0);
                changed(); return 0;
            }
            if (LOWORD(wp) == id_test) { test_session(); return 0; }
            if (LOWORD(wp) == id_listening_reports && HIWORD(wp) == BN_CLICKED) { changed(); return 0; }
            break;
        case WM_DESTROY:
            life_->owner = nullptr; if (job_) job_->aborter.set(); break;
        }
        return DefWindowProcW(window(), message, wp, lp);
    }
private:
    void changed() { changed_ = true; callback_->on_state_changed(); }
    void set_busy(bool value) {
        busy_ = value;
        EnableWindow(arl_, !value);
        EnableWindow(test_, !value && GetWindowTextLengthW(arl_) > 0);
        callback_->on_state_changed();
    }
    void test_session() {
        auto arl = utf8_from_wide(text(arl_));
        if (arl.empty() || busy_) return;
        job_ = std::make_shared<Job>();
        set_busy(true); SetWindowTextW(status_, L"Connecting to Deezer...");
        auto weak = std::weak_ptr<PreferenceLife>(life_); auto job = job_;
        fb2k::splitTask([weak, job, arl = std::move(arl)] {
            json user; std::string failure;
            try {
                JobAbort aborter(*job); DeezerApi api(aborter); api.set_arl(arl);
                user = api.get_user();
                aborter.check();
            } catch (const exception_aborted&) { return; }
            catch (const std::exception& e) { failure = e.what(); }
            fb2k::inMainThread([weak, job, user, failure] {
                auto life = weak.lock();
                if (!life || !life->owner || job->aborter.is_aborting()) return;
                auto self = life->owner;
                service_ptr_t<preferences_page_instance> guard = self;
                self->set_busy(false);
                auto name = json_text(user, "BLOG_NAME");
                if (name.empty()) name = json_text(user, "USER_NAME");
                std::u8string status = failure.empty() ? u8"Connected: " + name : narrow_to_utf8(failure.c_str());
                SetWindowTextW(self->status_, wide_from_utf8(status).c_str());
            });
        });
    }
    void layout() {
        if (!status_) return;
        RECT rc; GetClientRect(window(), &rc);
        const int gap = scale(8), height = scale(24), width = rc.right - gap * 2;
        move(arl_label_, gap, gap, scale(48), height);
        move(arl_, gap + scale(52), gap, width - scale(52), height);
        move(test_, gap, gap * 2 + height, scale(120), height);
        move(report_, gap, gap * 3 + height * 2, width, height);
        move(status_, gap, gap * 4 + height * 3, width, scale(60));
    }
    preferences_page_callback::ptr callback_;
    std::shared_ptr<PreferenceLife> life_ = std::make_shared<PreferenceLife>();
    std::shared_ptr<Job> job_;
    fb2k::CCoreDarkModeHooks dark_;
    bool editing_ = false, changed_ = false, busy_ = false;
    HWND arl_label_{}, arl_{}, test_{}, report_{}, status_{};
};

class AccountPage : public preferences_page_v3 {
public:
    const char* get_name() override { return "Deezer"; }
    GUID get_guid() override { return guid_preferences; }
    GUID get_parent_guid() override { return preferences_page::guid_tools; }
    preferences_page_instance::ptr instantiate(HWND parent, preferences_page_callback::ptr callback) override {
        service_ptr_t<AccountPreferences> instance = new service_impl_t<AccountPreferences>(callback);
        instance->create(parent); return instance;
    }
};
static preferences_page_factory_t<AccountPage> page_factory;
} // namespace
} // namespace foodeez
