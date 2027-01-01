#include "native_services.h"
#include "storage.h"
#include "playback.h"
#include "deezer_stream.h"
#include "native_window.h"
#include "gapless.h"
#include "playlist_audio.h"
#include <SDK/album_art_helpers.h>
#include <SDK/advconfig_impl.h>
#include <SDK/contextmenu.h>
#include <SDK/cfg_var.h>
#include <SDK/play_callback.h>
#include <SDK/titleformat.h>
#include <chrono>
#include <ctime>
#include <set>

namespace foodeez {
namespace {
constexpr GUID guid_listening_reports = {0x41fc2235, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
cfg_var_modern::cfg_bool listening_reports(guid_listening_reports, false);
constexpr GUID guid_mix_seed = {0x41fc2236, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
constexpr double listen_sample_interval_limit = 2.5;
std::mutex favorites_mutex;
std::string favorites_profile;
std::set<int64_t> favorite_ids;
std::shared_ptr<Job> favorites_sync;

enum class FavoriteUpdate { Replace, Add, Remove };

void update_favorite_ids(const std::string& profile, std::set<int64_t> ids, FavoriteUpdate update = FavoriteUpdate::Replace) {
    if (Sessions::get().selected().key != profile) return;
    std::vector<int64_t> changed;
    {
        std::lock_guard lock(favorites_mutex);
        if (update == FavoriteUpdate::Add && favorites_profile == profile) ids.insert(favorite_ids.begin(), favorite_ids.end());
        if (update == FavoriteUpdate::Remove) {
            std::set<int64_t> remaining;
            if (favorites_profile == profile)
                std::set_difference(favorite_ids.begin(), favorite_ids.end(), ids.begin(), ids.end(), std::inserter(remaining, remaining.end()));
            ids = std::move(remaining);
        }
        std::set_symmetric_difference(ids.begin(), ids.end(), favorite_ids.begin(), favorite_ids.end(), std::back_inserter(changed));
        favorite_ids = std::move(ids);
        favorites_profile = profile;
    }
    metadb_handle_list handles;
    for (auto id : changed) {
        metadb_handle_ptr handle;
        metadb::get()->handle_create(handle, make_playable_location(make_track_path(id), 0));
        handles.add_item(handle);
    }
    if (handles.get_count()) metadb_io::get()->dispatch_refresh(handles);
}
}

bool listening_reports_enabled() { return listening_reports.get(); }
void set_listening_reports_enabled(bool enabled) { listening_reports.set(enabled); }

void open_track_mix(int64_t seed, std::u8string title) {
    const auto profile = Sessions::get().selected();
    if (seed <= 0 || profile.arl.empty()) return;
    const auto playlists = playlist_manager_v5::get();
    for (size_t i = 0; i < playlists->get_playlist_count(); ++i) {
        int64_t existing = 0;
        if (playlists->playlist_get_item_count(i) && playlists->playlist_get_property_int(i, guid_mix_seed, existing) && existing == seed) {
            playlists->set_active_playlist(i);
            return;
        }
    }
    fb2k::splitTask([profile, seed, title = std::move(title)] {
        try {
            DeezerApi api; api.set_arl(profile.arl);
            auto name = title;
            if (name.empty()) {
                if (const auto cached = Cache::get().track(seed)) name = cached->title;
                if (name.empty()) name = api.track(seed).title;
                if (name.empty()) name = utf8_from_int64(seed);
            }
            auto tracks = api.mix(seed, 40);
            std::set<int64_t> seen;
            std::erase_if(tracks, [&](const Track& track) { return track.id <= 0 || !seen.insert(track.id).second; });
            if (tracks.empty()) throw exception_io_data("Deezer returned no tracks for this mix");
            Cache::get().put_tracks(tracks);
            const auto batch = prepare_tracks(tracks, fb2k::noAbort);
            fb2k::inMainThread([profile, seed, name = bytes(name), batch] {
                if (Sessions::get().selected().key != profile.key) return;
                try {
                    auto playlists = playlist_manager_v5::get();
                    const auto base = "Track Mix (" + name + ")";
                    auto label = base;
                    size_t index;
                    for (unsigned suffix = 2;; ++suffix) {
                        index = playlists->find_playlist(label.c_str());
                        if (index == pfc::infinite_size) {
                            index = playlists->find_or_create_playlist(label.c_str());
                            if (index == pfc::infinite_size) throw exception_io_data("Cannot create the Track Mix playlist");
                            playlists->playlist_set_property_int(index, guid_mix_seed, seed);
                            break;
                        }
                        int64_t existing = 0;
                        if (playlists->playlist_get_property_int(index, guid_mix_seed, existing) && existing == seed) break;
                        label = base + " " + std::to_string(suffix);
                    }
                    if (!playlists->playlist_get_item_count(index)) {
                        if (batch.hints.is_valid()) batch.hints->on_done();
                        send_to_playlist(label.c_str(), batch.handles, false, false);
                    } else playlists->set_active_playlist(index);
                } catch (const std::exception& e) { popup_message::g_show(e.what(), "Deezer"); }
            });
        } catch (const std::exception& e) {
            fb2k::inMainThread([message = std::string(e.what())] { popup_message::g_show(message.c_str(), "Deezer"); });
        }
    });
}

void publish_deezer_favorites(const std::string& profile, const TrackList& tracks) {
    std::set<int64_t> ids;
    for (const auto& track : tracks) ids.insert(track.id);
    update_favorite_ids(profile, std::move(ids));
}

void sync_deezer_favorites() {
    const auto profile = Sessions::get().selected();
    if (favorites_sync) favorites_sync->aborter.set();
    if (profile.arl.empty()) { update_favorite_ids(profile.key, {}); return; }
    try { publish_deezer_favorites(profile.key, Cache::get().view(profile.key, "0/0").value_or(TrackList{})); }
    catch (const std::exception&) { update_favorite_ids(profile.key, {}); }
    auto job = std::make_shared<Job>();
    favorites_sync = job;
    fb2k::splitTask([profile, job] {
        try {
            JobAbort aborter(*job);
            TrackList tracks;
            try {
                DeezerApi api(aborter); api.set_arl(profile.arl);
                tracks = api.all_favorite_tracks();
                aborter.check();
                Cache::get().put_view(profile.key, "0/0", tracks);
            } catch (const exception_aborted&) { return; }
            catch (const std::exception&) { tracks = Cache::get().view(profile.key, "0/0").value_or(TrackList{}); }
            fb2k::inMainThread([profile, job, tracks = std::move(tracks)] {
                if (!job->aborter.is_aborting()) publish_deezer_favorites(profile.key, tracks);
            });
        } catch (const std::exception&) { }
    });
}

namespace {
GaplessBuffer gapless;
std::shared_ptr<Job> audio_job;
bool audio_refresh_queued = false;

// Keep tags, replay gain and other decoder properties already known to foobar2000.
void publish_audio(const TrackList& tracks, const std::shared_ptr<Job>& job) {
    metadb_hint_list_v3::ptr hints;
    for (const auto& track : tracks) {
        if (job && job->aborter.is_aborting()) return;
        const auto kbps = track.average_bitrate();
        if (!kbps && !track.sample_rate && !track.bits_per_sample && track.available_format.empty()) continue;
        metadb_handle_ptr handle;
        metadb::get()->handle_create(handle, make_playable_location(make_track_path(track.id), 0));
        auto current = handle->get_info_ref();
        const auto& info = current->info();
        const auto format = info.info_get("deezer_available_format");
        if (!track.should_update_bitrate(info) && (!track.sample_rate || track.sample_rate == info.info_get_int("samplerate")) &&
            (!track.bits_per_sample || track.bits_per_sample == info.info_get_int("bitspersample")) &&
            (track.available_format.empty() || (format && track.available_format == format))) continue;
        file_info_impl updated(info);
        if (info.meta_get_count() == 0 && info.info_get_count() == 0) track_to_info(track, updated);
        else {
            apply_audio_properties(track, updated);
            if (track.bitrate && track.duration_ms > 0) updated.set_length(track.duration_ms / 1000.0);
        }
        // Remote playlist entries have no changing file timestamp to trigger a normal refresh.
        if (!hints.is_valid()) hints = metadb_hint_list_v3::create();
        hints->add_hint_forced(handle, updated, current->stats(), true);
    }
    if (hints.is_valid()) fb2k::inMainThread([job, hints] {
        if ((!job || !job->aborter.is_aborting()) && !core_api::is_shutting_down()) hints->on_done();
    });
}

void scan_playlist(const metadb_handle_list& items, size_t focus, const std::shared_ptr<Job>& job) {
    JobAbort aborter(*job);
    aborter.sleep(0.45);
    // Superseded scans must finish their current request before another one starts.
    static std::mutex worker;
    static std::chrono::steady_clock::time_point next_request;
    std::lock_guard lock(worker);
    aborter.check();
    auto& cache = Cache::get();
    const auto now = std::time(nullptr);
    std::set<int64_t> seen;
    std::vector<int64_t> pending;
    TrackList cached;
    visit_playlist_rows(items.get_count(), focus, [&](size_t index) {
        aborter.check();
        auto id = track_id_from_path(items[index]->get_path());
        if (!id || !seen.insert(id).second) return;
        auto track = cache.track(id);
        if (!track || needs_quality_lookup(*track, now)) pending.push_back(id);
        if (track) cached.push_back(std::move(*track));
        if (cached.size() == 100) { publish_audio(cached, job); cached.clear(); }
    });
    publish_audio(cached, job);
    if (pending.empty()) return;
    auto profile = Sessions::get().selected();
    if (profile.arl.empty()) return;
    DeezerApi api(aborter);
    api.set_arl(std::move(profile.arl));
    fetch_audio_batches(pending, [&](const std::vector<int64_t>& ids) {
        aborter.check();
        // The job event wakes on playlist changes. Check the separate host shutdown flag too.
        while (std::chrono::steady_clock::now() < next_request) {
            aborter.check();
            aborter.sleep(0.25);
        }
        aborter.check();
        try {
            std::map<int64_t, std::string> tokens;
            auto batch = api.catalog_audio(ids, 0, &tokens);
            aborter.check();
            auto streams = catalog_streams(api, tokens);
            tokens.clear();
            // Persist each result immediately. Only coalesce the foobar2000 UI updates.
            TrackList ready;
            auto flush = [&] {
                if (ready.empty()) return;
                for (auto& row : ready) if (auto merged = cache.track(row.id)) row = std::move(*merged);
                publish_audio(ready, job);
                ready.clear();
            };
            unsigned failures = 0;
            bool first = true;
            for (auto& row : batch) {
                aborter.check();
                if (auto known = cache.track(row.id); known && !needs_quality_lookup(*known, std::time(nullptr))) continue;
                auto stream = streams.find(row.id);
                if (stream != streams.end()) {
                    aborter.sleep(0.35);
                    aborter.check();
                    try {
                        if (fetch_streaminfo(row, stream->second, aborter)) failures = 0;
                        else ++failures;
                    } catch (const exception_aborted&) { throw; }
                    catch (const MetadataAccessError&) { flush(); throw; }
                    catch (const exception_io_data&) {
                        if (++failures >= 3) { flush(); throw; }
                        continue;
                    }
                    if (failures >= 3) { flush(); throw exception_io_data("Invalid FLAC metadata"); }
                }
                row.quality_checked_at = std::time(nullptr);
                cache.put_tracks({row});
                ready.push_back(std::move(row));
                if (first || ready.size() == 5) flush();
                first = false;
            }
            flush();
        } catch (const exception_aborted&) { throw; }
        catch (const std::exception&) {
            next_request = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            throw;
        }
        next_request = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    });
}

class AudioPlaylistListener final : public playlist_callback_single_impl_base {
public:
    AudioPlaylistListener() : playlist_callback_single_impl_base(flag_on_playlist_switch | flag_on_items_added |
        flag_on_items_removed | flag_on_items_replaced) {}
    void on_playlist_switch() override { refresh_playlist_audio(); }
    void on_items_added(t_size, metadb_handle_list_cref, const bit_array&) override { refresh_playlist_audio(); }
    void on_items_removed(const bit_array&, t_size, t_size) override { refresh_playlist_audio(); }
    void on_items_replaced(const bit_array&, const pfc::list_base_const_t<playlist_callback::t_on_items_replaced_entry>&) override {
        refresh_playlist_audio();
    }
};
std::unique_ptr<AudioPlaylistListener> audio_listener;
class AudioLifecycle : public initquit {
public:
    void on_init() override {
        audio_listener = std::make_unique<AudioPlaylistListener>();
        refresh_playlist_audio();
    }
    void on_quit() override {
        gapless.cancel();
        audio_listener.reset();
        if (audio_job) audio_job->aborter.set();
    }
};
static initquit_factory_t<AudioLifecycle> audio_lifecycle;
}

void refresh_playlist_audio() {
    if (audio_job) audio_job->aborter.set();
    if (audio_refresh_queued || !audio_listener) return;
    audio_refresh_queued = true;
    fb2k::inMainThread([] {
        audio_refresh_queued = false;
        if (!audio_listener || core_api::is_shutting_down()) return;
        auto playlists = playlist_manager::get();
        if (playlists->get_active_playlist() == pfc::infinite_size) return;
        auto items = std::make_shared<metadb_handle_list>();
        playlists->activeplaylist_get_all_items(*items);
        if (!items->get_count()) return;
        const auto focus = playlists->activeplaylist_get_focus_item();
        audio_job = std::make_shared<Job>();
        fb2k::splitTask([items, focus, job = audio_job] {
            try { scan_playlist(*items, focus, job); }
            catch (const exception_aborted&) {}
            catch (const std::exception&) { console::print("Foodeez: playlist audio metadata scan stopped."); }
        });
    });
}

NativeTracks prepare_tracks(const TrackList& tracks, abort_callback& aborter) {
    NativeTracks result;
    auto hints = metadb_hint_list_v3::create();
    result.hints = hints;
    for (const auto& track : tracks) {
        aborter.check();
        if (track.id <= 0) continue;
        metadb_handle_ptr handle;
        metadb::get()->handle_create(handle, make_playable_location(make_track_path(track.id), 0));
        file_info_impl info;
        track_to_info(track, info);
        if (track.has_album_date) {
            auto current = handle->get_info_ref();
            const auto& existing = current->info();
            if (existing.meta_get_count() && (narrow_to_utf8(existing.meta_get("DATE", 0)) != track.release_date ||
                narrow_to_utf8(existing.meta_get("YEAR", 0)) != track.release_date.substr(0, 4))) {
                file_info_impl corrected(existing);
                corrected.meta_set("DATE", info.meta_get("DATE", 0));
                corrected.meta_set("YEAR", info.meta_get("YEAR", 0));
                hints->add_hint_forced(handle, corrected, current->stats(), true);
                result.handles.add_item(handle);
                continue;
            }
        }
        hints->add_hint(handle, info, filestats_invalid, true);
        result.handles.add_item(handle);
    }
    return result;
}

void send_to_playlist(const char* name, metadb_handle_list_cref handles, bool replace, bool play, bool activate) {
    auto manager = playlist_manager::get();
    t_size playlist;
    if (!handles.get_count()) {
        if (!replace || !name) return;
        playlist = manager->find_playlist(name);
        if (playlist == pfc::infinite_size) return;
    } else playlist = name ? manager->find_or_create_playlist(name) : manager->get_active_playlist();
    if (playlist == pfc::infinite_size) throw exception_io_data("No target playlist is available");
    if (replace && manager->playlist_get_item_count(playlist) == handles.get_count()) {
        size_t i = 0;
        while (i < handles.get_count() && manager->playlist_get_item_handle(playlist, i) == handles[i]) ++i;
        if (i == handles.get_count()) {
            if (activate) manager->set_active_playlist(playlist);
            if (play && i) manager->playlist_execute_default_action(playlist, 0);
            return;
        }
    }
    if (manager->playlist_lock_get_filter_mask(playlist) & (playlist_lock::filter_add | (replace ? playlist_lock::filter_remove : 0)))
        throw exception_io_data("The target playlist is locked");
    manager->playlist_undo_backup(playlist);
    if (replace && !manager->playlist_remove_items(playlist, bit_array_true()))
        throw exception_io_data("Cannot replace the target playlist");
    t_size start = manager->playlist_get_item_count(playlist);
    if (handles.get_count()) {
        auto inserted = manager->playlist_insert_items(playlist, pfc::infinite_size, handles, bit_array_true());
        if (inserted != start) throw exception_io_data("Cannot insert Deezer tracks into the target playlist");
    }
    if (activate) manager->set_active_playlist(playlist);
    if (play && handles.get_count()) manager->playlist_execute_default_action(playlist, start);
}

namespace {
class DeezerFavoriteField : public metadb_display_field_provider {
public:
    t_uint32 get_field_count() override { return 1; }
    void get_field_name(t_uint32, pfc::string_base& out) override { out = "deezer_favorite"; }
    bool process_field(t_uint32, metadb_handle* track, titleformat_text_out* out) override {
        const auto id = track_id_from_path(track->get_path());
        if (!id) return false;
        {
            std::lock_guard lock(favorites_mutex);
            if (!favorite_ids.contains(id)) return false;
        }
        out->write(titleformat_inputtypes::unknown, "\xE2\x99\xA5");
        return true;
    }
};
static service_factory_single_t<DeezerFavoriteField> favorite_field;

constexpr GUID guid_deezer_menu = {0x41fc2231, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
static contextmenu_group_popup_factory deezer_group(guid_deezer_menu, contextmenu_groups::root, "Deezer");

void save_selected_tracks(Profile profile, std::vector<int64_t> tracks, int64_t playlist = 0, bool remove = false) {
    fb2k::splitTask([profile, tracks = std::move(tracks), playlist, remove] {
        try {
            if (Sessions::get().selected().key != profile.key) return;
            DeezerApi api; api.set_arl(profile.arl);
            if (playlist) api.add_playlist_tracks(playlist, tracks);
            else if (remove) api.remove_favorites(tracks);
            else api.save_favorites(tracks);
            if (!playlist) fb2k::inMainThread([profile, tracks, remove] {
                if (Sessions::get().selected().key != profile.key) return;
                if (favorites_sync) favorites_sync->aborter.set();
                update_favorite_ids(profile.key, std::set<int64_t>(tracks.begin(), tracks.end()),
                    remove ? FavoriteUpdate::Remove : FavoriteUpdate::Add);
                if (remove) {
                    try {
                        if (auto cached = Cache::get().view(profile.key, "0/0")) {
                            std::erase_if(*cached, [&](const Track& track) {
                                return std::find(tracks.begin(), tracks.end(), track.id) != tracks.end();
                            });
                            Cache::get().put_view(profile.key, "0/0", *cached);
                        }
                    } catch (const std::exception&) { /* The remote update already succeeded. */ }
                }
            });
        } catch (const std::exception& e) {
            fb2k::inMainThread([error = std::string(e.what())] { popup_message::g_show(error.c_str(), "Deezer"); });
        }
    });
}

void browse_track(int64_t id, SearchTarget target) {
    fb2k::splitTask([id, target] {
        try {
            auto track = Cache::get().track(id).value_or(Track{});
            auto has_target = [&] {
                return target == SearchTarget::Album ? track.album_id > 0 || !track.album.empty()
                                                      : track.artist_id > 0 || !track.artist.empty();
            };
            if (!has_target()) {
                track = DeezerApi().track(id);
                if (track.id != id) throw exception_io_data("Deezer returned an invalid track");
                Cache::get().put_tracks({track});
            }
            if (!has_target())
                throw exception_io_data("Deezer has no matching artist or album for this track.");
            fb2k::inMainThread([track, target] {
                try { open_in_search(track, target); }
                catch (const std::exception& e) { popup_message::g_show(e.what(), "Deezer"); }
            });
        } catch (const std::exception& e) {
            fb2k::inMainThread([message = std::string(e.what())] { popup_message::g_show(message.c_str(), "Deezer"); });
        }
    });
}

class DeezerContextMenu : public contextmenu_item_simple {
public:
    GUID get_parent() override { return guid_deezer_menu; }
    unsigned get_num_items() override { return 5; }
    GUID get_item_guid(unsigned index) override {
        auto guid = guid_deezer_menu;
        guid.Data1 += index < 3 ? index + 1 : index + 3; // 0x...35 and 0x...36 are config IDs.
        return guid;
    }
    void get_item_name(unsigned index, pfc::string_base& out) override {
        static constexpr const char* names[] = {"Save to favorites", "Add to playlist", "Track Mix",
            "Open artist in Deezer Search", "Open album in Deezer Search"};
        out = names[index];
    }
    bool get_item_description(unsigned index, pfc::string_base& out) override { get_item_name(index, out); return true; }
    bool context_get_display(unsigned index, metadb_handle_list_cref items, pfc::string_base& out,
        unsigned& flags, const GUID&) override {
        if (!items.get_count() || (index < 3 && Sessions::get().selected().key.empty())) return false;
        if (index >= 2 && items.get_count() != 1) return false;
        for (size_t i = 0; i < items.get_count(); ++i) if (!track_id_from_path(items[i]->get_path())) return false;
        flags = 0;
        get_item_name(index, out);
        if (!index) {
            const auto profile = Sessions::get().selected();
            std::lock_guard lock(favorites_mutex);
            bool all_saved = favorites_profile == profile.key;
            for (size_t i = 0; all_saved && i < items.get_count(); ++i)
                all_saved = favorite_ids.contains(track_id_from_path(items[i]->get_path()));
            if (all_saved) out = "Remove from favorites";
        }
        return true;
    }
    void context_command(unsigned index, metadb_handle_list_cref items, const GUID&) override {
        if (index >= 3) {
            if (items.get_count() == 1) {
                const auto id = track_id_from_path(items[0]->get_path());
                if (id) browse_track(id, index == 3 ? SearchTarget::Artist : SearchTarget::Album);
            }
            return;
        }
        auto profile = Sessions::get().selected();
        if (profile.arl.empty()) return;
        std::vector<int64_t> tracks;
        std::set<int64_t> seen;
        for (size_t i = 0; i < items.get_count(); ++i) {
            const auto id = track_id_from_path(items[i]->get_path());
            if (id && seen.insert(id).second) tracks.push_back(id);
        }
        if (tracks.empty()) return;
        if (index == 2) { if (items.get_count() == 1) open_track_mix(tracks.front(), {}); return; }
        if (!index) {
            bool remove = false;
            {
                std::lock_guard lock(favorites_mutex);
                if (favorites_profile == profile.key) {
                    remove = std::all_of(tracks.begin(), tracks.end(), [](auto id) { return favorite_ids.contains(id); });
                    if (!remove) std::erase_if(tracks, [](auto id) { return favorite_ids.contains(id); });
                }
            }
            save_selected_tracks(std::move(profile), std::move(tracks), 0, remove);
            return;
        }
        POINT anchor{}; GetCursorPos(&anchor);
        fb2k::splitTask([profile, tracks = std::move(tracks), anchor] {
            try {
                DeezerApi api; api.set_arl(profile.arl);
                const auto user = api.get_user();
                const auto user_id = json_int(user, "USER_ID"), loved = json_int(user, "LOVEDTRACKS_ID");
                std::vector<std::pair<int64_t, std::wstring>> choices;
                std::set<int64_t> ids;
                for (int offset = 0; ; offset += 100) {
                    const auto page = api.favorite_playlists(100, offset);
                    bool advanced = false;
                    for (const auto& item : page) {
                        const auto id = json_int(item, "id", json_int(item, "PLAYLIST_ID"));
                        if (id <= 0 || !ids.insert(id).second) continue;
                        advanced = true;
                        if (id == loved) continue;
                        auto owner = json_int(item, "PARENT_USER_ID");
                        if (item.contains("creator")) owner = json_int(item.at("creator"), "id", owner);
                        if (owner > 0 && owner != user_id) continue;
                        auto title = json_text(item, "title");
                        if (title.empty()) title = json_text(item, "TITLE");
                        if (title.empty()) title = utf8_from_int64(id);
                        auto label = wide_from_utf8(title);
                        for (size_t pos = 0; (pos = label.find(L'&', pos)) != std::wstring::npos; pos += 2) label.insert(pos, 1, L'&');
                        choices.emplace_back(id, std::move(label));
                    }
                    if (page.size() < 100 || !advanced) break;
                }
                fb2k::inMainThread([profile, tracks, anchor, choices = std::move(choices)] {
                    if (Sessions::get().selected().key != profile.key) return;
                    if (choices.empty()) { popup_message::g_show("No writable Deezer playlists found.", "Deezer"); return; }
                    const auto menu = CreatePopupMenu();
                    if (!menu) return;
                    for (size_t i = 0; i < choices.size(); ++i)
                        AppendMenuW(menu, MF_STRING, i + 1, choices[i].second.c_str());
                    const auto command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                        anchor.x, anchor.y, 0, core_api::get_main_window(), nullptr);
                    DestroyMenu(menu);
                    if (command > 0 && static_cast<size_t>(command) <= choices.size())
                        save_selected_tracks(profile, tracks, choices[command - 1].first);
                });
            } catch (const std::exception& e) {
                fb2k::inMainThread([error = std::string(e.what())] { popup_message::g_show(error.c_str(), "Deezer"); });
            }
        });
    }
};
static contextmenu_item_factory_t<DeezerContextMenu> deezer_context_menu;

constexpr GUID guid_prefetch = {0x41fc2230, 0x65bf, 0x42a2, {0xa7, 0x9d, 0x48, 0xb7, 0x12, 0x38, 0x15, 0x01}};
static advconfig_checkbox_factory prefetch_enabled("Deezer: Gapless mode (buffer 5 seconds of the next track)",
    guid_prefetch, advconfig_entry::guid_branch_playback, 0, true);

file::ptr open_track_audio(int64_t id, const Profile& profile, abort_callback& aborter) {
    DeezerApi api(aborter);
    api.set_arl(profile.arl);
    return open_deezer_flac(PlaybackProvider::get().resolve({id}, api, aborter), aborter);
}

void remember_decoder_audio(Track& track, const file_info& info) {
    if (!read_decoder_properties(track, info)) return;
    try {
        Cache::get().put_tracks({track});
        if (core_api::are_services_available()) fb2k::splitTask([track] {
            try { publish_audio({track}, nullptr); } catch (const std::exception&) {}
        });
    } catch (const std::exception&) { /* Cache failures must not interrupt playback. */ }
}

input_decoder::ptr open_track_decoder(int64_t id, const Profile& profile, abort_callback& aborter) {
    input_decoder::ptr decoder;
    input_entry::g_open_for_decoding(decoder, open_track_audio(id, profile, aborter), "deezer-media.flac", aborter);
    return decoder;
}

void refill_radio() {
    static bool pending = false;
    static auto retry_at = std::chrono::steady_clock::time_point{};
    if (pending || std::chrono::steady_clock::now() < retry_at || playback_control::get()->get_stop_after_current()) return;
    auto playlists = playlist_manager_v5::get();
    t_size playing, item;
    if (!playlists->get_playing_item_location(&playing, &item) ||
        item >= playlists->playlist_get_item_count(playing) || playlists->playlist_get_item_count(playing) - item - 1 > 5 ||
        (playlists->playlist_lock_get_filter_mask(playing) & playlist_lock::filter_add)) return;
    int64_t mix_seed = 0;
    if (playing != playlists->find_playlist(deezer_flow_playlist) &&
        (!playlists->playlist_get_property_int(playing, guid_mix_seed, mix_seed) || mix_seed <= 0)) return;
    const auto current = playlists->playlist_get_item_handle(playing, item);
    const auto current_id = current.is_valid() ? track_id_from_path(current->get_path()) : 0;
    if (!current_id) return;
    const auto refill_seed = mix_seed ? current_id : 0;
    const auto profile = Sessions::get().selected();
    if (profile.arl.empty()) return;
    const auto guid = playlists->playlist_get_guid(playing);
    pending = true;
    try {
        fb2k::splitTask([profile, guid, mix_seed, refill_seed] {
            NativeTracks batch;
            try {
                DeezerApi api; api.set_arl(profile.arl);
                auto tracks = mix_seed ? api.mix(refill_seed ? refill_seed : mix_seed, 50, false) : api.flow(50);
                Cache::get().put_tracks(tracks);
                batch = prepare_tracks(tracks, fb2k::noAbort);
            } catch (const std::exception&) { }
            fb2k::inMainThread([profile, guid, batch, mix_seed] {
                pending = false;
                retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                if (Sessions::get().selected().key != profile.key || !batch.handles.get_count()) return;
                try {
                    auto playlists = playlist_manager_v5::get();
                    const auto flow = playlists->find_playlist_by_guid(guid);
                    t_size playing, item;
                    if (flow == pfc::infinite_size || playback_control::get()->get_stop_after_current() ||
                        !playlists->get_playing_item_location(&playing, &item) || playing != flow ||
                        item >= playlists->playlist_get_item_count(flow) ||
                        (playlists->playlist_lock_get_filter_mask(flow) & playlist_lock::filter_add)) return;
                    const auto current = playlists->playlist_get_item_handle(flow, item);
                    if (!current.is_valid() || !track_id_from_path(current->get_path())) return;
                    int64_t current_seed = 0;
                    if (mix_seed ? !playlists->playlist_get_property_int(flow, guid_mix_seed, current_seed) || current_seed != mix_seed
                                 : flow != playlists->find_playlist(deezer_flow_playlist)) return;
                    std::set<int64_t> known;
                    const auto count = playlists->playlist_get_item_count(flow);
                    for (size_t i = 0; i < count; ++i) known.insert(track_id_from_path(playlists->playlist_get_item_handle(flow, i)->get_path()));
                    metadb_handle_list fresh;
                    for (size_t i = 0; i < batch.handles.get_count() && fresh.get_count() < 20; ++i) {
                        if (known.insert(track_id_from_path(batch.handles[i]->get_path())).second) fresh.add_item(batch.handles[i]);
                    }
                    if (fresh.get_count()) {
                        if (batch.hints.is_valid()) batch.hints->on_done();
                        playlists->playlist_insert_items(flow, count, fresh, bit_array_false());
                    }
                } catch (const std::exception&) { }
            });
        });
    } catch (...) { pending = false; throw; }
}

class DeezerPrefetch : public play_callback_static {
public:
    unsigned get_flags() override { return flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_time; }
    void on_playback_new_track(metadb_handle_ptr track) override {
        const auto id = track.is_valid() ? track_id_from_path(track->get_path()) : 0;
        if (playing_deezer_) {
            finish_listen(false);
            gapless.cancel();
        }
        playing_deezer_ = id != 0;
        if (!playing_deezer_) return;
        try {
            if (listening_reports_enabled()) {
                const auto profile = Sessions::get().selected();
                const auto playlists = playlist_manager_v5::get();
                size_t playing, item;
                int64_t seed = 0;
                const bool radio = playlists->get_playing_item_location(&playing, &item) &&
                    (playing == playlists->find_playlist(deezer_flow_playlist) ||
                    (playlists->playlist_get_property_int(playing, guid_mix_seed, seed) && seed > 0));
                if (!profile.arl.empty()) listen_ = {id, profile.key,
                    static_cast<int64_t>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())),
                    track->get_length(), 0.0, 0.0, radio};
            }
            refill_radio();
        } catch (const std::exception&) { }
        prefetch_next();
    }
    void prefetch_next() {
        GaplessBuffer::Pending task;
        try {
            if (!playing_deezer_ || !prefetch_enabled.get() || playback_control::get()->get_stop_after_current())
                return gapless.cancel();
            auto playlists = playlist_manager::get();
            pfc::list_t<t_playback_queue_item> queue;
            playlists->queue_get_contents(queue);
            metadb_handle_ptr next;
            if (queue.get_count()) next = queue[0].m_handle;
            else {
                // Default order is the only order where the adjacent item is predictable.
                if (playlists->playback_order_get_active() != 0) return gapless.cancel();
                t_size playlist, item;
                if (!playlists->get_playing_item_location(&playlist, &item) ||
                    item + 1 >= playlists->playlist_get_item_count(playlist)) return gapless.cancel();
                next = playlists->playlist_get_item_handle(playlist, item + 1);
            }
            const auto id = next.is_valid() ? track_id_from_path(next->get_path()) : 0;
            if (!id) return gapless.cancel();
            const auto profile = Sessions::get().selected();
            if (profile.arl.empty()) return gapless.cancel();
            task = gapless.begin(id, profile.key);
            if (!task) return;
            fb2k::splitTask([task, profile] {
                try {
                    JobAbort aborter(task->job);
                    aborter.check();
                    auto decoder = open_track_decoder(task->id, profile, aborter);
                    // Reuse the decoder already opened for gapless playback. The catalog scan never opens one.
                    if (auto track = Cache::get().track(task->id)) {
                        file_info_impl info;
                        decoder->get_info(0, info, aborter);
                        const auto codec = info.info_get("codec");
                        if (codec && stricmp_utf8(codec, "FLAC") == 0) remember_decoder_audio(*track, info);
                    }
                    decoder->initialize(0, input_flag_playback, aborter);
                    GaplessBuffer::Chunks chunks;
                    for (double seconds = 0; seconds < 5.0;) {
                        aborter.check();
                        chunks.emplace_back();
                        if (!decoder->run(chunks.back(), aborter)) { chunks.pop_back(); break; }
                        const auto duration = chunks.back().get_duration();
                        if (!(duration > 0.0)) throw exception_io_data("Invalid Deezer audio chunk");
                        seconds += duration;
                        if (task->requested) break;
                    }
                    gapless.publish(task, std::move(decoder), std::move(chunks));
                } catch (const std::exception&) { gapless.fail(task); }
            });
        } catch (const std::exception&) {
            if (task) gapless.fail(task);
            else gapless.cancel();
        }
    }
    void on_playback_stop(playback_control::t_stop_reason reason) override {
        if (!playing_deezer_) return;
        finish_listen(reason == playback_control::stop_reason_eof);
        if (reason != playback_control::stop_reason_starting_another) {
            playing_deezer_ = false;
            gapless.cancel();
        }
    }
    void on_playback_starting(playback_control::t_track_command, bool) override {}
    void on_playback_seek(double position) override { listen_.position = position; }
    void on_playback_pause(bool) override {}
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {}
    void on_playback_time(double position) override {
        if (!playing_deezer_) return;
        try {
            if (listen_.id) {
                if (!listening_reports_enabled() || Sessions::get().selected().key != listen_.profile) listen_ = {};
                else {
                    const auto elapsed = position - listen_.position;
                    if (elapsed > 0 && elapsed <= listen_sample_interval_limit) listen_.seconds += elapsed;
                    listen_.position = position;
                }
            }
            refill_radio();
            prefetch_next();
        } catch (const std::exception&) { }
    }
    void on_volume_change(float) override {}
private:
    bool playing_deezer_ = false;
    struct Listen {
        int64_t id = 0;
        std::string profile;
        int64_t started = 0;
        double length = 0.0, position = 0.0, seconds = 0.0;
        bool radio = false;
    } listen_;

    void finish_listen(bool ended) {
        auto listen = std::exchange(listen_, {});
        if (!listen.id || listen.seconds < 1.0) return;
        try {
            if (!listening_reports_enabled()) return;
            auto profile = Sessions::get().selected();
            if (profile.key != listen.profile || profile.arl.empty()) return;
            const bool skipped = !ended && (listen.length <= 0 || listen.position < listen.length - 2.0);
            fb2k::splitTask([profile, listen, skipped] {
                try {
                    if (!listening_reports_enabled() || Sessions::get().selected().key != profile.key) return;
                    DeezerApi api; api.set_arl(profile.arl);
                    api.report_listen(listen.id, static_cast<int64_t>(listen.seconds), listen.started, listen.radio, skipped);
                } catch (const std::exception&) { }
            });
        } catch (const std::exception&) { }
    }

};
static play_callback_static_factory_t<DeezerPrefetch> prefetch_factory;

class DeezerQueueChange : public playback_queue_callback {
public:
    void on_changed(t_change_origin origin) override {
        // Automatic dequeue can happen before the decoder is claimed.
        if (origin != changed_playback_advance) prefetch_factory.get_static_instance().prefetch_next();
    }
};
static service_factory_single_t<DeezerQueueChange> queue_factory;

Track load_track(int64_t id, abort_callback& aborter) {
    aborter.check();
    if (auto cached = Cache::get().track(id)) return *cached;
    auto track = DeezerApi(aborter).track(id);
    if (track.id != id) throw exception_io_data("Deezer returned an invalid track");
    Cache::get().put_tracks({track});
    return Cache::get().track(id).value_or(track);
}

class DeezerInput : public input_stubs {
public:
    void open(file::ptr, const char* path, t_input_open_reason reason, abort_callback& aborter) {
        if (reason == input_open_info_write) throw exception_tagging_unsupported();
        const auto id = track_id_from_path(path);
        if (!id) throw exception_io_data("Invalid Deezer track URL");
        track_ = load_track(id, aborter);
        if (reason == input_open_decode) {
            auto profile = Sessions::get().selected();
            if (!gapless.take(id, profile.key, decoder_, buffered_, aborter)) {
                decoder_ = open_track_decoder(id, profile, aborter);
                // Prefetch resolves the song before load_track(), direct playback resolves it here.
                if (auto enriched = Cache::get().track(id)) track_ = std::move(*enriched);
            }
            decoder_->get_info(0, audio_info_, aborter);
            const char* codec = audio_info_.info_get("codec");
            if (!codec || stricmp_utf8(codec, "FLAC") != 0) throw exception_io_data("Deezer media decoder did not report FLAC");
            remember_decoder_audio(track_, audio_info_);
        }
    }
    void get_info(file_info& info, abort_callback& aborter) {
        aborter.check();
        track_to_info(track_, info, decoder_.is_valid() ? &audio_info_ : nullptr);
    }
    t_filestats2 get_stats2(unsigned, abort_callback& aborter) {
        aborter.check();
        t_filestats2 stats;
        stats.set_remote(); stats.set_readonly(true); stats.set_file();
        return stats;
    }
    void decode_initialize(unsigned flags, abort_callback& aborter) {
        aborter.check();
        if (!buffered_.empty() && (flags & input_flag_playback) &&
            !(flags & ~(input_flag_playback | input_flag_no_looping | input_flag_no_seeking))) return;
        buffered_.clear();
        decoder_->initialize(0, flags, aborter);
    }
    bool decode_run(audio_chunk& chunk, abort_callback& aborter) {
        aborter.check();
        if (buffered_.empty()) return decoder_->run(chunk, aborter);
        chunk.copy(buffered_.front());
        buffered_.pop_front();
        return true;
    }
    void decode_seek(double seconds, abort_callback& aborter) {
        decoder_->seek(seconds, aborter);
        buffered_.clear();
    }
    bool decode_can_seek() { return decoder_.is_valid() && decoder_->can_seek(); }
    void retag(const file_info&, abort_callback&) { throw exception_tagging_unsupported(); }
    void remove_tags(abort_callback&) { throw exception_tagging_unsupported(); }
    static bool g_is_our_content_type(const char*) { return false; }
    static bool g_is_our_path(const char* path, const char*) { return track_id_from_path(path) > 0; }
    static const char* g_get_name() { return "Deezer native FLAC"; }
    static GUID g_get_guid() { return guid_input; }
    static GUID g_get_preferences_guid() { return guid_preferences; }
private:
    Track track_;
    input_decoder::ptr decoder_;
    std::deque<audio_chunk_impl> buffered_;
    file_info_impl audio_info_;
};
static input_singletrack_factory_t<DeezerInput> input_factory;

class DeezerArtwork : public album_art_extractor_instance_v2 {
public:
    explicit DeezerArtwork(Track track) : track_(std::move(track)) {}
    album_art_data::ptr query(const GUID& what, abort_callback& aborter) override {
        DeezerApi api(aborter);
        const auto& url = image_url(what, aborter);
        std::vector<uint8_t> data;
        try { data = api.download_image(url); }
        catch (const exception_io_data&) {
            const auto previous = url;
            refresh(aborter);
            const auto& replacement = image_url(what, aborter);
            if (replacement == previous) throw;
            data = api.download_image(replacement);
        }
        if (data.empty()) throw exception_album_art_not_found();
        return album_art_data_impl::g_create(data.data(), data.size());
    }
    album_art_path_list::ptr query_paths(const GUID& what, abort_callback& aborter) override {
        const auto url = bytes(image_url(what, aborter));
        return new service_impl_t<album_art_path_list_impl>(url.c_str());
    }
private:
    void refresh(abort_callback& aborter) {
        if (refreshed_) return;
        refreshed_ = true;
        auto fresh = DeezerApi(aborter).track(track_.id);
        if (fresh.id != track_.id) return;
        Cache::get().put_tracks({fresh});
        if (!fresh.cover_url.empty()) track_.cover_url = std::move(fresh.cover_url);
        if (!fresh.artist_picture.empty()) track_.artist_picture = std::move(fresh.artist_picture);
    }
    const std::u8string& image_url(const GUID& what, abort_callback& aborter) {
        aborter.check();
        if (what != album_art_ids::cover_front && what != album_art_ids::artist)
            throw exception_album_art_not_found();
        const auto& url = what == album_art_ids::cover_front ? track_.cover_url : track_.artist_picture;
        if (url.empty()) refresh(aborter);
        if (url.empty()) throw exception_album_art_not_found();
        return url;
    }
    Track track_;
    bool refreshed_ = false;
};

album_art_extractor_instance_v2::ptr open_deezer_artwork(const char* path, abort_callback& aborter) {
    const auto id = track_id_from_path(path);
    if (!id) throw exception_album_art_not_found();
    return new service_impl_t<DeezerArtwork>(load_track(id, aborter));
}

class DeezerArtworkEntry : public album_art_extractor_v2 {
public:
    bool is_our_path(const char* path, const char*) override { return track_id_from_path(path) > 0; }
    GUID get_guid() override { return guid_input; }
    album_art_extractor_instance::ptr open(file::ptr, const char* path, abort_callback& aborter) override {
        return open_deezer_artwork(path, aborter);
    }
};
static service_factory_single_t<DeezerArtworkEntry> artwork_factory;

// The artwork manager skips embedded extraction for remote tracks.
class DeezerArtworkFallback : public album_art_fallback {
public:
    album_art_extractor_instance_v2::ptr open(metadb_handle_list_cref items,
        const pfc::list_base_const_t<GUID>& ids, abort_callback& aborter) override {
        if (items.get_count() && items[0].is_valid()) {
            for (size_t i = 0; i < ids.get_count(); ++i) {
                if (ids[i] == album_art_ids::cover_front || ids[i] == album_art_ids::artist)
                    return open_deezer_artwork(items[0]->get_path(), aborter);
            }
        }
        // The manager expects a not-found exception, not an empty extractor.
        throw exception_album_art_not_found();
    }
};
static service_factory_single_t<DeezerArtworkFallback> artwork_fallback_factory;

class DeezerFile : public file_v2 {
public:
    explicit DeezerFile(const char* path) : path_(path ? path : "") {}
    t_size read(void*, t_size, abort_callback& aborter) override { aborter.check(); return 0; }
    void write(const void*, t_size, abort_callback&) override { throw exception_io_denied(); }
    t_filesize get_size(abort_callback& aborter) override { aborter.check(); return 0; }
    t_filesize get_position(abort_callback& aborter) override { aborter.check(); return 0; }
    void resize(t_filesize, abort_callback&) override { throw exception_io_denied(); }
    void seek(t_filesize, abort_callback&) override { throw exception_io_seek_out_of_range(); }
    bool can_seek() override { return false; }
    bool get_content_type(pfc::string_base&) override { return false; }
    void reopen(abort_callback& aborter) override { aborter.check(); }
    bool is_remote() override { return true; }
    t_filestats2 get_stats2(uint32_t, abort_callback& aborter) override {
        aborter.check();
        t_filestats2 stats;
        stats.set_remote();
        stats.set_readonly(true);
        stats.set_file();
        return stats;
    }
    const char* get_path() { return path_.c_str(); }
private:
    pfc::string8 path_;
};

class DeezerFilesystem : public filesystem {
public:
    bool is_our_path(const char* path) override { return track_id_from_path(path) > 0; }
    bool get_canonical_path(const char* path, pfc::string_base& out) override {
        auto id = track_id_from_path(path);
        if (!id) return false;
        out = make_track_path(id); return true;
    }
    bool get_display_path(const char* path, pfc::string_base& out) override {
        if (!is_our_path(path)) return false;
        out = path; return true;
    }
    bool is_remote(const char*) override { return true; }
    void get_stats(const char* path, t_filestats& stats, bool& writable, abort_callback& aborter) override {
        aborter.check();
        if (!track_id_from_path(path)) throw exception_io_not_found();
        stats = filestats_invalid; writable = false;
    }
    void open(file::ptr& out, const char* path, t_open_mode mode, abort_callback& aborter) override {
        aborter.check();
        if (mode != open_mode_read) throw exception_io_denied();
        if (!track_id_from_path(path)) throw exception_io_not_found();
        out = new service_impl_t<DeezerFile>(path);
    }
    void remove(const char*, abort_callback&) override { throw exception_io_denied(); }
    void move(const char*, const char*, abort_callback&) override { throw exception_io_denied(); }
    void create_directory(const char*, abort_callback&) override { throw exception_io_denied(); }
    void list_directory(const char*, directory_callback&, abort_callback&) override { throw exception_io_not_found(); }
    bool supports_content_types() override { return false; }
};
static service_factory_single_t<DeezerFilesystem> filesystem_factory;
} // namespace
} // namespace foodeez
