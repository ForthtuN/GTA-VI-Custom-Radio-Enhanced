// Tests the Jellyfin client against a small HTTP server in this process. Only 127.0.0.1 is used. The answers
// follow what Jellyfin 10.8 to 12 sends.
#include "../src/jellyfin.hpp"
#include "../src/json_lite.hpp"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace {
int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "  FAIL line " << __LINE__ << ": " #expr "\n"; ++failures; } } while (0)

std::mutex log_mu;
std::string log_text;
void log_line(const char* fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(log_mu);
    log_text += std::string(b) + "\n";
}
std::string logged() { std::lock_guard<std::mutex> lk(log_mu); return log_text; }
bool in_log(const std::string& s) { return logged().find(s) != std::string::npos; }

std::string lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) { out += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else out += s[i];
    }
    return out;
}

struct Request {
    std::string verb, target, path;             // path: unescaped, without the query
    std::string raw, body;                      // raw: the request line and headers
    std::map<std::string, std::string> args;    // the query, unescaped
    std::map<std::string, std::string> headers; // by lower case name
    std::string operator[](const char* k) const { const auto it = args.find(k); return it == args.end() ? "" : it->second; }
    std::string header(const char* k) const { const auto it = headers.find(k); return it == headers.end() ? "" : it->second; }
    // The value of one part of the Authorization header ("Token"), unescaped; "" when it isn't there.
    std::string auth(const char* part) const
    {
        const std::string a = header("authorization"), key = std::string(part) + "=\"";
        size_t at = a.find(key);
        while (at != std::string::npos && at > 0 && a[at - 1] != ' ' && a[at - 1] != ',') at = a.find(key, at + 1);
        if (at == std::string::npos) return {};
        const size_t from = at + key.size();
        return unescape(a.substr(from, a.find('"', from) - from));
    }
};
struct Response {
    std::string body;
    int status = 200;
    size_t missing = 0;                         // bytes announced but not sent
};

class Server {
public:
    std::function<Response(const Request&)> answer;
    explicit Server(std::function<Response(const Request&)> a, int at = 0) : answer(std::move(a))
    {
        listen_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons((u_short)at);
        if (bind(listen_, (sockaddr*)&sa, sizeof sa) || listen(listen_, 16)) { std::cerr << "no test port\n"; exit(2); }
        int n = sizeof sa;
        getsockname(listen_, (sockaddr*)&sa, &n);
        port = ntohs(sa.sin_port);
        thread_ = std::thread([this] { run(); });
    }
    ~Server() { closesocket(listen_); thread_.join(); }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    std::vector<Request> seen() { std::lock_guard<std::mutex> lk(mu_); return seen_; }
    size_t count(const std::string& path)
    {
        const auto s = seen();
        return std::count_if(s.begin(), s.end(), [&](const Request& r) { return r.path == path; });
    }
    int port = 0;

private:
    void run()
    {
        for (;;) {
            const SOCKET s = accept(listen_, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            Request r;
            std::string in;
            char b[4096];
            while (in.find("\r\n\r\n") == std::string::npos) {
                const int n = recv(s, b, sizeof b, 0);
                if (n <= 0) break;
                in.append(b, n);
            }
            const size_t end = in.find("\r\n\r\n");
            r.raw = in.substr(0, end);
            r.body = end == std::string::npos ? std::string() : in.substr(end + 4);
            for (size_t at = r.raw.find("\r\n"); at != std::string::npos;) {
                const size_t next = r.raw.find("\r\n", at + 2);
                const std::string line = r.raw.substr(at + 2, next == std::string::npos ? next : next - at - 2);
                const size_t colon = line.find(':');
                if (colon != std::string::npos)
                    r.headers[lower(line.substr(0, colon))] = line.substr(line.find_first_not_of(' ', colon + 1));
                at = next;
            }
            const size_t want = (size_t)atoll(r.header("content-length").c_str());
            while (r.body.size() < want) {
                const int n = recv(s, b, sizeof b, 0);
                if (n <= 0) break;
                r.body.append(b, n);
            }
            r.verb = r.raw.substr(0, r.raw.find(' '));
            const size_t from = r.raw.find(' ') + 1;
            r.target = r.raw.substr(from, r.raw.find(' ', from) - from);
            const size_t q = r.target.find('?');
            r.path = unescape(r.target.substr(0, q));
            for (size_t i = q; i != std::string::npos;) {
                const size_t e = r.target.find('&', i + 1);
                const std::string a = r.target.substr(i + 1, e == std::string::npos ? e : e - i - 1);
                r.args[a.substr(0, a.find('='))] = unescape(a.substr(std::min(a.size(), a.find('=') + 1)));
                i = e;
            }
            const Response res = answer(r);
            { std::lock_guard<std::mutex> lk(mu_); seen_.push_back(r); }
            const std::string out = "HTTP/1.1 " + std::to_string(res.status) + " X\r\nConnection: close\r\nContent-Length: " +
                                    std::to_string(res.body.size() + res.missing) + "\r\n\r\n" + res.body;
            send(s, out.data(), (int)out.size(), 0);
            shutdown(s, SD_SEND);
            closesocket(s);
        }
    }
    SOCKET listen_;
    std::thread thread_;
    std::mutex mu_;
    std::vector<Request> seen_;
};

const std::string kUser = "dj user&1", kPassword = "s\xC3\xA9same;#=%\"\\";
const std::string kToken = "4f3a2b1c0d9e8f7a6b5c4d3e2f1a0b9c", kUserId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
fs::path root;

std::string public_info() { return R"({"ServerName":"Home","Version":"10.11.5","ProductName":"Jellyfin Server","Id":"f00dfeed","StartupWizardCompleted":true})"; }

// A song as Jellyfin lists it with Fields=MediaSources.
std::string song(const std::string& id, const std::string& container = "mp3", const std::string& codec = "mp3", int channels = 2,
                 int bitrate = 320000, const std::string& more = {})
{
    return R"({"Id":")" + id + R"(","Name":"Song )" + id + R"(","Type":"Audio","Artists":["Band"],"AlbumArtist":"Album Band",)"
           R"("RunTimeTicks":610000000,"MediaType":"Audio","MediaSources":[{"Id":")" + id + R"(","Container":")" + container + "\"" +
           (bitrate ? ",\"Bitrate\":" + std::to_string(bitrate) : std::string()) + R"(,"MediaStreams":[{"Type":"Audio","Codec":")" +
           codec + R"(","Channels":)" + std::to_string(channels) + "}]}]" + more + "}";
}
std::string items(const std::vector<std::string>& list, int total = -1)
{
    std::string out;
    for (const auto& i : list) out += (out.empty() ? "" : ",") + i;
    return R"({"Items":[)" + out + R"(],"TotalRecordCount":)" + std::to_string(total < 0 ? (int)list.size() : total) + "}";
}
std::string mp3() { return std::string("\xFF\xFB\x90\x00", 4) + std::string(400, 'm'); }
std::string ogg(const char* codec) { return "OggS" + std::string(24, '\0') + codec + std::string(60, '\0'); }

