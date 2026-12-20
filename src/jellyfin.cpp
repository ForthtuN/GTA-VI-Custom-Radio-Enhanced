// jellyfin.cpp  --  music from a Jellyfin server (see jellyfin.hpp).
//
// Jellyfin's web API (api.jellyfin.org), as its own apps use it, answers as JSON:
//   GET  /System/Info/Public               is the server there, and is it Jellyfin? (no login needed)
//   POST /Users/AuthenticateByName         the login: a token and the user's id
//   GET  /Users                            with an API key instead: the users, to find the one in jellyfin.ini
//   GET  /Items?IncludeItemTypes=Audio     every song, in pages (SortBy=Random: a random selection)
//   GET  /Items?IncludeItemTypes=Playlist  the playlists
//   GET  /Playlists/<id>/Items             a playlist's songs, in pages
//   GET  /Audio/<id>/stream?static=true    a song as it is on the server
//   GET  /Audio/<id>/stream.mp3            the song converted to MP3
// Every request carries the token in an "Authorization: MediaBrowser ..." header, the way Jellyfin 10.7 and
// later take it (Jellyfin 12 takes no other way by default). It is never put in an address.
//
// Nothing of the login (user name, password, API key, token) goes to the log.
#include "jellyfin.hpp"
#include "json_lite.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace fm {

const char kDefaultJellyfinIni[] =
    "# GTA6 Custom Radio - Jellyfin\n"
    "#\n"
    "# Plays the music on your Jellyfin server on the Custom station. Fill in server=, username= and\n"
    "# password= below, then restart the game. Lines starting with # or ; are ignored.\n"
    "# The same settings are in the game: Custom Radio Settings > Sources > Jellyfin.\n"
    "# Its sources are on the radio wheel: switch to them with Next source (Page Down, X or Square).\n"
    "#\n"
    "# enabled: 0 turns Jellyfin off and keeps everything below for later.\n"
    "# server: the address you open Jellyfin at in a browser, with its port, e.g. http://192.168.1.20:8096\n"
    "#   Outside your home network use https://. The certificate must be one that Windows trusts.\n"
    "# username, password: your Jellyfin user. Leave password= empty for a user without a password.\n"
    "#   The password is sent to the server only to log in, and never written to the log. But it can be\n"
    "#   read here: keep this file to yourself. If it begins or ends with a space, put it in \"quotes\".\n"
    "#   Jellyfin locks an account after a few wrong passwords: after one, the mod stops trying.\n"
    "# api_key: instead of the password, an API key (Dashboard > API Keys). username= still says whose\n"
    "#   music and playlists to play.\n"
    "\n"
    "enabled=1\n"
    "server=\n"
    "username=\n"
    "password=\n"
    "api_key=\n"
    "\n"
    "# What to add to Custom. library: all the music. shuffle: 500 random songs, new ones at every start.\n"
    "library=1\n"
    "shuffle=1\n"
    "# playlist: * for every music playlist, or the name of one. For more, add a playlist= line for each.\n"
    "# Empty for none.\n"
    "playlist=*\n"
    "\n"
    "# max_bitrate: songs above this many kbit/s are converted to MP3 by the server (32 to 320).\n"
    "# 0 plays them as they are. Formats the mod can't play (like Opus) are always converted.\n"
    "max_bitrate=0\n"
    "# Songs are downloaded as they come up and kept in cache\\jellyfin, up to cache_mb MB.\n"
    "cache_mb=2048\n";

namespace {

using json::Json;
using json::JsonParser;
using server::lower;
using server::url_encode;
using server::widen;
using OnList = std::function<void(int, std::string, std::vector<YtTrack>, std::string)>;

constexpr int kPage = 500;             // songs asked for at once
constexpr size_t kMaxSongs = 100000;   // of a library

LogFn g_log = nullptr;
JellyfinConfig g_cfg;
std::atomic<bool> g_quit{false};
std::thread g_lister;
std::string g_device;   // the DeviceId: the same for this PC, server and user at every start

// The login, used by the lister and by the song cache's thread.
std::mutex g_login_mu;                // one login at a time
std::mutex g_mu;                      // g_token, g_user, g_login_ms, g_info
std::string g_token, g_user;          // g_user empty = not logged in yet
ULONGLONG g_login_ms = 0;             // when the token was had
std::atomic<bool> g_refused{false};   // the server refused the login: no more tries until the game restarts

// A song as the server lists it.
struct Song {
    std::string id;       // the server's
    std::string ext;      // ".mp3", ".flac", ... ; empty = have the server convert it to MP3
    std::string title, artist;
    double duration = 0;
};

// What a track id stands for, to download it.
struct Info {
    std::string id;       // the server's
    std::string ext;
    std::string title;    // for the log
};
std::map<std::string, Info> g_info;   // by track id

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string md5(const std::string& s)
{
    unsigned char h[16];
    if (BCryptHash(BCRYPT_MD5_ALG_HANDLE, nullptr, 0, (PUCHAR)s.data(), (ULONG)s.size(), h, sizeof h) < 0) return {};
    std::string out;
    char b[3];
    for (const unsigned char c : h) { snprintf(b, sizeof b, "%02x", c); out += b; }
    return out;
}

// The address as it is used and logged: with http:// or https://, and nothing but the host, port and path.
// The address of Jellyfin's web pages (".../web/#/home") works too.
std::string clean_server(std::string s)
{
    if (s.empty()) return s;
    if (s.find("://") == std::string::npos) s = "http://" + s;
    s = s.substr(0, s.find_first_of("?#"));
    const size_t host = s.find("://") + 3;
    const size_t at = s.substr(0, s.find('/', host)).rfind('@');
    if (at != std::string::npos && at >= host) s.erase(host, at + 1 - host);   // a login in the address
    const auto strip = [&] { while (s.size() > host && s.back() == '/') s.pop_back(); };
    const auto cut = [&](const char* end) {
        const size_t n = strlen(end);
        if (s.size() > host + n && lower(s.substr(s.size() - n)) == end) s.resize(s.size() - n);
    };
    cut("/index.html");
    strip();
    cut("/web");
    strip();
    return s.size() > host ? s : std::string();
}

std::string quote(const std::string& s)
{
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", (unsigned char)c); o += b; }
        else o += c;
    }
    return o + "\"";
}

