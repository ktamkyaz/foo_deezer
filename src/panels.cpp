#include "native_window.h"
#include "native_services.h"
#include "storage.h"
#include "deezer_api.h"
#include <SDK/contextmenu_manager.h>
#include <SDK/ole_interaction.h>
#include <SDK/coreDarkMode.h>
#include <SDK/search_tools.h>
#include <atomic>
#include <map>
#include <set>

namespace foodeez {
namespace {
constexpr int id_filter = 200, id_group = 201, id_query = 202, id_search = 203,
    id_refresh = 204, id_more = 205, id_tree = 206;
constexpr char selection_playlist[] = "Library Viewer Selection";
enum class ViewKind { Favorites, Playlists, Albums, Artists, Flow, Mixes, Playlist, Album, Artist, Mix, Search };
struct View {
    ViewKind kind = ViewKind::Favorites;
    int64_t id = 0;
    std::u8string name;
    HTREEITEM item = nullptr, parent = nullptr;
    std::string key() const { return std::to_string(static_cast<int>(kind)) + "/" + std::to_string(id); }
};
struct PanelLife { class TrackPanel* owner = nullptr; };
struct PageResult {
    TrackList tracks;
    NativeTracks native;
    std::vector<json> collections;
    std::string failure;
    bool cached = false, more = false;
    size_t offset = 0;
};
bool is_collection(ViewKind kind) {
    return kind == ViewKind::Playlists || kind == ViewKind::Albums || kind == ViewKind::Artists || kind == ViewKind::Mixes;
}

class DragSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDropSource) return E_NOINTERFACE;
        *out = static_cast<IDropSource*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { auto count = --refs_; if (!count) delete this; return count; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape) return DRAGDROP_S_CANCEL;
        return keys & MK_LBUTTON ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
private:
    std::atomic<ULONG> refs_{1};
};

class TrackPanel : public ui_element_instance, public NativeWindow {
public:
    TrackPanel(bool search, ui_element_config::ptr config, ui_element_instance_callback::ptr callback)
        : search_(search), config_(config), callback_(callback) { life_->owner = this; }
    ~TrackPanel() override {
        life_->owner = nullptr;
        if (job_) job_->aborter.set();
        if (IsWindow(tree_)) RemoveWindowSubclass(tree_, child_procedure, 2);
        if (IsWindow(query_)) RemoveWindowSubclass(query_, child_procedure, 1);
        holder_.release(); destroy();
        if (brush_) DeleteObject(brush_);
    }
    HWND get_wnd() override { return window(); }
    GUID get_guid() override { return search_ ? guid_search : guid_library; }
    GUID get_subclass() override { return ui_element_subclass_media_library_viewers; }
    void set_configuration(ui_element_config::ptr config) override {
        config_ = config;
        if (window() && search_) restore_query();
    }
    ui_element_config::ptr get_configuration() override {
        if (!search_) return ui_element_config::g_create_empty(get_guid());
        auto query = bytes(utf8_from_wide(text(query_)));
        return ui_element_config::g_create(get_guid(), query.data(), query.size());
    }
    void set_default_focus() override { SetFocus(search_ ? query_ : tree_); }
    ui_element_min_max_info get_min_max_info() override {
        ui_element_min_max_info info;
        info.m_min_width = scale(search_ ? 270 : 380); info.m_min_height = scale(180); return info;
    }
    void notify(const GUID& what, t_size, const void*, t_size) override {
        if (what == ui_element_notify_colors_changed || what == ui_element_notify_font_changed) apply_theme();
    }
protected:
    service_base* service_owner() override { return as_service_base(); }
    void error(const char* message) override { status(narrow_to_utf8(message)); }
    LRESULT message(UINT message, WPARAM wp, LPARAM lp) override {
        switch (message) {
        case WM_CREATE: initialize(); return 0;
        case WM_SIZE: layout(); return 0;
        case WM_TIMER:
            if (wp == 2) {
                KillTimer(window(), 2); rebuild_results(); return 0;
            }
            if (revision_ != Sessions::get().revision()) {
                revision_ = Sessions::get().revision(); reset_view();
            }
            return 0;
        case WM_SETFOCUS: set_default_focus(); return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
            case id_filter: if (HIWORD(wp) == EN_CHANGE) SetTimer(window(), 2, 250, nullptr); return 0;
            case id_group: if (HIWORD(wp) == CBN_SELCHANGE) rebuild_results(); return 0;
            case id_search: case id_refresh: refresh(false); return 0;
            case id_more: refresh(true); return 0;
            }
            break;
        case WM_NOTIFY: return notification(reinterpret_cast<NMHDR*>(lp));
        case WM_CONTEXTMENU:
            if (reinterpret_cast<HWND>(wp) == tree_) {
                POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                context_menu(point); return 0;
            }
            break;
        case WM_ERASEBKGND: {
            RECT rc; GetClientRect(window(), &rc);
            FillRect(reinterpret_cast<HDC>(wp), &rc, brush_ ? brush_ : GetSysColorBrush(COLOR_WINDOW)); return 1;
        }
        case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT:
            SetTextColor(reinterpret_cast<HDC>(wp), foreground_);
            SetBkColor(reinterpret_cast<HDC>(wp), background_);
            return reinterpret_cast<LRESULT>(brush_);
        case WM_DESTROY:
            KillTimer(window(), 1); KillTimer(window(), 2); life_->owner = nullptr;
            if (job_) job_->aborter.set();
            holder_.release(); return 0;
        }
        return DefWindowProcW(window(), message, wp, lp);
    }