// The login, as Jellyfin answers it: the right user name and password give the token.
Response login(const Request& r, const std::string& token = kToken)
{
    fm::json::Json body;
    fm::json::JsonParser ps{r.body.data(), r.body.data() + r.body.size()};
    if (r.verb != "POST" || !ps.value(body) || body.s("Username") != kUser || body.s("Pw") != kPassword) return {"Error processing request.", 401};
    return {R"({"User":{"Name":"dj user&1","Id":")" + kUserId + R"("},"SessionInfo":{},"AccessToken":")" + token + R"(","ServerId":"f00dfeed"})"};
}
bool authorized(const Request& r, const std::string& token = kToken) { return r.auth("Token") == token; }

// The sources as plugin.cpp gets them.
struct Lists {
    struct One { int index; std::string name, key; std::vector<fm::YtTrack> tracks; };
    std::mutex mu;
    std::vector<One> got;
    auto sink()
    {
        return [this](int i, std::string n, std::vector<fm::YtTrack> t, std::string k) {
            std::lock_guard<std::mutex> lk(mu);
            got.push_back({i, std::move(n), std::move(k), std::move(t)});
        };
    }
    size_t size() { std::lock_guard<std::mutex> lk(mu); return got.size(); }
};
template <typename F> bool until(F f, int ms = 15000)
{
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < (ULONGLONG)ms) { if (f()) return true; Sleep(10); }
    return f();
}