// A request to the server: the answer into *body, or (file set) into that file. post: a JSON body to POST.
unsigned long http(const std::string& path, std::string* body, const std::wstring& file = {}, const std::string& token = {},
                   const std::string& post = {})
{
    server::Get get;
    get.url = g_cfg.server + path;
    get.agent = L"GTA6CustomRadio-Jellyfin/1.0";
    get.headers = L"Authorization: " + widen(jellyfin_authorization(g_device, token)) + L"\r\n";
    if (!post.empty()) {
        get.verb = L"POST";
        get.data = post;
        get.headers += L"Content-Type: application/json\r\n";
    }
    if (!file.empty()) get.accept = L"*/*";
    get.receive_ms = file.empty() ? 30000 : 60000;   // converting a song can take a moment to start
    get.quit = &g_quit;
    return server::http_get(get, body, file);
}

void wait_s(int s)
{
    for (int i = 0; i < s * 10 && !g_quit; ++i) Sleep(100);
}

// A string or a number in the JSON, as text.
std::string text(const Json& j, const char* k)
{
    const Json* v = j.get(k);
    if (!v) return {};
    if (v->kind == Json::Str) return v->str;
    if (v->kind == Json::Num) { char b[32]; snprintf(b, sizeof b, "%.15g", v->num); return b; }
    return {};
}

std::string token_now()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_token;
}

std::string user_now()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_user;
}

enum class Reply {
    ok,
    error,         // the server won't or can't: asking again gives the same
    refused,       // the login
    unreachable,   // no answer (now)
};

// A step that can go wrong, and why: for the log, and in a few words for the in-game settings.
struct Step {
    Reply reply = Reply::ok;
    std::string why, say;
};

std::string no_answer(unsigned long http)
{
    if (http) return "the server answered HTTP " + std::to_string(http) + ": check server= in jellyfin.ini";
    return "no answer (is Jellyfin running? is the address right? for https, does Windows trust its certificate?)";
}
std::string no_answer_say(unsigned long http)
{
    if (http) return "The server answered HTTP " + std::to_string(http) + ". Check Server.";
    return "No answer from the server. Is Jellyfin running, and is Server right?";
}
const char kNotJellyfin[] = "what answers there isn't a Jellyfin server: check server= in jellyfin.ini";
const char kNotJellyfinSay[] = "What answers at Server isn't Jellyfin. Check Server.";

// What the in-game settings show (jellyfin_status).
std::mutex g_status_mu;
std::string g_status;
void set_status(std::string s)
{
    std::lock_guard<std::mutex> lk(g_status_mu);
    g_status = std::move(s);
}

