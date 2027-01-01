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
    id_refresh = 204, id_more = 205, id_tree = 206, id_search_type = 208;
constexpr char selection_playlist[] = "Library Viewer Selection";
enum class ViewKind { Favorites, Playlists, Albums, Artists, Flow, Mixes, Playlist, Album, Artist, Mix, Search,
    SearchArtists, SearchPlaylists, SearchAlbums, Releases, TopTracks };
constexpr ViewKind search_kinds[] = {ViewKind::Search, ViewKind::SearchArtists, ViewKind::SearchPlaylists, ViewKind::SearchAlbums};
bool is_search_results(ViewKind kind) {
    return std::find(std::begin(search_kinds), std::end(search_kinds), kind) != std::end(search_kinds);
}
struct View {
    ViewKind kind = ViewKind::Favorites;
    int64_t id = 0;
    std::u8string name;
    HTREEITEM item = nullptr, parent = nullptr;
    bool playlist_only = false;
    std::u8string artist_name;
    std::string key() const { return std::to_string(static_cast<int>(kind)) + "/" + std::to_string(id); }
};
struct PanelLife { class TrackPanel* owner = nullptr; };
// UI elements and context commands run on the foobar2000 main thread.
std::vector<std::weak_ptr<PanelLife>> search_panels;
struct PageResult {
    TrackList tracks;
    NativeTracks native;
    std::vector<json> collections;
    std::string failure;
    bool cached = false, more = false;
    size_t offset = 0;
};
bool is_collection(ViewKind kind) {
    return kind == ViewKind::Playlists || kind == ViewKind::Albums || kind == ViewKind::Artists || kind == ViewKind::Mixes ||
        kind == ViewKind::SearchArtists || kind == ViewKind::SearchPlaylists || kind == ViewKind::SearchAlbums || kind == ViewKind::Releases;
}

std::optional<DeezerApi::LibraryItem> library_item(ViewKind kind) {
    switch (kind) {
    case ViewKind::Artist: return DeezerApi::LibraryItem::Artist;
    case ViewKind::Album: return DeezerApi::LibraryItem::Album;
    case ViewKind::Playlist: return DeezerApi::LibraryItem::Playlist;
    default: return {};
    }
}

