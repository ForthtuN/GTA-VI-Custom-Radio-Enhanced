#include <iostream>
#include "../src/radio_hud.hpp"
#include "../src/playlist_input.hpp"
#define REQUIRE(expr) do { if (!(expr)) { std::cerr << "FAIL " << __LINE__ << ": " << #expr << '\n'; return 1; } } while (0)
#include "playlist_hud_checks.inc"
int main() {
    fm::PlaylistSnapshot q; q.entries.resize(3); q.current=1; q.station=2; q.revision=1;
    fm::PlaylistFocus f;
    using P=fm::PlaylistFocus;
    REQUIRE(!f.update(true,2,&q,0,100));
    REQUIRE(!f.update(true,2,&q,P::down,110));
    REQUIRE(!f.update(true,2,&q,0,250) && f.tap_previous && !f.focused);
    REQUIRE(!f.update(true,2,&q,P::down,300));
    REQUIRE(!f.update(true,2,&q,P::down,1000) && f.focused && !f.tap_previous);
    REQUIRE(!f.update(true,2,&q,0,1010));
    REQUIRE(!f.update(true,2,&q,P::down,1020) && f.nav.selected==2);
    REQUIRE(f.update(true,2,&q,P::accept,1030));
    REQUIRE(!f.update(true,2,nullptr,P::accept,1040) && f.capturing());
    REQUIRE(!f.update(true,2,&q,P::cancel,1050) && !f.focused && f.capturing());
    REQUIRE(!f.update(false,2,nullptr,0,1060) && !f.active);
    return check_playlist_hud();
}