// Logs in with the password, or with an API key finds the user. Holds g_login_mu.
Step login()
{
    std::string token, user, body;
    if (!g_cfg.api_key.empty()) {
        const unsigned long st = http("/Users", &body, {}, g_cfg.api_key);
        if (st == 401 || st == 403)
            return {Reply::refused, "the server refused the API key: check api_key= in jellyfin.ini", "The server refused the API key."};
        if (st != 200) return {Reply::unreachable, no_answer(st), no_answer_say(st)};
        Json root;
        JsonParser ps{body.data(), body.data() + body.size()};
        if (!ps.value(root) || root.kind != Json::Arr) return {Reply::unreachable, kNotJellyfin, kNotJellyfinSay};
        for (const Json& u : root.arr)
            if (u.kind == Json::Obj && lower(u.s("Name")) == lower(g_cfg.username)) user = text(u, "Id");
        if (user.empty())
            return {Reply::refused, "the server has no user with the name in username=: check jellyfin.ini",
                    "The server has no user with this Username."};
        token = g_cfg.api_key;
    } else {
        const unsigned long st = http("/Users/AuthenticateByName", &body, {}, {},
                                      "{\"Username\":" + quote(g_cfg.username) + ",\"Pw\":" + quote(g_cfg.password) + "}");
        if (st == 401 || st == 403)
            return {Reply::refused, "wrong username or password, or the account is disabled or locked: check jellyfin.ini",
                    "Wrong username or password, or the account is disabled or locked."};
        if (st != 200) return {Reply::unreachable, no_answer(st), no_answer_say(st)};
        Json root;
        JsonParser ps{body.data(), body.data() + body.size()};
        const Json* u = ps.value(root) && root.kind == Json::Obj ? root.get("User") : nullptr;
        token = root.s("AccessToken");
        user = u && u->kind == Json::Obj ? text(*u, "Id") : std::string();
        if (token.empty() || user.empty()) return {Reply::unreachable, kNotJellyfin, kNotJellyfinSay};
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_token = token;
    g_user = user;
    g_login_ms = GetTickCount64();
    return {};
}

// After the server refused a token (signed out in Jellyfin's dashboard, say): logs in again, unless another
// thread did meanwhile. False = there's no login to be had.
bool relogin(const std::string& refused_token)
{
    std::lock_guard<std::mutex> one(g_login_mu);
    if (g_refused || g_quit) return false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_token != refused_token) return true;   // logged in again meanwhile
        // Refused this soon after a login: the login isn't the problem, and logging in again won't help.
        if (!g_cfg.api_key.empty() || GetTickCount64() - g_login_ms < (ULONGLONG)g_cfg.relogin_s * 1000) return false;
    }
    const Step s = login();
    if (s.reply == Reply::refused) {
        L("jellyfin: %s; off until the game restarts", s.why.c_str());
        set_status(s.say + " Fix it, then restart the game.");
        g_refused = true;
    }
    return s.reply == Reply::ok;
}

struct Answer {
    Reply reply = Reply::unreachable;
    unsigned long http = 0;
    Json root;
    const Json* get(const char* k) const { return root.kind == Json::Obj ? root.get(k) : nullptr; }
};

// GET with the login; the answer as JSON.
void call(Answer& a, const std::string& path, int tries = 3)
{
    bool relogged = false;
    while (tries-- > 0 && !g_quit) {
        a = Answer{};
        const std::string token = token_now();
        std::string body;
        a.http = http(path, &body, {}, token);
        if (a.http == 401) {
            if (!relogged && relogin(token)) { relogged = true; ++tries; continue; }
            a.reply = Reply::refused;
            return;
        }
        if (a.http == 200) {
            JsonParser ps{body.data(), body.data() + body.size()};
            a.reply = ps.value(a.root) && (a.root.kind == Json::Obj || a.root.kind == Json::Arr) ? Reply::ok : Reply::error;
            return;
        }
        if (a.http >= 400 && a.http < 500 && a.http != 408 && a.http != 429) { a.reply = Reply::error; return; }
        if (tries > 0) wait_s(2);   // no answer, or the server has trouble: maybe just for a moment
    }
}

// What the mod's own decoders play, by the song's container and codec; empty = convert to MP3. kbps: the
// song's bitrate (0 = unknown).
std::string extension_for(const Json& item, int& kbps)
{
    const Json* source = nullptr;
    if (const Json* ms = item.get("MediaSources"); ms && ms->kind == Json::Arr && !ms->arr.empty() && ms->arr[0].kind == Json::Obj)
        source = &ms->arr[0];
    std::string container = lower(source ? source->s("Container") : std::string());
    if (container.empty()) container = lower(item.s("Container"));
    const Json* streams = source ? source->get("MediaStreams") : nullptr;
    if (!streams) streams = item.get("MediaStreams");
    std::string codec;
    double channels = 0, rate = source ? source->n("Bitrate") : 0;
    if (streams && streams->kind == Json::Arr)
        for (const Json& st : streams->arr)
            if (st.kind == Json::Obj && st.s("Type") == "Audio") {
                codec = lower(st.s("Codec"));
                channels = st.n("Channels");
                if (rate <= 0) rate = st.n("BitRate");
                break;
            }
    kbps = rate > 0 ? (int)(rate / 1000 + 0.5) : 0;
    if (channels > 2) return {};   // surround: the server mixes it to stereo MP3
    // The container can be a list of names ("mov,mp4,m4a"): any one the mod plays.
    for (size_t at = 0; at < container.size();) {
        size_t comma = container.find(',', at);
        if (comma == std::string::npos) comma = container.size();
        const std::string c = trim(container.substr(at, comma - at));
        at = comma + 1;
        if (c == "ogg" || c == "oga") return codec.empty() || codec == "vorbis" ? ".ogg" : "";   // not Opus
        if (c == "m4a" || c == "mp4" || c == "m4b" || c == "mov")
            return codec.empty() || codec == "aac" || codec == "alac" ? ".m4a" : "";
        if (c == "asf") return ".wma";
        for (const char* e : {"mp3", "flac", "wav", "aac", "wma"})
            if (c == e) return "." + c;
    }
    return {};
}

