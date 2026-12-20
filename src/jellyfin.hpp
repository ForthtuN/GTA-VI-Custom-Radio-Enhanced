// jellyfin.hpp  --  music from a Jellyfin server on the Custom station (no game code here).
//
// The server's whole music library, a shuffled selection of it and its music playlists become music sources
// on Custom. Their songs are downloaded as they come up into cache\jellyfin and play like local files (see
// server_music.hpp). Songs in a format the mod can't decode are converted to MP3 by the server.
#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "server_music.hpp"

namespace fm {

struct JellyfinConfig {
    bool enabled = true;    // the in-game Jellyfin switch: off keeps the rest
    std::wstring dir;       // plugins\gta6-custom-radio (songs are kept in cache\jellyfin)
    std::string server;     // e.g. http://192.168.1.20:8096, without a slash at the end
    std::string username;   // none of these three is ever written to the log
    std::string password;   // may be empty: Jellyfin users can have no password
    std::string api_key;    // instead of the password (Dashboard > API Keys); username still picks the user
    bool library = true;    // a source with all the music
    bool shuffle = true;    // a source with a random selection
    std::vector<std::string> playlists = {"*"};   // by name; "*" = every music playlist
    int max_bitrate = 0;    // kbit/s; songs above it are converted to MP3 (0 = as they are on the server)
    int cache_mb = 2048;    // song cache size limit
    int retry_s = 30;       // between tries when the server doesn't answer (not in jellyfin.ini)
    int relogin_s = 60;     // a token refused sooner after its login isn't renewed (not in jellyfin.ini)
    bool on() const { return enabled && !server.empty() && !username.empty(); }
};

extern const char kDefaultJellyfinIni[];
JellyfinConfig jellyfin_parse(const std::string& ini);   // the text of jellyfin.ini

struct JellyfinSource {
    enum Kind { library, shuffle, playlist, all_playlists } kind;
    std::string name;       // shown on Custom
    std::string key;        // library, shuffle: the key on_list gives; empty for playlists
};
std::vector<JellyfinSource> jellyfin_sources(const JellyfinConfig& cfg);

// on_list(index, name, tracks, key) runs on Jellyfin's thread: index = the entry of `wanted` it answers, or -1
// for a playlist found through "*" (a new source to add); key = what stays the same when a playlist is
// renamed ("playlist:<the server's id>"). An empty list = there's nothing to play, or the server refused the
// login.
void jellyfin_start(LogFn log, const JellyfinConfig& cfg, std::vector<JellyfinSource> wanted,
                    std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list);
void jellyfin_stop();

// Jellyfin songs share YouTube's track list type; their ids start with "jellyfin-".
SongCache& jellyfin_songs();

// The Authorization header every request carries (token empty before the login).
std::string jellyfin_authorization(const std::string& device_id, const std::string& token);

// How the connection is going, for the in-game settings ("Connected ...", "Wrong username or password ...").
// Empty before jellyfin_start. Never holds the password, API key or token.
std::string jellyfin_status();

// The in-game settings' view of jellyfin.ini. Their keys are "jellyfin" (enabled=), "jellyfin_server",
// "jellyfin_username", "jellyfin_password", "jellyfin_api_key", "jellyfin_library", "jellyfin_shuffle",
// "jellyfin_playlists" (1 = every music playlist, playlist=*), "jellyfin_max_bitrate" and "jellyfin_cache_mb".
// jellyfin_menu_values: the values the plugin goes by, as the settings show them; a key the file leaves out
// is left out. jellyfin_menu_edit: the file with one of them changed, its other lines kept as they are.
std::map<std::string, std::string> jellyfin_menu_values(const std::string& ini);
std::string jellyfin_menu_edit(const std::string& ini, const std::string& menu_key, const std::string& value);

} // namespace fm
