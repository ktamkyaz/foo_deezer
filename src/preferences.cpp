#include "native_window.h"
#include "storage.h"
#include "deezer_api.h"
#include <SDK/coreDarkMode.h>

namespace foodeez {
namespace {
constexpr int id_profiles = 100, id_name = 101, id_arl = 102, id_add = 103, id_remove = 104,
    id_test = 105;
struct PreferenceLife { class AccountPreferences* owner = nullptr; };

class AccountPreferences : public preferences_page_instance, public NativeWindow {
public:
    explicit AccountPreferences(preferences_page_callback::ptr callback) : callback_(callback) {
        profiles_ = Sessions::get().profiles();
        selected_key_ = Sessions::get().selected().key;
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
        commit_editor();
        Sessions::get().save(profiles_, selected_key_);
        changed_ = false; callback_->on_state_changed();
        SetWindowTextW(status_, L"Account settings saved.");
    }
    void reset() override {
        if (job_) job_->aborter.set();
        profiles_.clear(); selected_key_.clear(); index_ = -1;
        refill(); changed_ = true; callback_->on_state_changed();
    }
protected:
    service_base* service_owner() override { return as_service_base(); }
    void error(const char* message) override {
        SetWindowTextW(status_, wide_from_utf8(narrow_to_utf8(message)).c_str());
    }
    LRESULT message(UINT message, WPARAM wp, LPARAM lp) override {
        switch (message) {
        case WM_CREATE:
            profile_label_ = control(L"STATIC", L"Active account", 0, 0);
            combo_ = control(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, id_profiles);
            add_ = control(L"BUTTON", L"Add", WS_TABSTOP, id_add);
            remove_ = control(L"BUTTON", L"Remove", WS_TABSTOP, id_remove);
            name_label_ = control(L"STATIC", L"Name", 0, 0);
            name_ = control(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, id_name, WS_EX_CLIENTEDGE);
            arl_label_ = control(L"STATIC", L"ARL", 0, 0);
            arl_ = control(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, id_arl, WS_EX_CLIENTEDGE);
            SendMessageW(arl_, EM_SETLIMITTEXT, 1024, 0);
            test_ = control(L"BUTTON", L"Test Session", WS_TABSTOP, id_test);
            status_ = control(L"STATIC", L"", SS_LEFT, 0);
            dark_.AddDialogWithControls(window());
            refill(); layout(); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == id_profiles && HIWORD(wp) == CBN_SELCHANGE) {
                commit_editor(); index_ = static_cast<int>(SendMessageW(combo_, CB_GETCURSEL, 0, 0));
                if (index_ >= 0) selected_key_ = profiles_.at(index_).key;
                edit_profile(); changed(); return 0;
            }
            if ((LOWORD(wp) == id_name || LOWORD(wp) == id_arl) && HIWORD(wp) == EN_CHANGE && !editing_) {
                changed(); return 0;
            }
            if (LOWORD(wp) == id_add) {
                commit_editor();
                profiles_.push_back({new_profile_key(), u8"Deezer profile", {}});
                selected_key_ = profiles_.back().key; refill(); changed(); return 0;
            }
            if (LOWORD(wp) == id_remove && index_ >= 0) {
                profiles_.erase(profiles_.begin() + index_);
                selected_key_ = profiles_.empty() ? "" : profiles_.front().key;
                refill(); changed(); return 0;
            }
            if (LOWORD(wp) == id_test) { test_session(); return 0; }
            break;
        case WM_DESTROY:
            life_->owner = nullptr; if (job_) job_->aborter.set(); break;
        }
        return DefWindowProcW(window(), message, wp, lp);
    }
private:
    void changed() { changed_ = true; callback_->on_state_changed(); }
    void commit_editor() {
        if (index_ >= 0 && index_ < static_cast<int>(profiles_.size())) {
            profiles_[index_].name = utf8_from_wide(text(name_));
            auto arl = utf8_from_wide(text(arl_));
            if (profiles_[index_].arl != arl) {
                // A replacement credential may belong to a different account.
                profiles_[index_].key = new_profile_key();
                selected_key_ = profiles_[index_].key;
                profiles_[index_].arl = std::move(arl);
            }
        }
    }
    void refill() {
        editing_ = true;
        SendMessageW(combo_, CB_RESETCONTENT, 0, 0); index_ = -1;
        for (size_t i = 0; i < profiles_.size(); ++i) {
            SendMessageW(combo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide_from_utf8(profiles_[i].name).c_str()));
            if (profiles_[i].key == selected_key_) index_ = static_cast<int>(i);
        }
        SendMessageW(combo_, CB_SETCURSEL, index_, 0);
        editing_ = false; edit_profile();
    }
    void edit_profile() {
        editing_ = true;
        SetWindowTextW(name_, index_ < 0 ? L"" : wide_from_utf8(profiles_[index_].name).c_str());
        SetWindowTextW(arl_, index_ < 0 ? L"" : wide_from_utf8(profiles_[index_].arl).c_str());
        EnableWindow(name_, index_ >= 0); EnableWindow(arl_, index_ >= 0);
        EnableWindow(remove_, index_ >= 0); EnableWindow(test_, index_ >= 0 && !busy_);
        editing_ = false;
    }
    void set_busy(bool value) {
        busy_ = value;
        for (auto control : {combo_, add_, remove_, name_, arl_, test_})
            EnableWindow(control, !value && (control == combo_ || control == add_ || index_ >= 0));
        callback_->on_state_changed();
    }
    void test_session() {
        if (index_ < 0 || busy_) return;
        commit_editor();
        auto profile = profiles_[index_];
        job_ = std::make_shared<Job>();
        set_busy(true); SetWindowTextW(status_, L"Connecting to Deezer...");
        auto weak = std::weak_ptr<PreferenceLife>(life_); auto job = job_;
        fb2k::splitTask([weak, job, profile] {
            json user; std::string failure;
            try {
                JobAbort aborter(*job); DeezerApi api(aborter); api.set_arl(profile.arl);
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
        if (!combo_) return;
        RECT rc; GetClientRect(window(), &rc);
        const int gap = scale(8), height = scale(24), width = rc.right - gap * 2, button = scale(68);
        const int profile_label_width = scale(90);
        move(profile_label_, gap, gap, profile_label_width, height);
        move(combo_, gap + profile_label_width, gap, width - profile_label_width - button * 2 - gap * 2, scale(200));
        move(add_, rc.right - gap * 2 - button * 2, gap, button, height);
        move(remove_, rc.right - gap - button, gap, button, height);
        move(name_label_, gap, gap * 2 + height, scale(48), height);
        move(name_, gap + scale(52), gap * 2 + height, width - scale(52), height);
        move(arl_label_, gap, gap * 3 + height * 2, scale(48), height);
        move(arl_, gap + scale(52), gap * 3 + height * 2, width - scale(52), height);
        move(test_, gap, gap * 4 + height * 3, std::min(width, scale(220)), height);
        move(status_, gap, gap * 5 + height * 4, width, scale(60));
    }
    preferences_page_callback::ptr callback_;
    std::shared_ptr<PreferenceLife> life_ = std::make_shared<PreferenceLife>();
    std::shared_ptr<Job> job_;
    std::vector<Profile> profiles_;
    fb2k::CCoreDarkModeHooks dark_;
    std::string selected_key_;
    int index_ = -1;
    bool editing_ = false, changed_ = false, busy_ = false;
    HWND profile_label_{}, combo_{}, add_{}, remove_{}, name_label_{}, name_{}, arl_label_{}, arl_{}, test_{}, status_{};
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