// The songs in a list of items; others (videos in a playlist) are left out.
std::vector<Song> songs_from(const Json* items)
{
    std::vector<Song> out;
    if (!items || items->kind != Json::Arr) return out;
    for (const Json& it : items->arr) {
        if (it.kind != Json::Obj) continue;
        const std::string type = it.s("Type");
        if (!type.empty() && type != "Audio") continue;
        Song s;
        s.id = text(it, "Id");
        if (s.id.empty()) continue;
        s.title = text(it, "Name");
        if (const Json* artists = it.get("Artists"); artists && artists->kind == Json::Arr)
            for (const Json& a : artists->arr)
                if (a.kind == Json::Str && !a.str.empty()) s.artist += (s.artist.empty() ? "" : ", ") + a.str;
        if (s.artist.empty()) s.artist = text(it, "AlbumArtist");
        s.duration = it.n("RunTimeTicks") / 1e7;
        int kbps = 0;
        s.ext = extension_for(it, kbps);
        if (g_cfg.max_bitrate && (kbps <= 0 || kbps > g_cfg.max_bitrate)) s.ext.clear();
        out.push_back(std::move(s));
    }
    return out;
}

// The songs as Custom plays them; each one's server id is kept for downloading it.
std::vector<YtTrack> tracks_for(const std::vector<Song>& songs)
{
    std::vector<YtTrack> out;
    out.reserve(songs.size());
    std::lock_guard<std::mutex> lk(g_mu);
    for (const Song& s : songs) {
        // The id's hash is the file's name in the cache: another server or bitrate is another file.
        const std::string hash = md5(g_cfg.server + "\n" + s.id + "\n" +
                                     (s.ext.empty() ? "mp3 " + std::to_string(g_cfg.max_bitrate) : "raw"));
        if (hash.empty()) continue;
        YtTrack t;
        t.id = "jellyfin-" + hash;
        t.title = s.title;
        t.artist = s.artist;
        t.duration = s.duration;
        g_info[t.id] = Info{s.id, s.ext, s.artist.empty() ? s.title : s.artist + " - " + s.title};
        out.push_back(std::move(t));
    }
    return out;
}

const char kSongFields[] = "&Fields=MediaSources&EnableImages=false&EnableUserData=false";

// Every page of a list of items: its songs into `all`. path ends with its query.
Reply pages(const std::string& path, std::vector<Song>& all)
{
    std::set<std::string> seen;   // every item, songs or not
    for (int start = 0; !g_quit;) {
        Answer a;
        call(a, path + "&StartIndex=" + std::to_string(start) + "&Limit=" + std::to_string(kPage));
        if (a.reply != Reply::ok) return a.reply;
        const Json* items = a.get("Items");
        const size_t n = items && items->kind == Json::Arr ? items->arr.size() : 0;
        bool fresh = false;
        for (size_t i = 0; i < n; ++i)
            if (items->arr[i].kind == Json::Obj && seen.insert(text(items->arr[i], "Id")).second) fresh = true;
        for (Song& s : songs_from(items))
            if (all.size() < kMaxSongs) all.push_back(std::move(s));
        start += (int)n;
        const double total = a.root.n("TotalRecordCount");
        // Done: nothing (new) in the page, all of it there, or a short page from a server that doesn't count.
        if (!n || !fresh || all.size() >= kMaxSongs || (total > 0 ? start >= total : n < (size_t)kPage)) return Reply::ok;
    }
    return Reply::unreachable;
}

Reply library_songs(std::vector<Song>& all)
{
    return pages("/Items?userId=" + url_encode(user_now()) +
                     "&IncludeItemTypes=Audio&Recursive=true&SortBy=AlbumArtist,Album,ParentIndexNumber,IndexNumber,SortName"
                     "&SortOrder=Ascending" + kSongFields,
                 all);
}

Reply shuffled_songs(std::vector<Song>& all)
{
    Answer a;
    call(a, "/Items?userId=" + url_encode(user_now()) + "&IncludeItemTypes=Audio&Recursive=true&SortBy=Random&Limit=" +
                std::to_string(kPage) + kSongFields);
    all = songs_from(a.get("Items"));
    return a.reply;
}

struct Playlist { std::string name, id; };