fm::JellyfinConfig config(const Server& s, const std::string& sources)
{
    auto c = fm::jellyfin_parse("server=" + s.url() + "\nusername=" + kUser + "\npassword=" + kPassword + "\n" + sources);
    c.dir = root.wstring();
    c.retry_s = 1;
    return c;
}
struct Session {
    Lists lists;
    explicit Session(const fm::JellyfinConfig& c) { fm::jellyfin_start(&log_line, c, fm::jellyfin_sources(c), lists.sink()); }
    ~Session() { fm::jellyfin_stop(); }
};
std::string slurp(const std::wstring& p)
{
    std::ifstream f(fs::path(p), std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
// Downloads a song: its path, or "" when that failed.
std::wstring get(const std::string& id)
{
    auto& songs = *fm::server_songs(id);
    std::wstring path;
    songs.fetch_now(id);
    until([&] { return songs.cached(id, path) || songs.failed(id); });
    until([&] { return !songs.downloading(id); });
    return path;
}

void settings()
{
    const auto def = fm::jellyfin_parse(fm::kDefaultJellyfinIni);
    CHECK(!def.on() && def.library && def.shuffle && def.playlists == std::vector<std::string>{"*"});
    CHECK(def.max_bitrate == 0 && def.cache_mb == 2048 && def.api_key.empty());

    const auto c = fm::jellyfin_parse("; note\r\nSERVER = media.example:8096/jf/web/index.html#!/home.html \r\nusername=me\r\n"
                                      "password= a ;b#c=d \r\nlibrary=0\r\nplaylist=Road, Trip\r\nplaylist=*\r\nplaylist=*\r\n"
                                      "max_bitrate=999\r\ncache_mb=512\r\napi_key=k3y");
    CHECK(c.on() && c.server == "http://media.example:8096/jf" && c.password == "a ;b#c=d" && c.api_key == "k3y");
    CHECK(!c.library && c.shuffle && c.max_bitrate == 320 && c.cache_mb == 512);
    CHECK((c.playlists == std::vector<std::string>{"Road, Trip", "*"}));
    const auto sources = fm::jellyfin_sources(c);
    CHECK(sources.size() == 3 && sources[0].name == "Jellyfin Shuffle" && sources[0].key == "shuffle");
    CHECK(sources[1].kind == fm::JellyfinSource::playlist && sources[2].kind == fm::JellyfinSource::all_playlists);
    CHECK(fm::jellyfin_parse("server=http://h:8096\nusername=u\npassword=").on());   // a user without a password
    CHECK(!fm::jellyfin_parse("server=http://h:8096\npassword=pw").on());
    CHECK(fm::jellyfin_parse("password=\" x \"").password == " x ");
    CHECK(fm::jellyfin_parse("playlist=").playlists.empty());
    CHECK(fm::jellyfin_parse("server=https://me:secret@host/?api_key=secret").server == "https://host");
    CHECK(fm::jellyfin_parse("server=192.168.1.20:8096/web/").server == "http://192.168.1.20:8096");
    CHECK(fm::jellyfin_parse("server=https://").server.empty());

    CHECK(fm::jellyfin_authorization("dev1", "") == R"(MediaBrowser Client="GTA6%20Custom%20Radio", Device="GTA%20VI", DeviceId="dev1", Version="1.0")");
    CHECK(fm::jellyfin_authorization("dev1", "t0k") ==
          R"(MediaBrowser Client="GTA6%20Custom%20Radio", Device="GTA%20VI", DeviceId="dev1", Version="1.0", Token="t0k")");
}

// What the in-game settings show of jellyfin.ini, and how they change it: only the line they change.
void menu_settings()
{
    using M = std::map<std::string, std::string>;
    CHECK(!fm::jellyfin_parse("enabled=0\nserver=h\nusername=u").on() && fm::jellyfin_parse("enabled=1\nserver=h\nusername=u").on());
    CHECK(fm::jellyfin_parse("server=h\nusername=u").on());   // a jellyfin.ini from 1.9.4, without enabled=

    const auto def = fm::jellyfin_menu_values(fm::kDefaultJellyfinIni);
    CHECK((def == M{{"jellyfin", "1"}, {"jellyfin_server", ""}, {"jellyfin_username", ""}, {"jellyfin_password", ""},
                    {"jellyfin_api_key", ""}, {"jellyfin_library", "1"}, {"jellyfin_shuffle", "1"},
                    {"jellyfin_max_bitrate", "0"}, {"jellyfin_cache_mb", "2048"}, {"jellyfin_playlists", "1"}}));
    const auto v = fm::jellyfin_menu_values("Enabled = yes\nserver=192.168.1.20:8096/web/\npassword=\" a ;b#\"\nlibrary=2\n"
                                            "max_bitrate=999\ncache_mb=10\nplaylist=Road Trip\n# playlist=*\n");
    CHECK(v.at("jellyfin") == "0" && v.at("jellyfin_server") == "192.168.1.20:8096/web/" && v.at("jellyfin_password") == " a ;b#");
    CHECK(v.at("jellyfin_library") == "1" && v.at("jellyfin_max_bitrate") == "320" && v.at("jellyfin_cache_mb") == "256");
    CHECK(v.at("jellyfin_playlists") == "0" && !v.count("jellyfin_username") && !v.count("jellyfin_shuffle"));
    CHECK(fm::jellyfin_menu_values("max_bitrate=5").at("jellyfin_max_bitrate") == "32");
    CHECK(!fm::jellyfin_menu_values("").count("jellyfin_playlists"));
    CHECK(fm::jellyfin_menu_values("playlist=\nplaylist=*").at("jellyfin_playlists") == "1");

    const auto edit = [](const std::string& ini, const std::string& k, const std::string& val) {
        const std::string out = fm::jellyfin_menu_edit(ini, k, val);
        // Whatever was written reads back as what was asked for.
        const auto back = fm::jellyfin_menu_values(out);
        CHECK(back.count(k) && back.at(k) == val);
        return out;
    };
    // The rest of the file stays as it is, comments and line breaks too.
    const std::string ini = "# my server\r\nserver=old\r\nusername=me \r\n; password=not this one\r\npassword=pw\r\n";
    CHECK(edit(ini, "jellyfin_server", "http://new:8096") ==
          "# my server\r\nserver=http://new:8096\r\nusername=me \r\n; password=not this one\r\npassword=pw\r\n");
    CHECK(edit(ini, "jellyfin_password", "a ;b#c=d\"") ==
          "# my server\r\nserver=old\r\nusername=me \r\n; password=not this one\r\npassword=a ;b#c=d\"\r\n");
    CHECK(edit(ini, "jellyfin_password", " spaced ") ==
          "# my server\r\nserver=old\r\nusername=me \r\n; password=not this one\r\npassword=\" spaced \"\r\n");
    CHECK(edit(ini, "jellyfin_password", "\"quoted\"") ==
          "# my server\r\nserver=old\r\nusername=me \r\n; password=not this one\r\npassword=\"\"quoted\"\"\r\n");
    CHECK(fm::jellyfin_parse(edit(ini, "jellyfin_password", "\"quoted\"")).password == "\"quoted\"");
    CHECK(edit(ini, "jellyfin_password", "") == "# my server\r\nserver=old\r\nusername=me \r\n; password=not this one\r\npassword=\r\n");
    CHECK(edit(ini, "jellyfin", "0") == ini + "enabled=0\r\n");
    CHECK(edit("server=a", "jellyfin_cache_mb", "4096") == "server=a\ncache_mb=4096\n");
    CHECK(edit("", "jellyfin_username", "dj") == "username=dj\n");
    CHECK(edit("password = old \nPASSWORD=older\n", "jellyfin_password", "new") == "password = new\nPASSWORD=new\n");
    CHECK(fm::jellyfin_menu_edit(ini, "jellyfin_password", "two\nlines") == ini);   // never a line of its own
    CHECK(fm::jellyfin_menu_edit(ini, "jellyfin_unknown", "1") == ini);

    // Every music playlist on and off; playlists picked by name in jellyfin.ini stay.
    CHECK(edit("server=a\n", "jellyfin_playlists", "0") == "server=a\nplaylist=\n");
    CHECK(fm::jellyfin_menu_edit("server=a\n", "jellyfin_playlists", "1") == "server=a\n");   // no line is every playlist
    CHECK(edit("playlist=\nmax_bitrate=0\n", "jellyfin_playlists", "1") == "playlist=*\nmax_bitrate=0\n");
    CHECK(edit("playlist=*\nmax_bitrate=0\n", "jellyfin_playlists", "0") == "playlist=\nmax_bitrate=0\n");
    CHECK(edit("playlist=A\r\nplaylist=B\r\nx=1\r\n", "jellyfin_playlists", "1") == "playlist=A\r\nplaylist=B\r\nplaylist=*\r\nx=1\r\n");
    CHECK(edit("playlist=*\nplaylist=A\nplaylist=*\n", "jellyfin_playlists", "0") == "playlist=A\n");
    CHECK(edit("playlist = * \nplaylist=*", "jellyfin_playlists", "0") == "playlist = \n");
    const auto picked = fm::jellyfin_parse(edit("playlist=A\nplaylist=B\n", "jellyfin_playlists", "1")).playlists;
    CHECK((picked == std::vector<std::string>{"A", "B", "*"}));
    CHECK(fm::jellyfin_parse(edit(fm::kDefaultJellyfinIni, "jellyfin_playlists", "0")).playlists.empty());
    CHECK((fm::jellyfin_parse(edit(edit(fm::kDefaultJellyfinIni, "jellyfin_playlists", "0"), "jellyfin_playlists", "1")).playlists ==
           std::vector<std::string>{"*"}));
}

void sources_and_login()
{
    // 1100 songs in pages; playlists with a video in one, a video playlist and an empty one.
    Server s([](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (r.path == "/Users/AuthenticateByName") return login(r);
        if (!authorized(r) || r["userId"] != kUserId) return {"", 401};
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Audio" && r["SortBy"] == "Random")
            return {items({song("s7"), song("s3")})};
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Audio") {
            const int from = atoi(r["StartIndex"].c_str()), limit = atoi(r["Limit"].c_str());
            std::vector<std::string> page;
            for (int i = from; i < std::min(from + limit, 1100); ++i) page.push_back(song("s" + std::to_string(i)));
            return {items(page, 1100)};
        }
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Playlist")
            return {items({R"({"Id":"p1","Name":"Road Trip","Type":"Playlist","MediaType":"Audio"})",
                           R"({"Id":"p2","Name":"Chill","Type":"Playlist","MediaType":"Audio"})",
                           R"({"Id":"p3","Name":"Movies","Type":"Playlist","MediaType":"Video"})",
                           R"({"Id":"p4","Name":"Empty","Type":"Playlist","MediaType":"Unknown"})"})};
        if (r.path == "/Playlists/p1/Items")
            return {items({R"({"Id":"12","Name":"1979","Type":"Audio","Artists":["One","Two"],"RunTimeTicks":2660000000,)"
                           R"("MediaSources":[{"Container":"flac","Bitrate":900000}]})",
                           R"({"Id":"v","Name":"Clip","Type":"Video","MediaType":"Video"})", song("s1")})};
        if (r.path == "/Playlists/p2/Items") return {items({song("only")})};
        if (r.path == "/Playlists/p4/Items") return {items({})};
        return {"", 404};
    });
    Session x(config(s, "playlist=road trip\nplaylist=Nowhere\nplaylist=*\n"));
    CHECK(until([&] { return x.lists.size() == 5; }));
    Sleep(100);
    CHECK(x.lists.size() == 5);
    const auto& g = x.lists.got;
    if (g.size() == 5) {
        CHECK(g[0].index == 0 && g[0].name == "Jellyfin Library" && g[0].key == "library" && g[0].tracks.size() == 1100);
        CHECK(g[0].tracks[1].title == "Song s1" && g[0].tracks[1].artist == "Band" && g[0].tracks[1].duration == 61);
        CHECK(g[0].tracks[1].id.rfind("jellyfin-", 0) == 0 && g[0].tracks[1].id != g[0].tracks[2].id);
        CHECK(g[1].index == 1 && g[1].key == "shuffle" && g[1].tracks.size() == 2 && g[1].tracks[0].id == g[0].tracks[7].id);
        CHECK(g[2].index == 2 && g[2].key == "playlist:p1" && g[2].tracks.size() == 2 && g[2].tracks[0].title == "1979");
        CHECK(g[2].tracks[0].artist == "One, Two" && g[2].tracks[0].duration == 266);
        CHECK(g[3].index == 3 && g[3].tracks.empty());                                    // Nowhere
        CHECK(g[4].index == -1 && g[4].name == "Chill" && g[4].key == "playlist:p2" && g[4].tracks.size() == 1);
    }
    CHECK(in_log("connected to " + s.url() + " (Jellyfin 10.11.5)") && in_log("no music playlist named 'Nowhere'"));
    CHECK(until([] { return fm::jellyfin_status().rfind("Connected", 0) == 0; }));
    CHECK(fm::jellyfin_status() == "Connected (Jellyfin 10.11.5): 4 sources on Custom. Switch to them on the radio wheel.");
    // The library in pages of 500; one login; the password only in its body, the token only in the header.
    CHECK(s.count("/Users/AuthenticateByName") == 1 && s.count("/Playlists/p3/Items") == 0);
    size_t pages = 0;
    std::string device;
    for (const Request& r : s.seen()) {
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Audio" && r["SortBy"] != "Random") ++pages;
        CHECK(r.target.find(kToken) == std::string::npos && unescape(r.target).find(kPassword) == std::string::npos);
        CHECK(r.auth("Client") == "GTA6 Custom Radio" && r.auth("Version") == "1.0" && !r.auth("DeviceId").empty());
        if (device.empty()) device = r.auth("DeviceId");
        CHECK(r.auth("DeviceId") == device);
        if (r.path == "/Users/AuthenticateByName") CHECK(r.auth("Token").empty() && r.header("content-type") == "application/json");
        else if (r.path != "/System/Info/Public") CHECK(r.auth("Token") == kToken && r.header("accept") == "application/json");
    }
    CHECK(pages == 3);
    CHECK(!in_log(kToken) && !in_log(device));
}

void songs()
{
    std::atomic<bool> broken{true};
    Server s([&](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (r.path == "/Users/AuthenticateByName") return login(r);
        if (!authorized(r)) return {"", 401};
        if (r.path == "/Items")
            return {items({song("aB"), song("ab"), song("../../evil", "flac", "flac"), song("opus", "ogg", "opus"),
                           song("vorbis", "ogg", "vorbis"), song("six", "flac", "flac", 6), song("alac", "m4a", "alac"),
                           song("denied"), song("cut"), song("noconvert", "ape", "ape"), song("html"),
                           song("list", "mov,mp4,m4a,3gp,3g2,mj2", "aac")})};
        const bool raw = r.path.size() > 7 && r.path.compare(r.path.size() - 7, 7, "/stream") == 0 && r["static"] == "true";
        const bool mp3_out = r.path.size() > 11 && r.path.compare(r.path.size() - 11, 11, "/stream.mp3") == 0;
        if (r.path.rfind("/Audio/", 0) != 0 || (!raw && !mp3_out)) return {"", 404};
        const std::string id = r.path.substr(7, r.path.find('/', 7) == std::string::npos ? std::string::npos : r.path.rfind('/') - 7);
        if (mp3_out && (r["audioCodec"] != "mp3" || r["audioBitRate"] != "320000" || r["audioChannels"] != "2")) return {"", 400};
        if (id == "denied") return {"", 404};
        if (id == "cut") return broken ? Response{mp3(), 200, 1000} : Response{mp3()};
        if (id == "noconvert" && mp3_out) return {"", 403};
        if (id == "html" && raw) return {"<html>sign in</html>"};
        if (id == "../../evil") return {"fLaC" + std::string(50, 'f')};
        if (id == "vorbis") return {ogg("\x01vorbis")};
        if (id == "alac" || id == "list") return {"1234ftypM4A " + std::string(40, 'a')};
        if ((id == "opus" || id == "six") && raw) return {"", 500};
        return {mp3() + id};
    });
    Session x(config(s, "library=0\nplaylist=\n"));
    CHECK(until([&] { return x.lists.size() == 1; }));
    if (x.lists.size() != 1) return;
    const auto t = x.lists.got[0].tracks;
    CHECK(t.size() == 12);
    if (t.size() != 12) return;
    CHECK(fm::server_songs(t[0].id) == &fm::jellyfin_songs() && !fm::server_songs("dQw4w9WgXcQ") && fm::server_songs("plex-1") != &fm::jellyfin_songs());

    // Ids that differ only in upper and lower case are different files.
    const auto a = get(t[0].id), b = get(t[1].id);
    CHECK(a != b && slurp(a) == mp3() + "aB" && slurp(b) == mp3() + "ab" && a.ends_with(L".mp3"));
    // An id can't lead out of the cache folder.
    const fs::path evil = get(t[2].id);
    CHECK(evil.parent_path() == root / "cache" / "jellyfin" && evil.extension() == ".flac");
    CHECK(slurp(get(t[3].id)) == mp3() + "opus");                       // Opus: converted
    CHECK(get(t[4].id).ends_with(L".ogg") && get(t[5].id).ends_with(L".mp3"));   // Vorbis as it is; surround converted
    CHECK(get(t[6].id).ends_with(L".m4a") && get(t[11].id).ends_with(L".m4a"));
    CHECK(get(t[7].id).empty() && in_log("couldn't get Band - Song denied from the server (HTTP 404)"));
    CHECK(get(t[9].id).empty() && in_log("allow audio transcoding"));
    CHECK(slurp(get(t[10].id)) == mp3() + "html");                      // not a song as it is: converted instead
    // A download that breaks off isn't kept; asked for again, it works.
    CHECK(get(t[8].id).empty() && fm::jellyfin_songs().failed(t[8].id));
    broken = false;
    CHECK(slurp(get(t[8].id)) == mp3());
    for (const auto& f : fs::directory_iterator(root / "cache" / "jellyfin")) CHECK(f.path().extension() != ".download");
    for (const Request& r : s.seen())
        if (r.path.rfind("/Audio/", 0) == 0) CHECK(r.header("accept") == "*/*" && r.auth("Token") == kToken);
    // Asked for once each way at most: as it is first, converted only when needed.
    CHECK(s.count("/Audio/opus/stream") == 0 && s.count("/Audio/opus/stream.mp3") == 1);
    CHECK(s.count("/Audio/html/stream") == 1 && s.count("/Audio/html/stream.mp3") == 1);

    // Only what comes up is fetched, once.
    const size_t before = s.seen().size();
    fm::jellyfin_songs().prefetch({t[0].id, t[1].id, ""});
    CHECK(until([&] { return !fm::jellyfin_songs().downloading(t[1].id); }) && s.seen().size() == before);
}

void bitrate_limit()
{
    Server s([](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (r.path == "/Users/AuthenticateByName") return login(r);
        if (r.path == "/Items") return {items({song("low", "mp3", "mp3", 2, 128000), song("high", "flac", "flac", 2, 900000),
                                               song("unknown", "mp3", "mp3", 2, 0)})};
        return {mp3()};
    });
    Session x(config(s, "library=0\nplaylist=\nmax_bitrate=192\n"));
    CHECK(until([&] { return x.lists.size() == 1; }));
    if (x.lists.size() != 1) return;
    CHECK(x.lists.got[0].tracks.size() == 3);
    for (const auto& t : x.lists.got[0].tracks) CHECK(!get(t.id).empty());
    CHECK(s.count("/Audio/low/stream") == 1 && s.count("/Audio/low/stream.mp3") == 0);
    CHECK(s.count("/Audio/high/stream") == 0 && s.count("/Audio/high/stream.mp3") == 1);
    CHECK(s.count("/Audio/unknown/stream.mp3") == 1);
    for (const Request& r : s.seen())
        if (r.path == "/Audio/high/stream.mp3") CHECK(r["audioBitRate"] == "192000");
}

void refused_login()
{
    Server s([](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        return {"Invalid username or password entered.", 401};
    });
    auto c = config(s, "playlist=Mix\n");
    c.password = "wrong";
    Session x(c);
    CHECK(until([&] { return x.lists.size() == 3; }));   // "no songs" for each source, not "checking" forever
    for (const auto& l : x.lists.got) CHECK(l.tracks.empty());
    Sleep(1500);
    CHECK(s.count("/Users/AuthenticateByName") == 1);    // Jellyfin locks the account after a few wrong tries
    CHECK(in_log("wrong username or password") && in_log("off until the game restarts") && !in_log("Invalid username"));
    CHECK(fm::jellyfin_status() == "Wrong username or password, or the account is disabled or locked. Fix it, then restart the game.");
}

void api_key()
{
    const std::string key = "0123456789abcdef0123456789abcdef";
    Server s([&](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (!authorized(r, key)) return {"", 401};
        if (r.path == "/Users") return {R"([{"Name":"other","Id":"u0"},{"Name":"DJ USER&1","Id":"u1"}])"};
        if (r.path == "/Items" && r["userId"] == "u1") return {items({song("k1")})};
        if (r.path == "/Audio/k1/stream") return {mp3() + "k1"};
        return {"", 404};
    });
    {
        auto c = config(s, "library=0\nplaylist=\napi_key=" + key + "\n");
        c.password.clear();
        Session x(c);
        CHECK(until([&] { return x.lists.size() == 1; }));
        CHECK(x.lists.size() == 1 && x.lists.got[0].tracks.size() == 1);
        if (x.lists.size() == 1 && x.lists.got[0].tracks.size() == 1) CHECK(slurp(get(x.lists.got[0].tracks[0].id)) == mp3() + "k1");
        CHECK(s.count("/Users/AuthenticateByName") == 0 && !in_log(key));
    }
    {
        auto c = config(s, "library=0\nplaylist=\napi_key=" + key + "\n");
        c.username = "nobody";
        Session x(c);
        CHECK(until([&] { return x.lists.size() == 1; }));
        CHECK(x.lists.size() == 1 && x.lists.got[0].tracks.empty() && in_log("no user with the name in username="));
    }
    {
        auto c = config(s, "library=0\nplaylist=\napi_key=revoked\n");
        Session x(c);
        CHECK(until([&] { return x.lists.size() == 1; }));
        CHECK(in_log("the server refused the API key"));
        CHECK(fm::jellyfin_status() == "The server refused the API key. Fix it, then restart the game.");
    }
}

// The token is revoked (signed out in Jellyfin's dashboard): the mod logs in again once and carries on; when
// that login is refused too, it stops.
void relogin()
{
    std::atomic<int> logins{0};
    std::atomic<bool> revoked{false}, password_changed{false};
    Server s([&](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (r.path == "/Users/AuthenticateByName") {
            if (password_changed) return {"", 401};
            return login(r, "token" + std::to_string(++logins));
        }
        const std::string now = "token" + std::to_string(logins.load());
        if (!authorized(r, now) || (revoked && now == "token1")) return {"", 401};
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Playlist") {
            revoked = true;   // from now on token1 is refused
            return {items({R"({"Id":"p1","Name":"Mix","MediaType":"Audio"})"})};
        }
        if (r.path == "/Items") return {items({song("r1")})};
        if (r.path == "/Playlists/p1/Items") return {items({song("r2")})};
        return {mp3()};
    });
    auto c = config(s, "library=0\nplaylist=*\n");
    c.relogin_s = 0;
    Session x(c);
    CHECK(until([&] { return x.lists.size() == 2; }));
    CHECK(logins == 2 && x.lists.size() == 2);
    if (x.lists.size() == 2 && x.lists.got[0].tracks.size() == 1 && x.lists.got[1].tracks.size() == 1) {
        CHECK(!get(x.lists.got[1].tracks[0].id).empty());
        // Revoked again, and the password changed meanwhile: off, after one refused try.
        password_changed = true;
        logins = 1;   // token2 is refused now, as token1 was
        CHECK(get(x.lists.got[0].tracks[0].id).empty());
        CHECK(in_log("wrong username or password") && in_log("off until the game restarts"));
        CHECK(s.count("/Users/AuthenticateByName") == 3);
    } else {
        CHECK(!"both lists, with a song each");
    }
}

