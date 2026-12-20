// The Jellyfin settings: the menu reads and writes jellyfin.ini, keeping the player's own lines in it.
static int check_jellyfin_live(const fs::path& root) {
    const auto dir=root/L"jellyfin settings";
    fs::create_directories(dir);
    struct Restore {   // remember_position is saved below, and applies at once
        std::wstring dir;
        fm::menu::Actions act;
        bool remember;
        ~Restore(){g_dir=dir;g_menu.act=act;g_cfg.remember_position=remember;}
    } restore{g_dir,g_menu.act,g_cfg.remember_position};
    g_dir=dir.wstring();
    setup_radio_menu();
    put(dir/L"radio.ini","volume=80\r\n");
    const auto jf=dir/L"jellyfin.ini";
    auto field=[](const char* key)->const fm::menu::Field&{return *fm::menu::field(key);};
    std::map<std::string,std::string> m;
    // No jellyfin.ini yet: the defaults, and the first save writes the file.
    REQUIRE(g_menu.act.load(m) && m.at("jellyfin")=="1" && m.at("jellyfin_server").empty() && m.at("jellyfin_playlists")=="1");
    REQUIRE(save_option(field("jellyfin_server"),"","http://192.168.1.20:8096").empty());
    REQUIRE(fs::exists(jf) && fm::jellyfin_parse(get(jf)).server=="http://192.168.1.20:8096");
    REQUIRE(fm::jellyfin_parse(get(jf)).library && fm::menu::values(get(dir/L"radio.ini")).size()==1);
    // The player's own lines stay as they are.
    put(jf,"# mine\r\nserver=http://h:8096\r\nusername=dj\r\npassword=old\r\nplaylist=Road Trip\r\n");
    REQUIRE(g_menu.act.load(m) && m.at("jellyfin_password")=="old" && m.at("jellyfin_playlists")=="0" && m.at("volume")=="80");
    REQUIRE(save_option(field("jellyfin_password"),"old","n ;w#").empty());
    REQUIRE(save_option(field("jellyfin_playlists"),"0","1").empty());
    REQUIRE(get(jf)=="# mine\r\nserver=http://h:8096\r\nusername=dj\r\npassword=n ;w#\r\nplaylist=Road Trip\r\nplaylist=*\r\n");
    REQUIRE(fm::jellyfin_parse(get(jf)).password=="n ;w#");
    // A change made in the file meanwhile is not overwritten.
    REQUIRE(save_option(field("jellyfin_password"),"old","x")==outside_edit);
    // One batch over both files, as Restore all on Sources sends.
    REQUIRE(save_options({{&field("remember_position"),"0","1"},{&field("jellyfin_shuffle"),"1","0"}}).empty());
    REQUIRE(fm::menu::values(get(dir/L"radio.ini")).at("remember_position")=="1" && !fm::jellyfin_parse(get(jf)).shuffle);
    // When either part fails, neither file changes.
    const auto radio_before=get(dir/L"radio.ini"), jf_before=get(jf);
    REQUIRE(!save_options({{&field("remember_position"),"0","1"},{&field("jellyfin_shuffle"),"0","1"}}).empty());
    REQUIRE(!save_options({{&field("remember_position"),"1","0"},{&field("jellyfin_shuffle"),"1","0"}}).empty());
    REQUIRE(get(dir/L"radio.ini")==radio_before && get(jf)==jf_before);
    REQUIRE(radio_before.find("jellyfin")==std::string::npos);
    std::cout<<"PASS Jellyfin settings: jellyfin.ini written, own lines kept, outside edits refused, batches over both files.\n";
    return 0;
}