Reply playlists(std::vector<Playlist>& out)
{
    Answer a;
    call(a, "/Items?userId=" + url_encode(user_now()) +
                "&IncludeItemTypes=Playlist&Recursive=true&SortBy=SortName&EnableImages=false&EnableUserData=false");
    if (const Json* items = a.get("Items"); items && items->kind == Json::Arr)
        for (const Json& p : items->arr) {
            if (p.kind != Json::Obj || text(p, "Id").empty()) continue;
            const std::string media = p.s("MediaType");   // music playlists: "Audio" (empty or "Unknown" when empty)
            if (media == "Video" || media == "Photo" || media == "Book") continue;
            out.push_back({text(p, "Name"), text(p, "Id")});
        }
    return a.reply;
}

Reply playlist_songs(const Playlist& p, std::vector<Song>& all)
{
    return pages("/Playlists/" + url_encode(p.id) + "/Items?userId=" + url_encode(user_now()) + kSongFields, all);
}

// One round over the sources still to be read. Those that couldn't be read for now stay in `todo`.
Reply read_sources(std::vector<int>& todo, const std::vector<JellyfinSource>& wanted, std::set<std::string>& added,
                   const OnList& on_list)
{
    std::set<std::string> named;   // playlists asked for by name: "*" leaves them out
    for (const JellyfinSource& w : wanted)
        if (w.kind == JellyfinSource::playlist) named.insert(lower(w.name));

    Reply lists_reply = Reply::ok;
    std::vector<Playlist> lists;
    std::vector<int> later;
    bool lists_read = false;
    for (const int i : todo) {
        const JellyfinSource& w = wanted[i];
        std::vector<Song> songs;
        std::string key = w.key;
        Reply r = Reply::ok;
        if (g_quit) return Reply::unreachable;
        if (w.kind >= JellyfinSource::playlist && !lists_read) {
            lists_reply = playlists(lists);
            lists_read = true;
            if (lists_reply == Reply::ok) L("jellyfin: %zu music playlist(s) on the server", lists.size());
        }
        if (w.kind == JellyfinSource::library) {
            r = library_songs(songs);
        } else if (w.kind == JellyfinSource::shuffle) {
            r = shuffled_songs(songs);
        } else if (lists_reply != Reply::ok) {
            r = lists_reply;
        } else if (w.kind == JellyfinSource::all_playlists) {
            for (const Playlist& p : lists) {
                if (named.count(lower(p.name)) || added.count(p.id) || g_quit) continue;
                std::vector<Song> one;
                const Reply one_reply = playlist_songs(p, one);
                if (one_reply == Reply::refused) return one_reply;
                if (one_reply == Reply::unreachable) { r = one_reply; continue; }
                added.insert(p.id);
                if (one_reply == Reply::error) {
                    L("jellyfin: the server couldn't give the songs of '%s'", p.name.c_str());
                    continue;
                }
                L("jellyfin: playlist '%s': %zu song(s)", p.name.c_str(), one.size());
                if (!one.empty()) on_list(-1, p.name, tracks_for(one), "playlist:" + p.id);
            }
            if (r == Reply::unreachable) later.push_back(i);
            continue;
        } else {
            const auto it = std::find_if(lists.begin(), lists.end(), [&](const Playlist& p) { return lower(p.name) == lower(w.name); });
            if (it == lists.end()) {
                L("jellyfin: there's no music playlist named '%s' on the server", w.name.c_str());
            } else {
                r = playlist_songs(*it, songs);
                key = "playlist:" + it->id;
            }
        }
        if (r == Reply::refused) return r;
        if (r == Reply::unreachable) { later.push_back(i); continue; }
        if (w.kind == JellyfinSource::all_playlists) continue;   // the list of playlists couldn't be read
        if (r == Reply::error) L("jellyfin: the server couldn't give the songs of '%s'", w.name.c_str());
        else L("jellyfin: '%s': %zu song(s)", w.name.c_str(), songs.size());
        on_list(i, w.name, tracks_for(r == Reply::ok ? songs : std::vector<Song>{}), key);
    }
    todo.swap(later);
    return todo.empty() ? Reply::ok : Reply::unreachable;
}

// Is the server there, and is it Jellyfin? Then the login, if there's none yet. version: the server's.
Step connect(std::string& version)
{
    std::string body;
    const unsigned long st = http("/System/Info/Public", &body);
    if (g_quit) return {Reply::unreachable, {}, {}};
    if (st != 200) return {Reply::unreachable, no_answer(st), no_answer_say(st)};
    Json root;
    JsonParser ps{body.data(), body.data() + body.size()};
    if (!ps.value(root) || root.kind != Json::Obj || root.s("Id").empty() || root.s("Version").empty())
        return {Reply::unreachable, kNotJellyfin, kNotJellyfinSay};
    version = root.s("Version");
    std::lock_guard<std::mutex> one(g_login_mu);
    if (!user_now().empty()) return {};
    return login();
}

std::string sources_text(size_t n) { return std::to_string(n) + (n == 1 ? " source" : " sources"); }

