#pragma once
#include "foodeez.h"
#include <filesystem>

namespace foodeez {

struct Profile {
    std::string key;
    std::u8string name;
    std::u8string arl;
};

inline bool result_matches_profile(bool search, const Profile& selected, const Profile& requested) {
    return search || selected.key == requested.key;
}

class Sessions {
public:
    static Sessions& get();
    void initialize(const std::filesystem::path& directory);
    std::vector<Profile> profiles() const;
    Profile selected() const;
    void save(std::vector<Profile> profiles, std::string selected);
    uint64_t revision() const;
private:
    mutable std::mutex mutex_;
    std::filesystem::path path_;
    std::vector<Profile> profiles_;
    std::string selected_;
    uint64_t revision_ = 0;
};

class Cache {
public:
    explicit Cache(const std::filesystem::path& path);
    ~Cache();
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;
    static Cache& get();
    static void initialize(const std::filesystem::path& directory);
    static void shutdown();
    std::optional<Track> track(int64_t id);
    void put_tracks(const TrackList& tracks);
    void put_view(const std::string& scope, const std::string& key, const TrackList& tracks);
    std::optional<TrackList> view(const std::string& scope, const std::string& key);
    void put_json(const std::string& key, const json& value);
    std::optional<json> get_json(const std::string& key);
    void put_image(const std::string& url, const std::vector<uint8_t>& data);
    std::vector<uint8_t> image(const std::string& url);
private:
    void exec(const char* sql);
    void put_tracks_locked(const TrackList& tracks);
    sqlite3* db_ = nullptr;
    std::recursive_mutex mutex_;
};

std::string new_profile_key();

} // namespace foodeez