std::u8string release_label(const json& album, const std::u8string& fallback_artist) {
    auto title = json_text(album, "title");
    if (title.empty()) title = json_text(album, "ALB_TITLE");
    auto artist = album.contains("artist") ? json_text(album.at("artist"), "name") : json_text(album, "ART_NAME");
    if (artist.empty()) artist = fallback_artist.empty() ? u8"Unknown Artist" : fallback_artist;
    auto year = album_release_date(album);
    year = year.size() >= 4 && year.substr(0, 4) != u8"0000" ? year.substr(0, 4) : u8"Unknown Year";
    const auto count = json_int(album, "nb_tracks", json_int(album, "NUMBER_TRACK", -1));
    auto label = artist + u8" - [" + year + u8"] " + title;
    if (count >= 0) label += u8" (" + utf8_from_int64(count) + u8")";
    return label;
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
        if (menu_job_) menu_job_->aborter.set();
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
    bool show_release_or_artist(const Track& track, SearchTarget target) {
        service_ptr_t<ui_element_instance> guard = this;
        if (!IsWindowVisible(window()) && !callback_->request_activation(guard)) return false;
        if (!life_->owner) return false;
        const bool album = target == SearchTarget::Album;
        const auto id = album ? track.album_id : track.artist_id;
        auto name = album ? track.album : track.artist;
        if (name.empty()) name = utf8_from_int64(id);
        SendMessageW(search_type_, CB_SETCURSEL, album ? 3 : 1, 0);
        SetWindowTextW(query_, wide_from_utf8(name).c_str());
        SetWindowTextW(filter_, L"");
        KillTimer(window(), 2);
        holder_.release();
        if (id <= 0) {
            submit_search();
        } else {
            search_text_ = name;
            reset_search_tree();
            add_view(View{album ? ViewKind::Album : ViewKind::Artist, id, name}, TVI_ROOT);
            current_ = *views_.front();
            TreeView_SelectItem(tree_, current_.item);
            refresh(false);
        }
        SetFocus(query_);
        return true;
    }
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
            case id_search: submit_search(); return 0;
            case id_search_type: if (HIWORD(wp) == CBN_SELCHANGE && !text(query_).empty()) submit_search(); return 0;
            case id_refresh: if (search_ && is_search_results(current_.kind)) submit_search(); else refresh(false, true); return 0;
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
            if (search_) std::erase_if(search_panels, [](auto& weak) {
                auto panel = weak.lock(); return !panel || !panel->owner;
            });
            if (job_) job_->aborter.set();
            if (menu_job_) menu_job_->aborter.set();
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
        tree_ = control(WC_TREEVIEWW, L"", TVS_HASBUTTONS | TVS_LINESATROOT | TVS_SHOWSELALWAYS |
            WS_TABSTOP, id_tree);
        TreeView_SetExtendedStyle(tree_, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
        SetWindowSubclass(tree_, child_procedure, 2, reinterpret_cast<DWORD_PTR>(this));
        if (search_) {
            query_ = control(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, id_query, WS_EX_CLIENTEDGE);
            SendMessageW(query_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Search Deezer"));
            SendMessageW(query_, EM_SETLIMITTEXT, 1024, 0);
            search_button_ = control(L"BUTTON", L"Search", WS_TABSTOP, id_search);
            search_type_ = control(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, id_search_type);
            for (const auto* label : {L"Tracks", L"Artists", L"Playlists", L"Albums"})
                SendMessageW(search_type_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendMessageW(search_type_, CB_SETCURSEL, 0, 0);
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
        dark_.AddDialogWithControls(window());
        revision_ = Sessions::get().revision(); tree_ready_ = true; apply_theme(); layout();
        SetTimer(window(), 1, 500, nullptr);
        if (search_) {
            std::erase_if(search_panels, [](auto& weak) { return weak.expired(); });
            search_panels.push_back(life_);
            status(u8"Ready");
        }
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
    void reset_search_tree() {
        creating_tree_ = true;
        clear_results(); TreeView_DeleteAllItems(tree_); views_.clear();
        creating_tree_ = false;
    }
    void submit_search() {
        auto query = utf8_from_wide(text(query_));
        if (query.empty()) { status(u8"Enter a search query."); return; }
        const auto type = SendMessageW(search_type_, CB_GETCURSEL, 0, 0);
        search_text_ = std::move(query);
        reset_search_tree();
        current_ = View{type >= 0 && type < 4 ? search_kinds[type] : ViewKind::Search, 0, u8"Search"};
        refresh(false);
    }
    void refresh(bool append, bool force = false) {
        if (job_) job_->aborter.set();
        if (search_ && search_text_.empty()) return;
        if (!append) {
            clear_results(); tracks_.clear(); handles_.remove_all(); result_status_.clear();
        }
        auto profile = Sessions::get().selected();
        if (!search_ && profile.arl.empty()) {
            status(u8"No Deezer account selected in Preferences.");
            EnableWindow(more_, FALSE); return;
        }
        if (current_.kind == ViewKind::Mix) {
            open_track_mix(current_.id, {});
            EnableWindow(more_, FALSE);
            return;
        }
        if (current_.kind == ViewKind::Artist) {
            const auto artist = current_;
            if (!TreeView_GetChild(tree_, artist.item)) {
                View releases{ViewKind::Releases, artist.id, u8"Discography"};
                releases.artist_name = artist.name;
                add_view(std::move(releases), artist.item);
                View top{ViewKind::TopTracks, artist.id, u8"Top Tracks"};
                top.playlist_only = true;
                add_view(std::move(top), artist.item);
            }
            TreeView_Expand(tree_, artist.item, TVE_EXPAND);
            EnableWindow(more_, FALSE);
            status(artist.name);
            return;
        }
        if (!force && current_.kind == ViewKind::Releases && TreeView_GetChild(tree_, current_.item)) {
            TreeView_Expand(tree_, current_.item, TVE_EXPAND);
            EnableWindow(more_, FALSE);
            status(current_.artist_name);
            return;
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
                JobAbort aborter(*job); DeezerApi api(aborter); if (!search) api.set_arl(profile.arl);
                const auto key = is_search_results(view.kind) ? "search/" + view.key() + "/" + bytes(query) : view.key();
                const auto scope = search || profile.key.empty() ? "public" : profile.key;
                if (is_collection(view.kind)) {
                    const auto cache_key = "collections/" + scope + "/" + key;
                    try {
                        if (is_search_results(view.kind) || view.kind == ViewKind::Releases) {
                            const int page_size = view.kind == ViewKind::SearchAlbums ? 25 : 100;
                            for (int start = 0; ; start += page_size) {
                                aborter.check();
                                const auto type = view.kind == ViewKind::SearchArtists ? DeezerApi::SearchType::Artist :
                                    view.kind == ViewKind::SearchPlaylists ? DeezerApi::SearchType::Playlist : DeezerApi::SearchType::Album;
                                auto page = view.kind == ViewKind::Releases ? api.artist_releases(view.id, page_size, start) :
                                    api.search_catalog(type, query, page_size, start);
                                if (start && !page.empty() && !result->collections.empty() && page.front() == result->collections.front())
                                    break;
                                result->collections.insert(result->collections.end(), page.begin(), page.end());
                                // Keep catalog queries bounded; the artist discography is paged in full.
                                if (page.size() < static_cast<size_t>(page_size) || view.kind != ViewKind::Releases) break;
                            }
                        } else if (view.kind == ViewKind::Mixes) {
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
                        // Artist listings already include release dates. Fetch details only on album open.
                        if (view.kind == ViewKind::SearchAlbums || view.kind == ViewKind::Albums) {
                            for (auto& album : result->collections) {
                                aborter.check();
                                const auto id = json_int(album, "id", json_int(album, "ALB_ID"));
                                if (id <= 0) continue;
                                try { album.update(api.album_details(id)); }
                                catch (const exception_aborted&) { throw; }
                                catch (const std::exception&) { /* Keep the listing if details are unavailable. */ }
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
                         case ViewKind::TopTracks: page = api.artist_top_tracks(view.id, 100); break;
                        case ViewKind::Flow: page = api.flow(20); break;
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
        if (view.kind == ViewKind::Favorites && result.native.hints.is_valid())
            publish_deezer_favorites(Sessions::get().selected().key, tracks_);
        holder_.release();
        clear_results();
        EnableWindow(more_, result.more);
        if (is_collection(view.kind)) {
            creating_tree_ = true;
            views_.erase(std::remove_if(views_.begin(), views_.end(), [&](const auto& entry) {
                if (!view.item) return true;
                for (auto parent = entry->parent; parent && parent != TVI_ROOT; parent = TreeView_GetParent(tree_, parent))
                    if (parent == view.item) return true;
                return false;
            }), views_.end());
            auto child = view.item ? TreeView_GetChild(tree_, view.item) : TreeView_GetRoot(tree_);
            while (child) { TreeView_DeleteItem(tree_, child); child = view.item ? TreeView_GetChild(tree_, view.item) : TreeView_GetRoot(tree_); }
            for (const auto& item : result.collections) {
                View node;
                if (view.kind == ViewKind::Playlists || view.kind == ViewKind::SearchPlaylists) {
                    node.kind = ViewKind::Playlist; node.id = json_int(item, "id", json_int(item, "PLAYLIST_ID"));
                    node.name = json_text(item, "title"); if (node.name.empty()) node.name = json_text(item, "TITLE");
                } else if (view.kind == ViewKind::Albums || view.kind == ViewKind::SearchAlbums || view.kind == ViewKind::Releases) {
                    node.kind = ViewKind::Album; node.id = json_int(item, "id", json_int(item, "ALB_ID"));
                    node.name = release_label(item, view.artist_name);
                    node.playlist_only = view.kind == ViewKind::Releases;
                } else if (view.kind == ViewKind::Artists || view.kind == ViewKind::SearchArtists) {
                    node.kind = ViewKind::Artist; node.id = json_int(item, "id", json_int(item, "ART_ID"));
                    node.name = json_text(item, "name"); if (node.name.empty()) node.name = json_text(item, "ART_NAME");
                } else { node.kind = ViewKind::Mix; node.id = json_int(item, "id"); node.name = json_text(item, "name"); }
                if (node.name.empty()) node.name = utf8_from_int64(node.id);
                if (node.id > 0) add_view(std::move(node), view.item ? view.item : TVI_ROOT);
            }
            if (view.item) TreeView_Expand(tree_, view.item, TVE_EXPAND);
            creating_tree_ = false;
        }
        auto count = is_collection(view.kind) ? result.collections.size() : tracks_.size();
        result_status_ = result.failure.empty() ? utf8_from_int64(static_cast<int64_t>(count)) +
            (is_collection(view.kind) ? u8" collections" : u8" tracks") :
            (result.cached ? u8"Cached results. " : u8"") + narrow_to_utf8(result.failure.c_str());
        if (view.kind == ViewKind::Flow) {
            auto playlists = playlist_manager::get();
            const auto index = playlists->find_playlist(deezer_flow_playlist);
            if (index != pfc::infinite_size && playlists->playlist_get_item_count(index))
                playlists->set_active_playlist(index);
            else if (handles_.get_count()) send_to_playlist(deezer_flow_playlist, handles_, false, false);
        }
        rebuild_results();
    }
    void clear_results() {
        rows_.clear();
        if (result_roots_.empty()) return;
        const bool was_creating = creating_tree_;
        creating_tree_ = true;
        for (const auto item : result_roots_) TreeView_DeleteItem(tree_, item);
        result_roots_.clear();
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
        if (current_.kind == ViewKind::Flow) return;
        if (current_.playlist_only && current_.item) {
            auto& rows = rows_[current_.item];
            for (size_t i = 0; i < count; ++i) if (!matches || matches[i]) rows.push_back(i);
            send_to_playlist(selection_playlist, selected(), true, false);
            return;
        }
        if (is_collection(current_.kind) || (!count && result_status_.empty())) return;
        creating_tree_ = true;
        SendMessageW(tree_, WM_SETREDRAW, FALSE, 0);
        auto finish = [&] {
            creating_tree_ = false;
            SendMessageW(tree_, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(tree_, nullptr, TRUE);
        };
        try {
            const auto root = current_.item ? current_.item : TVI_ROOT;
            auto& all = rows_[current_.item];
            const bool album = current_.kind == ViewKind::Album;
            const auto grouping = album ? 0 : SendMessageW(group_, CB_GETCURSEL, 0, 0);
            auto insert = [&](HTREEITEM parent, const std::u8string& label) {
                auto item = add_result(parent, label);
                if (parent == root) result_roots_.push_back(item);
                return item;
            };
            std::map<HTREEITEM, std::map<std::u8string, HTREEITEM>> groups;
            auto group = [&](HTREEITEM parent, const std::u8string& label, size_t index) {
                auto& node = groups[parent][label];
                if (!node) node = insert(parent, label);
                rows_[node].push_back(index);
                return node;
            };
            for (size_t i = 0; i < count; ++i) {
                if (matches && !matches[i]) continue;
                all.push_back(i);
                auto parent = root;
                const auto& track = tracks_[i];
                if (grouping == 1) parent = group(parent, track.artist.empty() ? u8"Unknown Artist" : track.artist, i);
                if (grouping == 1 || grouping == 2) parent = group(parent, track.album.empty() ? u8"Unknown Album" : track.album, i);
                if (grouping == 3) parent = group(parent, track.release_date.size() < 4 ? u8"Unknown Year" : track.release_date.substr(0, 4), i);
                auto label = track.title.empty() ? utf8_from_int64(track.id) : track.title;
                if (album) {
                    const auto position = track.track_no > 0 ? track.track_no : static_cast<int64_t>(i + 1);
                    label = utf8_from_int64(std::max<int64_t>(1, track.disc_number)) + u8"." +
                        (position < 10 ? u8"0" : u8"") + utf8_from_int64(position) + u8" " + label;
                } else if (!track.display_artist().empty()) label = track.display_artist() + u8" - " + label;
                rows_[insert(parent, label)].push_back(i);
            }
            if (current_.item) TreeView_Expand(tree_, current_.item, TVE_EXPAND);
            TreeView_SelectItem(tree_, current_.item);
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
    void change_library_item(const View& view, DeezerApi::LibraryItem type, bool saved) {
        const auto profile = Sessions::get().selected();
        if (profile.arl.empty() || library_update_pending_) return;
        auto weak = std::weak_ptr<PanelLife>(life_);
        const auto kind = view.kind;
        const auto id = view.id;
        library_update_pending_ = true;
        status(u8"Updating Deezer library...");
        try {
            fb2k::splitTask([weak, profile, kind, type, id, saved] {
                std::string failure;
                try {
                    if (Sessions::get().selected().key != profile.key) throw exception_aborted();
                    DeezerApi api;
                    api.set_arl(profile.arl);
                    api.set_library_item(type, id, saved);
                } catch (const std::exception& e) { failure = e.what(); }
                fb2k::inMainThread([weak, profile, kind, id, saved, failure] {
                    auto life = weak.lock();
                    if (!life || !life->owner) return;
                    auto self = life->owner;
                    service_ptr_t<ui_element_instance> guard = self;
                    self->library_update_pending_ = false;
                    if (Sessions::get().selected().key != profile.key) return;
                    if (!failure.empty()) { self->error(failure.c_str()); return; }
                    const auto collection = kind == ViewKind::Artist ? ViewKind::Artists :
                        kind == ViewKind::Album ? ViewKind::Albums : ViewKind::Playlists;
                    if (!self->search_) {
                        const auto& current = self->current_;
                        if (current.kind == collection) { self->refresh(false); return; }
                        if (!saved && current.kind == kind && current.id == id) {
                            for (const auto& node : self->views_) {
                                if (node->kind != collection || node->parent != TVI_ROOT) continue;
                                TreeView_SelectItem(self->tree_, node->item);
                                return;
                            }
                        }
                    }
                    self->status(saved ? u8"Added to Deezer library." : u8"Removed from Deezer library.");
                });
            });
        } catch (...) { library_update_pending_ = false; throw; }
    }

    void show_context_menu(POINT point, metadb_handle_list_cref items, const std::optional<View>& view = {}) {
        auto type = view ? library_item(view->kind) : std::nullopt;
        auto menu = CreatePopupMenu();
        if (!menu) return;
        contextmenu_manager::ptr manager;
        if (items.get_count()) {
            manager = contextmenu_manager::g_create();
            manager->init_context_ex(items, 0, contextmenu_item::caller_media_library_viewer);
            manager->win32_build_menu(menu, 1000, 30000);
        }
        if (type) {
            const auto deezer = CreatePopupMenu();
            if (!deezer) { DestroyMenu(menu); return; }
            const UINT flags = MF_STRING | (library_update_pending_ || Sessions::get().selected().key.empty() ? MF_GRAYED : 0);
            AppendMenuW(deezer, flags, 1, L"Add to library");
            AppendMenuW(deezer, flags, 2, L"Remove from library");
            if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(deezer),
                items.get_count() ? L"Deezer Library" : L"Deezer")) DestroyMenu(deezer);
        }
        const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, window(), nullptr);
        DestroyMenu(menu);
        if (type && (command == 1 || command == 2)) change_library_item(*view, *type, command == 1);
        else if (command >= 1000 && manager.is_valid()) manager->execute_by_id(command - 1000);
    }

    void context_menu(POINT point) {
        service_ptr_t<ui_element_instance> guard = this;
        if (menu_job_) menu_job_->aborter.set();
        auto node = TreeView_GetSelection(tree_);
        if (point.x != -1 || point.y != -1) {
            TVHITTESTINFO hit{};
            hit.pt = point;
            ScreenToClient(tree_, &hit.pt);
            node = TreeView_HitTest(tree_, &hit);
            if (!node) return;
        }
        if (point.x == -1 && point.y == -1) { point = {scale(30), scale(30)}; ClientToScreen(tree_, &point); }
        TVITEMW item{};
        item.mask = TVIF_PARAM;
        item.hItem = node;
        if (node && TreeView_GetItem(tree_, &item) && item.lParam) {
            const auto view = *reinterpret_cast<const View*>(item.lParam);
            if (auto type = library_item(view.kind); type && view.id > 0) {
                if (view.kind != ViewKind::Album) { show_context_menu(point, metadb_handle_list{}, view); return; }
                auto weak = std::weak_ptr<PanelLife>(life_);
                menu_job_ = std::make_shared<Job>();
                auto job = menu_job_;
                fb2k::splitTask([weak, job, point, view] {
                    NativeTracks batch;
                    try {
                        JobAbort aborter(*job);
                        DeezerApi api(aborter);
                        TrackList tracks;
                        for (int offset = 0;; offset += 100) {
                            auto page = api.album_tracks(view.id, 100, offset);
                            if (page.empty() || (offset && !tracks.empty() && page.front().id == tracks.front().id)) break;
                            tracks.insert(tracks.end(), page.begin(), page.end());
                            if (page.size() < 100) break;
                        }
                        Cache::get().put_tracks(tracks);
                        batch = prepare_tracks(tracks, aborter);
                    } catch (const exception_aborted&) { return; }
                    catch (const std::exception&) { /* The library actions are still available. */ }
                    fb2k::inMainThread([weak, job, point, view, batch] {
                        auto life = weak.lock();
                        if (!life || !life->owner || job->aborter.is_aborting()) return;
                        auto self = life->owner;
                        service_ptr_t<ui_element_instance> guard = self;
                        try {
                            if (batch.hints.is_valid()) batch.hints->on_done();
                            self->show_context_menu(point, batch.handles, view);
                        } catch (const std::exception& e) { self->error(e.what()); }
                    });
                });
                return;
            }
        }
        if (!rows_.contains(node)) return;
        metadb_handle_list items;
        for (auto index : rows_.at(node)) items.add_item(handles_[index]);
        if (items.get_count()) show_context_menu(point, items);
    }
    LRESULT notification(NMHDR* header) {
        if (header->hwndFrom != tree_ || creating_tree_) return 0;
        if (header->code == TVN_SELCHANGEDW) {
            auto change = reinterpret_cast<NMTREEVIEWW*>(header);
            if (change->itemNew.lParam) {
                auto view = *reinterpret_cast<View*>(change->itemNew.lParam);
                if (view.item != current_.item) { current_ = std::move(view); refresh(false); }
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
                        TreeView_SelectItem(hwnd, self->current_.item);
                        self->selection_changed(true);
                        return 0;
                    }
                    if (wp == 'C' && GetKeyState(VK_CONTROL) < 0) {
                        auto object = ole_interaction::get()->create_dataobject(self->selected()); OleSetClipboard(object.get_ptr()); return 0;
                    }
                }
            } else if (message == WM_KEYDOWN && wp == VK_RETURN) { self->submit_search(); return 0; }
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
        for (auto hwnd : {tree_, filter_, group_, query_, search_type_, search_button_, refresh_, more_, status_})
            if (hwnd && font) SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        RedrawWindow(window(), nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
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
            const int type_width = scale(85);
            move(search_type_, gap, top, type_width, scale(150));
            move(query_, type_width + gap * 2, top, rc.right - type_width - button - gap * 4, row);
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
    std::shared_ptr<Job> menu_job_;
    std::vector<std::unique_ptr<View>> views_;
    View current_;
    std::u8string search_text_;
    std::u8string result_status_;
    std::vector<HTREEITEM> result_roots_;
    bool library_update_pending_ = false;
    std::map<HTREEITEM, std::vector<size_t>> rows_;
    uint64_t revision_ = 0;
    size_t next_offset_ = 0;
    TrackList tracks_;
    metadb_handle_list handles_;
    ui_selection_holder::ptr holder_;
    HBRUSH brush_ = nullptr;
    COLORREF foreground_ = 0, background_ = RGB(255,255,255);
    HWND filter_{}, group_{}, query_{}, search_type_{}, search_button_{}, refresh_{}, more_{}, tree_{}, status_{};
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

void open_in_search(const Track& track, SearchTarget target) {
    auto activate = [&] {
        // Activation can change the layout and destroy other panels.
        auto panels = search_panels;
        for (bool visible : {true, false}) {
            for (auto& weak : panels) {
                auto panel = weak.lock();
                if (panel && panel->owner && !!IsWindowVisible(panel->owner->window()) == visible &&
                    panel->owner->show_release_or_artist(track, target)) return true;
            }
        }
        return false;
    };
    if (activate()) return;
    auto host = ui_element_common_methods_v2::tryGet();
    if (host.is_valid()) {
        host->spawn_host_simple(core_api::get_main_window(), guid_search, false);
        if (activate()) return;
    }
    popup_message::g_show("Deezer Search is unavailable in this layout.", "Deezer");
}
} // namespace foodeez