void lister(const std::vector<JellyfinSource>& wanted, const OnList& on_list)
{
    std::vector<int> todo;
    for (int i = 0; i < (int)wanted.size(); ++i) todo.push_back(i);
    std::set<std::string> added;   // playlists found through "*"
    std::string told;              // what the log says last, so it doesn't repeat itself
    size_t told_left = 0;
    size_t ready = 0;              // sources with songs on Custom, for the status
    const OnList counted = [&](int i, std::string name, std::vector<YtTrack> t, std::string key) {
        if (!t.empty()) ++ready;
        on_list(i, std::move(name), std::move(t), std::move(key));
    };
    const std::string again = " Trying again every " + std::to_string(g_cfg.retry_s) + " s.";
    for (; !todo.empty() && !g_quit; wait_s(g_cfg.retry_s)) {
        std::string version;
        const Step c = connect(version);
        if (g_quit) return;
        Reply r = c.reply;
        std::string why = c.why, say = c.say;
        if (r == Reply::ok) {
            if (told != "connected") L("jellyfin: connected to %s (Jellyfin %s)", g_cfg.server.c_str(), version.c_str());
            told = "connected";
            r = read_sources(todo, wanted, added, counted);
            if (g_quit) return;
            if (r == Reply::refused) {
                why = "the server refused the login";
                say = "The server refused the login.";
            } else {
                const std::string head = "Connected (Jellyfin " + version + ")";
                if (!todo.empty())
                    set_status(head + ": " + sources_text(ready) + " on Custom, " + std::to_string(todo.size()) +
                               " not read yet." + again);
                else if (ready)
                    set_status(head + ": " + sources_text(ready) + " on Custom. Switch to them on the radio wheel.");
                else
                    set_status(head + ", but it gave no songs: check what this user can see in Jellyfin.");
            }
        }
        if (r == Reply::refused) {   // asking again and again would get the account locked
            if (!g_refused.exchange(true)) {
                L("jellyfin: %s; off until the game restarts", why.c_str());
                set_status(say + " Fix it, then restart the game.");
            }
            for (const int i : todo)
                if (wanted[i].kind != JellyfinSource::all_playlists) on_list(i, wanted[i].name, {}, wanted[i].key);
            return;
        }
        if (todo.empty()) break;
        if (why.empty()) {
            if (todo.size() != told_left) L("jellyfin: %zu source(s) couldn't be read; trying again every %d s", todo.size(), g_cfg.retry_s);
            told_left = todo.size();
        } else {
            set_status(say + again);
            if (why != told) {
                L("jellyfin: %s: %s; trying again every %d s", g_cfg.server.c_str(), why.c_str(), g_cfg.retry_s);
                told = why;
            }
        }
    }
}

// Downloads a song for the cache (see SongCache::Fetch).
std::string fetch(const std::string& id, const std::wstring& file)
{
    Info info;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const auto it = g_info.find(id);
        if (it == g_info.end()) return {};
        info = it->second;
    }
    if (g_refused) return {};
    const ULONGLONG t0 = GetTickCount64();
    for (const bool raw : {true, false}) {
        if (raw && info.ext.empty()) continue;
        const int rate = g_cfg.max_bitrate ? g_cfg.max_bitrate : 320;
        const std::string path = "/Audio/" + url_encode(info.id) +
                                 (raw ? std::string("/stream?static=true")
                                      : "/stream.mp3?audioCodec=mp3&audioBitRate=" + std::to_string(rate * 1000) + "&audioChannels=2");
        std::string token = token_now();
        unsigned long st = http(path, nullptr, file, token);
        if (st == 401 && relogin(token)) st = http(path, nullptr, file, token_now());
        if (g_quit) return {};
        if (st != 200) {
            if (st == 403 && !raw)
                L("jellyfin: the server doesn't convert songs for this user (HTTP 403): allow audio transcoding for the user "
                  "in Jellyfin's dashboard, so %s can play", info.title.c_str());
            else
                L("jellyfin: couldn't get %s from the server (HTTP %lu)", info.title.c_str(), st);
            return {};
        }
        const std::string head = server::file_head(file);
        std::string ext = server::audio_type(head);
        // A tag can come before any kind of song, and an MP3 can start with something else than sound.
        if (raw && !ext.empty() && head.compare(0, 3, "ID3") == 0) ext = info.ext;
        if (raw && ext.empty() && !head.empty() && head[0] != '<' && head[0] != '{' && info.ext == ".mp3") ext = info.ext;
        if (!ext.empty()) {
            L("jellyfin: got %s (%s, %.1f s)", info.title.c_str(), ext.c_str() + 1, (GetTickCount64() - t0) / 1000.0);
            return ext;
        }
        if (!raw) L("jellyfin: the server sent %s in a format the mod can't play, not as MP3", info.title.c_str());
    }
    return {};
}

} // namespace