private:
    void initialize() {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_TREEVIEW_CLASSES};
        InitCommonControlsEx(&controls);
        filter_ = control(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, id_filter, WS_EX_CLIENTEDGE);
        SendMessageW(filter_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Filter"));
        SendMessageW(filter_, EM_SETLIMITTEXT, 1024, 0);
        group_ = control(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, id_group);
        for (const auto* label : {L"By track", L"By artist / album", L"By album", L"By year"})
            SendMessageW(group_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        SendMessageW(group_, CB_SETCURSEL, 0, 0);
        refresh_ = control(L"BUTTON", L"Refresh", WS_TABSTOP, id_refresh);
        more_ = control(L"BUTTON", L"Load More", WS_TABSTOP, id_more);
        tree_ = control(WC_TREEVIEWW, L"", TVS_HASBUTTONS | TVS_LINESATROOT | TVS_HASLINES | TVS_SHOWSELALWAYS |
            WS_TABSTOP, id_tree, WS_EX_CLIENTEDGE);
        SetWindowSubclass(tree_, child_procedure, 2, reinterpret_cast<DWORD_PTR>(this));
        if (search_) {
            query_ = control(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, id_query, WS_EX_CLIENTEDGE);
            SendMessageW(query_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Search tracks"));
            SendMessageW(query_, EM_SETLIMITTEXT, 1024, 0);
            search_button_ = control(L"BUTTON", L"Search", WS_TABSTOP, id_search);
            SetWindowSubclass(query_, child_procedure, 1, reinterpret_cast<DWORD_PTR>(this));
            current_.kind = ViewKind::Search; current_.name = u8"Search";
            restore_query();
        } else {
            creating_tree_ = true;
            for (auto view : {View{ViewKind::Favorites, 0, u8"Favorite Tracks"}, View{ViewKind::Playlists, 0, u8"Playlists"},
                View{ViewKind::Albums, 0, u8"Favorite Albums"}, View{ViewKind::Artists, 0, u8"Followed Artists"},
                View{ViewKind::Flow, 0, u8"Flow"}, View{ViewKind::Mixes, 0, u8"Mixes"}})
                add_view(std::move(view), TVI_ROOT);
            current_ = *views_.front();
            TreeView_SelectItem(tree_, current_.item);
            creating_tree_ = false;
        }
        status_ = control(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 0);
        dark_.SetDark2(callback_);
        dark_.AddDialog(window());
        revision_ = Sessions::get().revision(); tree_ready_ = true; apply_theme(); layout();
        SetTimer(window(), 1, 500, nullptr);
        if (search_) status(u8"Ready");
        else refresh(false);
    }
    void restore_query() {
        if (!config_.is_valid() || config_->get_data_size() > 4096) return;
        std::u8string query(static_cast<const char8_t*>(config_->get_data()), config_->get_data_size());
        SetWindowTextW(query_, wide_from_utf8(query).c_str());
    }
    void reset_view() {
        if (job_) job_->aborter.set();
        tracks_.clear(); handles_.remove_all(); holder_.release(); result_status_.clear();
        clear_results(); EnableWindow(more_, FALSE);
        if (!search_) {
            creating_tree_ = true;
            for (const auto& root : views_) {
                if (root->parent != TVI_ROOT) continue;
                auto child = TreeView_GetChild(tree_, root->item);
                while (child) { TreeView_DeleteItem(tree_, child); child = TreeView_GetChild(tree_, root->item); }
            }
            views_.erase(std::remove_if(views_.begin(), views_.end(), [](const auto& view) { return view->parent != TVI_ROOT; }), views_.end());
            current_ = *views_.front(); TreeView_SelectItem(tree_, current_.item);
            creating_tree_ = false;
        }
        refresh(false);
    }
    void add_view(View view, HTREEITEM parent) {
        auto node = std::make_unique<View>(std::move(view)); node->parent = parent;
        auto label = wide_from_utf8(node->name);
        TVINSERTSTRUCTW insert{}; insert.hParent = parent; insert.hInsertAfter = TVI_LAST;
        insert.item.mask = TVIF_TEXT | TVIF_PARAM; insert.item.pszText = label.data();
        insert.item.lParam = reinterpret_cast<LPARAM>(node.get());
        node->item = TreeView_InsertItem(tree_, &insert);
        views_.push_back(std::move(node));
    }
    void status(const std::u8string& text) { SetWindowTextW(status_, wide_from_utf8(text).c_str()); }
    void refresh(bool append) {
        if (job_) job_->aborter.set();
        if (search_) {
            auto query = utf8_from_wide(text(query_));
            if (query.empty()) { status(u8"Enter a search query."); return; }
            if (query != search_text_) append = false;
            search_text_ = query;
        }
        if (!append) {
            clear_results(); tracks_.clear(); handles_.remove_all(); result_status_.clear();
        }
        auto profile = Sessions::get().selected();
        if (!search_ && profile.arl.empty()) {
            status(u8"No Deezer account selected in Preferences.");
            EnableWindow(more_, FALSE); return;
        }
        job_ = std::make_shared<Job>(); auto job = job_;
        auto weak = std::weak_ptr<PanelLife>(life_);
        auto view = current_; auto query = search_text_;
        auto previous = append ? tracks_ : TrackList{};
        size_t offset = append ? next_offset_ : 0;
        EnableWindow(more_, FALSE); status(u8"Loading...");
        fb2k::splitTask([weak, job, profile, view, query, previous, offset, search = search_] {
            auto result = std::make_shared<PageResult>();
            try {
                JobAbort aborter(*job); DeezerApi api(aborter); api.set_arl(profile.arl);
                const auto key = view.kind == ViewKind::Search ? "search/" + bytes(query) : view.key();
                const auto scope = profile.key.empty() ? "public" : profile.key;
                if (is_collection(view.kind)) {
                    const auto cache_key = "collections/" + scope + "/" + key;
                    try {
                        if (view.kind == ViewKind::Mixes) {
                            if (auto document = Cache::get().get_json("mixes/" + scope)) result->collections = document->get<std::vector<json>>();
                        } else {
                            std::set<int64_t> seen;
                            for (int start = 0; ; start += 100) {
                                aborter.check();
                                std::vector<json> page;
                                if (view.kind == ViewKind::Playlists) page = api.favorite_playlists(100, start);
                                else if (view.kind == ViewKind::Albums) page = api.favorite_albums(100, start);
                                else page = api.followed_artists(100, start);
                                size_t added = 0;
                                for (auto& item : page) {
                                    auto id = json_int(item, "id", json_int(item, view.kind == ViewKind::Playlists ?
                                        "PLAYLIST_ID" : view.kind == ViewKind::Albums ? "ALB_ID" : "ART_ID"));
                                    if (id > 0 && seen.insert(id).second) {
                                        result->collections.push_back(std::move(item)); ++added;
                                    }
                                }
                                if (page.size() < 100) break;
                                if (!added) throw exception_io_data("Deezer collection pagination did not advance");
                            }
                        }
                        aborter.check(); Cache::get().put_json(cache_key, result->collections);
                    } catch (const exception_aborted&) { throw; }
                    catch (const std::exception& e) {
                        auto cached = Cache::get().get_json(cache_key);
                        if (!cached) throw;
                        result->collections = cached->get<std::vector<json>>(); result->cached = true; result->failure = e.what();
                    }
                } else {
                    TrackList page;
                    try {
                        switch (view.kind) {
                         case ViewKind::Favorites: page = api.all_favorite_tracks(); break;
                        case ViewKind::Playlist: page = api.playlist_tracks(view.id, 100, static_cast<int>(offset)); break;
                        case ViewKind::Album: page = api.album_tracks(view.id, 100, static_cast<int>(offset)); break;
                        case ViewKind::Artist: page = api.artist_top_tracks(view.id, 100); break;
                        case ViewKind::Flow: page = api.flow(50); break;
                        case ViewKind::Mix: page = api.mix(view.id, 100); break;
                        case ViewKind::Search: page = api.search_tracks(query, 100, static_cast<int>(offset)); break;
                        default: break;
                        }
                         result->more = page.size() == 100 && (view.kind == ViewKind::Playlist ||
                             view.kind == ViewKind::Album || view.kind == ViewKind::Search);
                        result->offset = offset + page.size();
                        result->tracks = previous;
                        // Keep playlist duplicates: repeated entries are intentional playlist positions.
                        result->tracks.insert(result->tracks.end(), page.begin(), page.end());
                        aborter.check(); Cache::get().put_view(scope, key, result->tracks);
                         for (auto& t : result->tracks) if (auto richer = Cache::get().track(t.id)) {
                             richer->added_at = t.added_at; richer->position = t.position; t = std::move(*richer);
                         }
                    } catch (const exception_aborted&) { throw; }
                    catch (const std::exception& e) {
                        auto cached = Cache::get().view(scope, key);
                        if (!cached) throw;
                        result->tracks = std::move(*cached); result->cached = true; result->failure = e.what();
                        result->more = false;
                    }
                    result->native = prepare_tracks(result->tracks, aborter);
                }
                aborter.check();
            } catch (const exception_aborted&) { return; }
            catch (const std::exception& e) { result->failure = e.what(); }
            fb2k::inMainThread([weak, job, result, view, profile, search] {
                auto life = weak.lock();
                if (!life || !life->owner || job->aborter.is_aborting() || life->owner->job_ != job) return;
                if (!result_matches_profile(search, Sessions::get().selected(), profile)) return;
                service_ptr_t<ui_element_instance> guard = life->owner;
                try { life->owner->display(*result, view, profile); }
                catch (const std::exception& e) { life->owner->error(e.what()); }
            });
        });
    }
    void display(PageResult& result, const View& view, const Profile&) {
        tracks_ = std::move(result.tracks); handles_ = result.native.handles; next_offset_ = result.offset;
        if (result.native.hints.is_valid()) result.native.hints->on_done();
        holder_.release();
        clear_results();
        EnableWindow(more_, result.more);
        if (is_collection(view.kind)) {
            creating_tree_ = true;
            auto child = TreeView_GetChild(tree_, view.item);
            while (child) { TreeView_DeleteItem(tree_, child); child = TreeView_GetChild(tree_, view.item); }
            views_.erase(std::remove_if(views_.begin(), views_.end(),
                [&](const auto& entry) { return entry->parent == view.item; }), views_.end());
            for (const auto& item : result.collections) {
                View node;
                if (view.kind == ViewKind::Playlists) {
                    node.kind = ViewKind::Playlist; node.id = json_int(item, "id", json_int(item, "PLAYLIST_ID"));
                    node.name = json_text(item, "title"); if (node.name.empty()) node.name = json_text(item, "TITLE");
                } else if (view.kind == ViewKind::Albums) {
                    node.kind = ViewKind::Album; node.id = json_int(item, "id", json_int(item, "ALB_ID"));
                    node.name = json_text(item, "title"); if (node.name.empty()) node.name = json_text(item, "ALB_TITLE");
                } else if (view.kind == ViewKind::Artists) {
                    node.kind = ViewKind::Artist; node.id = json_int(item, "id", json_int(item, "ART_ID"));
                    node.name = json_text(item, "name"); if (node.name.empty()) node.name = json_text(item, "ART_NAME");
                } else { node.kind = ViewKind::Mix; node.id = json_int(item, "id"); node.name = json_text(item, "name"); }
                if (node.name.empty()) node.name = utf8_from_int64(node.id);
                if (node.id > 0) add_view(std::move(node), view.item);
            }
            TreeView_Expand(tree_, view.item, TVE_EXPAND);
            creating_tree_ = false;
        }
        auto count = is_collection(view.kind) ? result.collections.size() : tracks_.size();
        result_status_ = result.failure.empty() ? utf8_from_int64(static_cast<int64_t>(count)) +
            (is_collection(view.kind) ? u8" collections" : u8" tracks") :
            (result.cached ? u8"Cached results. " : u8"") + narrow_to_utf8(result.failure.c_str());
        rebuild_results();
    }
    void clear_results() {
        if (!results_root_) return;
        const bool was_creating = creating_tree_;
        creating_tree_ = true;
        TreeView_DeleteItem(tree_, results_root_);
        results_root_ = nullptr;
        rows_.clear();
        creating_tree_ = was_creating;
    }
    HTREEITEM add_result(HTREEITEM parent, const std::u8string& label) {
        auto wide = wide_from_utf8(label);
        TVINSERTSTRUCTW item{};
        item.hParent = parent; item.hInsertAfter = TVI_LAST;
        item.item.mask = TVIF_TEXT; item.item.pszText = wide.data();
        auto node = TreeView_InsertItem(tree_, &item);
        if (!node) throw exception_io_data("Cannot display Deezer results");
        return node;
    }
    void rebuild_results() {
        if (!tree_ready_) return;
        auto query = bytes(utf8_from_wide(text(filter_)));
        const auto count = handles_.get_count();
        std::unique_ptr<bool[]> matches;
        if (!query.empty() && count) {
            matches = std::make_unique<bool[]>(count);
            search_filter_manager::get()->create(query.c_str())->test_multi(handles_, matches.get());
        }
        clear_results();
        status(result_status_);
        if (is_collection(current_.kind) || (!count && result_status_.empty())) return;
        creating_tree_ = true;
        SendMessageW(tree_, WM_SETREDRAW, FALSE, 0);
        auto finish = [&] {
            creating_tree_ = false;
            SendMessageW(tree_, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(tree_, nullptr, TRUE);
        };
        try {
            results_root_ = add_result(current_.item ? current_.item : TVI_ROOT,
                current_.kind == ViewKind::Favorites ? u8"All Tracks (Newest Added First)" : u8"All Tracks");
            auto& all = rows_[results_root_];
            const auto grouping = SendMessageW(group_, CB_GETCURSEL, 0, 0);
            std::map<HTREEITEM, std::map<std::u8string, HTREEITEM>> groups;
            auto group = [&](HTREEITEM parent, const std::u8string& label, size_t index) {
                auto& node = groups[parent][label];
                if (!node) node = add_result(parent, label);
                rows_[node].push_back(index);
                return node;
            };
            for (size_t i = 0; i < count; ++i) {
                if (matches && !matches[i]) continue;
                all.push_back(i);
                auto parent = results_root_;
                const auto& track = tracks_[i];
                if (grouping == 1) parent = group(parent, track.artist.empty() ? u8"Unknown Artist" : track.artist, i);
                if (grouping == 1 || grouping == 2) parent = group(parent, track.album.empty() ? u8"Unknown Album" : track.album, i);
                if (grouping == 3) parent = group(parent, track.release_date.size() < 4 ? u8"Unknown Year" : track.release_date.substr(0, 4), i);
                auto label = track.title.empty() ? utf8_from_int64(track.id) : track.title;
                if (grouping != 1 && !track.artist.empty()) label += u8" - " + track.artist;
                rows_[add_result(parent, label)].push_back(i);
            }
            if (current_.item) TreeView_Expand(tree_, current_.item, TVE_EXPAND);
            TreeView_Expand(tree_, results_root_, TVE_EXPAND);
            TreeView_SelectItem(tree_, results_root_);
            if (matches) status(utf8_from_int64(all.size()) + u8" matching tracks");
        } catch (...) { finish(); throw; }
        finish();
        selection_changed(true);
    }
    metadb_handle_list selected() const {
        metadb_handle_list result;
        auto found = rows_.find(TreeView_GetSelection(tree_));
        if (found != rows_.end()) for (auto index : found->second) result.add_item(handles_[index]);
        return result;
    }
    void selection_changed(bool update_playlist) {
        auto items = selected();
        const bool focused = GetFocus() == tree_ || GetFocus() == filter_ || GetFocus() == group_;
        if (GetFocus() == tree_) {
            if (holder_.is_empty()) holder_ = ui_selection_manager::get()->acquire();
            holder_->set_selection_ex(items, contextmenu_item::caller_media_library_viewer);
        }
        if (update_playlist && focused && rows_.contains(TreeView_GetSelection(tree_)))
            send_to_playlist(selection_playlist, items, true, false);
    }
    void play_selection() {
        auto items = selected();
        if (!items.get_count()) return;
        send_to_playlist(selection_playlist, items, true, true);
    }
    void context_menu(POINT point) {
        service_ptr_t<ui_element_instance> guard = this;
        auto items = selected();
        if (!items.get_count()) return;
        if (point.x == -1 && point.y == -1) { point = {scale(30), scale(30)}; ClientToScreen(tree_, &point); }
        HMENU menu = CreatePopupMenu();
        auto manager = contextmenu_manager::g_create();
        manager->init_context_ex(items, contextmenu_manager::flag_view_full, contextmenu_item::caller_media_library_viewer);
        AppendMenuW(menu, MF_STRING, 1, L"Play");
        AppendMenuW(menu, MF_STRING, 2, L"Add to Active Playlist");
        AppendMenuW(menu, MF_STRING, 3, L"Send to Library Viewer Selection");
        AppendMenuW(menu, MF_STRING | (items.get_count() == 1 ? 0 : MF_GRAYED), 4, L"Create Track Mix");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        manager->win32_build_menu(menu, 1000, 30000);
        auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, window(), nullptr);
        DestroyMenu(menu);
        if (command == 1) play_selection();
        else if (command == 2) send_to_playlist(nullptr, items, false, false);
        else if (command == 3) send_to_playlist(selection_playlist, items, true, false);
        else if (command == 4) create_mix();
        else if (command >= 1000) manager->execute_by_id(command - 1000);
    }
    void create_mix() {
        auto found = rows_.find(TreeView_GetSelection(tree_));
        if (found == rows_.end() || found->second.size() != 1) return;
        auto track = tracks_[found->second.front()];
        auto profile = Sessions::get().selected();
        if (profile.arl.empty()) { status(u8"A Deezer account is required for track mixes."); return; }
        View mix{ViewKind::Mix, track.id, track.artist + u8" - " + track.title};
        auto weak = std::weak_ptr<PanelLife>(life_);
        auto job = std::make_shared<Job>();
        if (job_) job_->aborter.set(); job_ = job;
        fb2k::splitTask([weak, job, profile, mix] {
            std::string failure;
            try {
                JobAbort aborter(*job); aborter.check();
                auto key = "mixes/" + profile.key;
                auto document = Cache::get().get_json(key).value_or(json::array());
                bool exists = false;
                for (const auto& item : document) if (json_int(item, "id") == mix.id) exists = true;
                if (!exists) document.push_back({{"id", mix.id}, {"name", bytes(mix.name)}});
                Cache::get().put_json(key, document);
            } catch (const std::exception& e) { failure = e.what(); }
            fb2k::inMainThread([weak, job, mix, failure, profile] {
                auto life = weak.lock();
                if (!life || !life->owner || job->aborter.is_aborting() || Sessions::get().selected().key != profile.key) return;
                auto self = life->owner;
                service_ptr_t<ui_element_instance> guard = self;
                if (!failure.empty()) { self->error(failure.c_str()); return; }
                self->current_ = mix; self->refresh(false);
            });
        });
    }
    LRESULT notification(NMHDR* header) {
        if (header->hwndFrom != tree_ || creating_tree_) return 0;
        if (header->code == TVN_SELCHANGEDW) {
            auto change = reinterpret_cast<NMTREEVIEWW*>(header);
            if (change->itemNew.lParam) {
                auto view = *reinterpret_cast<View*>(change->itemNew.lParam);
                if (view.item != current_.item || !results_root_) { current_ = std::move(view); refresh(false); }
            }
            selection_changed(true);
        }
        else if (header->code == NM_DBLCLK) play_selection();
        else if (header->code == TVN_BEGINDRAGW) {
            TreeView_SelectItem(tree_, reinterpret_cast<NMTREEVIEWW*>(header)->itemNew.hItem);
            service_ptr_t<ui_element_instance> guard = this;
            auto items = selected();
            if (items.get_count()) {
                auto data = ole_interaction::get()->create_dataobject(items);
                auto source = new DragSource;
                DWORD effect = 0; DoDragDrop(data.get_ptr(), source, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
                source->Release();
            }
        }
        return 0;
    }
    static LRESULT CALLBACK child_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        auto self = reinterpret_cast<TrackPanel*>(data);
        service_ptr_t<ui_element_instance> guard = self;
        try {
            if (hwnd == self->tree_) {
                if (message == WM_SETFOCUS) self->selection_changed(true);
                if (message == WM_KILLFOCUS) self->holder_.release();
                if (message == WM_KEYDOWN) {
                    if (wp == VK_RETURN) { self->play_selection(); return 0; }
                    if (wp == 'A' && GetKeyState(VK_CONTROL) < 0) {
                        if (self->results_root_) TreeView_SelectItem(hwnd, self->results_root_);
                        return 0;
                    }
                    if (wp == 'C' && GetKeyState(VK_CONTROL) < 0) {
                        auto object = ole_interaction::get()->create_dataobject(self->selected()); OleSetClipboard(object.get_ptr()); return 0;
                    }
                }
            } else if (message == WM_KEYDOWN && wp == VK_RETURN) { self->refresh(false); return 0; }
            if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, child_procedure, hwnd == self->tree_ ? 2 : 1);
        } catch (const std::exception& e) { self->error(e.what()); return 0; }
        return DefSubclassProc(hwnd, message, wp, lp);
    }
    void apply_theme() {
        if (!tree_) return;
        dark_.SetDark2(callback_);
        foreground_ = callback_->query_std_color(ui_color_text); background_ = callback_->query_std_color(ui_color_background);
        if (brush_) DeleteObject(brush_); brush_ = CreateSolidBrush(background_);
        TreeView_SetBkColor(tree_, background_); TreeView_SetTextColor(tree_, foreground_);
        HFONT font = callback_->query_font_ex(ui_font_lists);
        for (auto hwnd : {tree_, filter_, group_, query_, search_button_, refresh_, more_, status_})
            if (hwnd && font) SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        InvalidateRect(window(), nullptr, TRUE);
    }
    void layout() {
        if (!tree_ready_) return;
        RECT rc; GetClientRect(window(), &rc);
        const int gap = scale(6), row = scale(24), button = scale(78);
        const int group_width = scale(122);
        move(filter_, gap, gap, rc.right - group_width - button - gap * 4, row);
        move(group_, rc.right - button - group_width - gap * 2, gap, group_width, scale(150));
        move(refresh_, rc.right - button - gap, gap, button, row);
        int top = row + gap * 2;
        if (search_) {
            move(query_, gap, top, rc.right - button - gap * 3, row);
            move(search_button_, rc.right - button - gap, top, button, row);
            top += row + gap;
        }
        move(tree_, gap, top, rc.right - gap * 2, rc.bottom - top - row - gap * 2);
        move(status_, gap, rc.bottom - row - gap, rc.right - scale(100) - gap * 3, row);
        move(more_, rc.right - scale(100) - gap, rc.bottom - row - gap, scale(100), row);
    }
    bool search_ = false, creating_tree_ = false, tree_ready_ = false;
    ui_element_config::ptr config_;
    ui_element_instance_callback::ptr callback_;
    fb2k::CCoreDarkModeHooks dark_{false};
    std::shared_ptr<PanelLife> life_ = std::make_shared<PanelLife>();
    std::shared_ptr<Job> job_;
    std::vector<std::unique_ptr<View>> views_;
    View current_;
    std::u8string search_text_;
    std::u8string result_status_;
    HTREEITEM results_root_ = nullptr;
    std::map<HTREEITEM, std::vector<size_t>> rows_;
    uint64_t revision_ = 0;
    size_t next_offset_ = 0;
    TrackList tracks_;
    metadb_handle_list handles_;
    ui_selection_holder::ptr holder_;
    HBRUSH brush_ = nullptr;
    COLORREF foreground_ = 0, background_ = RGB(255,255,255);
    HWND filter_{}, group_{}, query_{}, search_button_{}, refresh_{}, more_{}, tree_{}, status_{};
};

template<bool Search>
class PanelEntry : public ui_element_v2 {
public:
    GUID get_guid() override { return Search ? guid_search : guid_library; }
    GUID get_subclass() override { return ui_element_subclass_media_library_viewers; }
    void get_name(pfc::string_base& out) override { out = Search ? "Deezer Search" : "Deezer Library"; }
    ui_element_config::ptr get_default_configuration() override { return ui_element_config::g_create_empty(get_guid()); }
    ui_element_children_enumerator::ptr enumerate_children(ui_element_config::ptr) override { return nullptr; }
    ui_element_instance::ptr instantiate(HWND parent, ui_element_config::ptr config, ui_element_instance_callback::ptr callback) override {
        service_ptr_t<TrackPanel> instance = new service_impl_t<TrackPanel>(Search, config, callback);
        instance->create(parent); return instance;
    }
    t_uint32 get_flags() override { return KFlagHavePopupCommand; }
    bool bump() override { return false; }
    bool get_popup_specs(ui_size& size, pfc::string_base& title) override {
        size = {900, 560}; get_name(title); return true;
    }
};
static service_factory_single_t<PanelEntry<false>> library_factory;
static service_factory_single_t<PanelEntry<true>> search_factory;
} // namespace
} // namespace foodeez
