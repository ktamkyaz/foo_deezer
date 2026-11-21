#include "native_services.h"
#include "storage.h"
#include "playback.h"
#include "deezer_stream.h"
#include <SDK/album_art_helpers.h>

namespace foodeez {

NativeTracks prepare_tracks(const TrackList& tracks, abort_callback& aborter) {
    NativeTracks result;
    result.hints = metadb_hint_list::create();
    for (const auto& track : tracks) {
        aborter.check();
        if (track.id <= 0) continue;
        metadb_handle_ptr handle;
        metadb::get()->handle_create(handle, make_playable_location(make_track_path(track.id), 0));
        file_info_impl info;
        track_to_info(track, info);
        result.hints->add_hint(handle, info, filestats_invalid, true);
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
    t_size playing = pfc::infinite_size;
    t_size playing_item = pfc::infinite_size;
    if (replace && manager->get_playing_item_location(&playing, &playing_item) && playing == playlist)
        throw exception_io_data("Stop playback from this playlist before refreshing it");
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
Track load_track(int64_t id, abort_callback& aborter) {
    aborter.check();
    if (auto cached = Cache::get().track(id)) return *cached;
    DeezerApi api(aborter);
    api.set_arl(Sessions::get().selected().arl);
    auto track = api.track(id);
    if (track.id != id) throw exception_io_data("Deezer returned an invalid track");
    Cache::get().put_tracks({track});
    return track;
}

class DeezerInput : public input_stubs {
public:
    void open(file::ptr, const char* path, t_input_open_reason reason, abort_callback& aborter) {
        if (reason == input_open_info_write) throw exception_tagging_unsupported();
        const auto id = track_id_from_path(path);
        if (!id) throw exception_io_data("Invalid Deezer track URL");
        track_ = load_track(id, aborter);
        if (reason == input_open_decode) {
            DeezerApi api(aborter);
            api.set_arl(Sessions::get().selected().arl);
            auto stream = PlaybackProvider::get().resolve({id}, api, aborter);
            auto file = open_deezer_flac(stream, aborter);
            input_entry::g_open_for_decoding(decoder_, file, "deezer-media.flac", aborter);
            decoder_->get_info(0, audio_info_, aborter);
            const char* codec = audio_info_.info_get("codec");
            if (!codec || stricmp_utf8(codec, "FLAC") != 0) throw exception_io_data("Deezer media decoder did not report FLAC");
        }
    }
    void get_info(file_info& info, abort_callback& aborter) {
        aborter.check(); track_to_info(track_, info);
        if (decoder_.is_valid()) {
            for (t_size i = 0; i < audio_info_.info_get_count(); ++i)
                info.info_set(audio_info_.info_enum_name(i), audio_info_.info_enum_value(i));
        }
    }
    t_filestats2 get_stats2(unsigned, abort_callback& aborter) {
        aborter.check();
        t_filestats2 stats;
        stats.set_remote(); stats.set_readonly(true); stats.set_file();
        return stats;
    }
    void decode_initialize(unsigned flags, abort_callback& aborter) { decoder_->initialize(0, flags, aborter); }
    bool decode_run(audio_chunk& chunk, abort_callback& aborter) { return decoder_->run(chunk, aborter); }
    void decode_seek(double seconds, abort_callback& aborter) { decoder_->seek(seconds, aborter); }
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
class DeezerArtworkEntry : public album_art_extractor_v2 {
public:
    bool is_our_path(const char* path, const char*) override { return track_id_from_path(path) > 0; }
    GUID get_guid() override { return guid_input; }
    album_art_extractor_instance::ptr open(file::ptr, const char* path, abort_callback& aborter) override {
        auto id = track_id_from_path(path);
        if (!id) throw exception_album_art_not_found();
        return new service_impl_t<DeezerArtwork>(load_track(id, aborter));
    }
};
static service_factory_single_t<DeezerArtworkEntry> artwork_factory;

class DeezerArtworkFallback : public album_art_fallback {
public:
    album_art_extractor_instance_v2::ptr open(metadb_handle_list_cref items,
        const pfc::list_base_const_t<GUID>& ids, abort_callback& aborter) override {
        bool supported = false;
        for (size_t i = 0; i < ids.get_count(); ++i)
            supported |= ids[i] == album_art_ids::cover_front || ids[i] == album_art_ids::artist;
        if (supported && items.get_count()) {
            aborter.check();
            const auto id = track_id_from_path(items[0]->get_path());
            if (id) return new service_impl_t<DeezerArtwork>(load_track(id, aborter));
        }
        return nullptr;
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
    bool is_our_path(const char* path) override { return path && std::string_view(path).starts_with(kTrackScheme); }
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