std::string jellyfin_authorization(const std::string& device_id, const std::string& token)
{
    // Jellyfin URL-decodes each value.
    std::string a = "MediaBrowser Client=\"" + url_encode("GTA6 Custom Radio") + "\", Device=\"" + url_encode("GTA VI") +
                    "\", DeviceId=\"" + url_encode(device_id) + "\", Version=\"1.0\"";
    if (!token.empty()) a += ", Token=\"" + url_encode(token) + "\"";
    return a;
}

JellyfinConfig jellyfin_parse(const std::string& ini)
{
    JellyfinConfig c;
    bool own_playlists = false;
    for (size_t pos = 0; pos < ini.size();) {
        const size_t e = std::min(ini.find('\n', pos), ini.size());
        const std::string line = trim(ini.substr(pos, e - pos));
        pos = e + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        std::string val = trim(line.substr(eq + 1));   // a # or ; in it belongs to it: passwords have them
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
        if (key == "enabled") c.enabled = atoi(val.c_str()) != 0;
        else if (key == "server") c.server = clean_server(val);
        else if (key == "username") c.username = val;
        else if (key == "password") c.password = val;
        else if (key == "api_key") c.api_key = val;
        else if (key == "library") c.library = atoi(val.c_str()) != 0;
        else if (key == "shuffle") c.shuffle = atoi(val.c_str()) != 0;
        else if (key == "max_bitrate") c.max_bitrate = atoi(val.c_str()) <= 0 ? 0 : std::clamp(atoi(val.c_str()), 32, 320);
        else if (key == "cache_mb") c.cache_mb = atoi(val.c_str());
        else if (key == "playlist") {
            if (!own_playlists) c.playlists.clear();
            own_playlists = true;
            if (!val.empty() && std::find(c.playlists.begin(), c.playlists.end(), val) == c.playlists.end())
                c.playlists.push_back(val);
        }
    }
    return c;
}

std::vector<JellyfinSource> jellyfin_sources(const JellyfinConfig& cfg)
{
    std::vector<JellyfinSource> out;
    if (cfg.library) out.push_back({JellyfinSource::library, "Jellyfin Library", "library"});
    if (cfg.shuffle) out.push_back({JellyfinSource::shuffle, "Jellyfin Shuffle", "shuffle"});
    for (const std::string& p : cfg.playlists)
        out.push_back({p == "*" ? JellyfinSource::all_playlists : JellyfinSource::playlist, p, {}});
    return out;
}

void jellyfin_start(LogFn log, const JellyfinConfig& cfg, std::vector<JellyfinSource> wanted, OnList on_list)
{
    g_log = log;
    g_cfg = cfg;
    g_quit = false;
    g_refused = false;
    set_status("Connecting to the server...");
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_token.clear();
        g_user.clear();
        g_login_ms = 0;
    }
    // Jellyfin keeps one login per device and user: a new one replaces the last. Another PC is another device.
    char pc[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD n = sizeof pc;
    if (!GetComputerNameA(pc, &n)) pc[0] = 0;
    g_device = md5(std::string("gta6-custom-radio\n") + pc + "\n" + g_cfg.server + "\n" + lower(g_cfg.username));
    CreateDirectoryW((cfg.dir + L"\\cache").c_str(), nullptr);
    L("jellyfin: server %s, %zu source(s) asked for in jellyfin.ini%s", g_cfg.server.c_str(), wanted.size(),
      g_cfg.api_key.empty() ? "" : " (logging in with an API key)");
    jellyfin_songs().start(log, cfg.dir + L"\\cache\\jellyfin", cfg.cache_mb, fetch);
    g_lister = std::thread([wanted = std::move(wanted), on_list = std::move(on_list)] {
        // An exception on this thread would end the game.
        try { lister(wanted, on_list); } catch (...) { L("jellyfin: couldn't read the server's music (out of memory?)"); }
    });
}

void jellyfin_stop()
{
    g_quit = true;
    if (g_lister.joinable()) g_lister.join();
    jellyfin_songs().stop();
}

SongCache& jellyfin_songs()
{
    static SongCache songs("jellyfin-");
    return songs;
}

std::string jellyfin_status()
{
    std::lock_guard<std::mutex> lk(g_status_mu);
    return g_status;
}