void server_down_then_up()
{
    int port;
    { Server gone([](const Request&) { return Response{}; }); port = gone.port; }
    auto c = fm::jellyfin_parse("server=127.0.0.1:" + std::to_string(port) + "\nusername=" + kUser + "\npassword=" + kPassword +
                                "\nshuffle=0\nplaylist=*\n");
    c.dir = root.wstring();
    c.retry_s = 1;
    const ULONGLONG t0 = GetTickCount64();
    Session x(c);
    CHECK(GetTickCount64() - t0 < 500);                      // starting never waits for the server
    CHECK(until([] { return in_log("no answer (is Jellyfin running?"); }));
    CHECK(fm::jellyfin_status() == "No answer from the server. Is Jellyfin running, and is Server right? Trying again every 1 s.");
    std::atomic<int> lists{0};
    Server s([&](const Request& r) -> Response {
        if (r.path == "/System/Info/Public") return {public_info()};
        if (r.path == "/Users/AuthenticateByName") return login(r);
        if (r.path == "/Items" && r["IncludeItemTypes"] == "Playlist")
            return {items({R"({"Id":"a","Name":"A","MediaType":"Audio"})", R"({"Id":"b","Name":"B","MediaType":"Audio"})"})};
        // B fails for longer than one round of tries: it comes later, and A isn't added twice.
        if (r.path == "/Playlists/b/Items" && ++lists <= 3) return {"", 503};
        if (r.path.rfind("/Playlists/", 0) == 0 || r.path == "/Items") return {items({song("s1")})};
        return {"", 404};
    }, port);
    CHECK(until([&] { return x.lists.size() == 3; }, 25000));
    CHECK(x.lists.size() == 3 && x.lists.got[0].key == "library" && x.lists.got[1].name == "A" && x.lists.got[2].name == "B");
    CHECK(s.count("/Users/AuthenticateByName") == 1);
    CHECK(until([] { return fm::jellyfin_status().find(": 3 sources on Custom.") != std::string::npos; }));
}