namespace {

// The in-game settings' keys and the jellyfin.ini keys they stand for ("jellyfin_playlists" is worked out).
constexpr std::pair<const char*, const char*> kMenuKeys[] = {
    {"jellyfin", "enabled"},          {"jellyfin_server", "server"},     {"jellyfin_username", "username"},
    {"jellyfin_password", "password"}, {"jellyfin_api_key", "api_key"},   {"jellyfin_library", "library"},
    {"jellyfin_shuffle", "shuffle"},  {"jellyfin_max_bitrate", "max_bitrate"}, {"jellyfin_cache_mb", "cache_mb"},
};

// A setting's line in jellyfin.ini, read the way jellyfin_parse reads it. Offsets into the text: the line is
// [begin, end) without its line break, the next one starts at next, and its value starts at value.
struct IniLine {
    size_t begin, value, end, next;
    std::string key, val;
};
std::vector<IniLine> ini_lines(const std::string& ini)
{
    std::vector<IniLine> out;
    for (size_t pos = 0; pos < ini.size();) {
        const size_t nl = std::min(ini.find('\n', pos), ini.size());
        size_t end = nl;
        if (end > pos && ini[end - 1] == '\r') --end;
        const size_t next = nl + (nl < ini.size());
        const std::string line = trim(ini.substr(pos, end - pos));
        const size_t eq = ini.find('=', pos);
        if (!line.empty() && line[0] != '#' && line[0] != ';' && eq < end) {
            IniLine l{pos, std::min(ini.find_first_not_of(" \t", eq + 1), end), end, next,
                      lower(trim(ini.substr(pos, eq - pos))), trim(ini.substr(eq + 1, end - eq - 1))};
            if (l.val.size() >= 2 && l.val.front() == '"' && l.val.back() == '"') l.val = l.val.substr(1, l.val.size() - 2);
            out.push_back(std::move(l));
        }
        pos = next;
    }
    return out;
}

const char* ini_key(const std::string& menu_key)
{
    for (const auto& [menu, key] : kMenuKeys)
        if (menu_key == menu) return key;
    return nullptr;
}

} // namespace

std::map<std::string, std::string> jellyfin_menu_values(const std::string& ini)
{
    std::map<std::string, std::string> raw;
    bool has_playlist = false, all = false;
    for (const IniLine& l : ini_lines(ini)) {
        if (l.key == "playlist") {
            has_playlist = true;
            all |= l.val == "*";
        } else {
            raw[l.key] = l.val;
        }
    }
    std::map<std::string, std::string> m;
    for (const auto& [menu, key] : kMenuKeys) {
        const auto it = raw.find(key);
        if (it == raw.end()) continue;
        std::string v = it->second;
        const int n = atoi(v.c_str());
        const std::string k = key;
        if (k == "enabled" || k == "library" || k == "shuffle") v = n != 0 ? "1" : "0";
        else if (k == "max_bitrate") v = std::to_string(n <= 0 ? 0 : std::clamp(n, 32, 320));
        else if (k == "cache_mb") v = std::to_string(std::max(256, n));   // the cache's smallest size
        m[menu] = v;
    }
    if (has_playlist) m["jellyfin_playlists"] = all ? "1" : "0";
    return m;
}

std::string jellyfin_menu_edit(const std::string& ini, const std::string& menu_key, const std::string& value)
{
    if (value.find_first_of("\r\n") != std::string::npos) return ini;
    const std::string nl = ini.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    const std::vector<IniLine> lines = ini_lines(ini);
    std::string out = ini;
    const auto append = [&](const std::string& line) {
        if (!out.empty() && out.back() != '\n') out += nl;
        out += line + nl;
    };
    if (menu_key == "jellyfin_playlists") {
        std::vector<const IniLine*> pl;
        for (const IniLine& l : lines)
            if (l.key == "playlist") pl.push_back(&l);
        const auto has = [&](auto test) { return std::any_of(pl.begin(), pl.end(), [&](const IniLine* l) { return test(l->val); }); };
        if (value == "1") {
            // No playlist= line at all already means every playlist.
            if (pl.empty() || has([](const std::string& v) { return v == "*"; })) return out;
            for (const IniLine* l : pl)   // an empty playlist= line becomes playlist=*
                if (l->val.empty()) return out.replace(l->value, l->end - l->value, "*");
            return out.insert(pl.back()->end, nl + "playlist=*");
        }
        if (pl.empty()) {   // the default is every playlist: say none
            append("playlist=");
            return out;
        }
        // The playlist=* lines go. With no other playlist and no empty line left, the first says "none".
        bool keep_one = !has([](const std::string& v) { return v != "*"; });
        const IniLine* first = nullptr;
        for (const IniLine* l : pl)
            if (l->val == "*" && !first) first = l;
        for (auto it = pl.rbegin(); it != pl.rend(); ++it) {
            const IniLine* l = *it;
            if (l->val != "*") continue;
            if (keep_one && l == first) out.replace(l->value, l->end - l->value, "");
            else out.erase(l->begin, l->next - l->begin);
        }
        return out;
    }
    const char* key = ini_key(menu_key);
    if (!key) return ini;
    std::string v = value;
    const bool spaced = !v.empty() && (v.front() == ' ' || v.front() == '\t' || v.back() == ' ' || v.back() == '\t');
    if (spaced || (v.size() >= 2 && v.front() == '"' && v.back() == '"')) v = "\"" + v + "\"";   // jellyfin_parse takes the quotes off
    bool found = false;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        if (it->key == key) {
            out.replace(it->value, it->end - it->value, v);
            found = true;
        }
    if (!found) append(std::string(key) + "=" + v);
    return out;
}

} // namespace fm