// Closing the game doesn't wait for a server that has stopped answering, whatever it was asked for.
void hanging_server()
{
    for (const std::string hang : {"/System/Info/Public", "/Audio/h/stream"}) {
        std::atomic<bool> over{false};
        Server s([&](const Request& r) -> Response {
            if (r.path == hang) for (int i = 0; i < 1000 && !over; ++i) Sleep(10);
            if (r.path == "/System/Info/Public") return {public_info()};
            if (r.path == "/Users/AuthenticateByName") return login(r);
            return {items({song("h")})};
        });
        ULONGLONG t0;
        {
            Session x(config(s, "library=0\nplaylist=\n"));
            if (hang != "/System/Info/Public") {
                CHECK(until([&] { return x.lists.size() == 1; }));
                if (x.lists.size() && !x.lists.got[0].tracks.empty()) fm::jellyfin_songs().fetch_now(x.lists.got[0].tracks[0].id);
            }
            Sleep(300);
            t0 = GetTickCount64();
        }
        CHECK(GetTickCount64() - t0 < 1000);
        over = true;
    }
}

void not_jellyfin()
{
    Server s([](const Request&) { return Response{"<html>hello</html>"}; });
    {
        Session x(config(s, ""));
        CHECK(until([] { return in_log("isn't a Jellyfin server"); }));
        CHECK(until([] { return fm::jellyfin_status() == "What answers at Server isn't Jellyfin. Check Server. Trying again every 1 s."; }));
        CHECK(x.lists.size() == 0 && s.count("/Users/AuthenticateByName") == 0);
    }
    const ULONGLONG t0 = GetTickCount64();
    fm::jellyfin_stop();                                     // again, and without a start: harmless
    CHECK(GetTickCount64() - t0 < 500);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2 || !fs::create_directories(argv[1])) {
        std::cerr << "Supply a fresh fixture directory.\n";
        return 2;
    }
    root = fs::absolute(argv[1]);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 2;
    const std::pair<const char*, void (*)()> tests[] = {
        {"settings", settings}, {"in-game settings", menu_settings}, {"sources and login", sources_and_login}, {"songs", songs},
        {"bitrate limit", bitrate_limit}, {"refused login", refused_login}, {"API key", api_key},
        {"login again", relogin}, {"server down, then up", server_down_then_up},
        {"hanging server", hanging_server}, {"not a Jellyfin server", not_jellyfin}};
    for (const auto& [name, test] : tests) {
        const int before = failures;
        test();
        std::cout << ' ' << name << (failures == before ? ": PASS\n" : ": FAIL\n");
    }
    // Nothing that can be used to log in is ever in the log.
    CHECK(!in_log(kPassword) && !in_log(kUser) && !in_log(kToken) && !in_log("Token=") && !in_log("\"Pw\""));
    if (failures) std::cerr << logged();
    WSACleanup();
    return failures ? 1 : 0;
}
