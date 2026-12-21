#include <vise/offline_core.hpp>
#include <vise.hpp>
#include "../src/menu_vise_pause.hpp"
#include <cstdio>
#include <string_view>

using vise::offline::Core;
using fm::pause_row::api15::PausePage;
#define REQUIRE(x) do { if(!(x)){std::fprintf(stderr,"Failed at %d: %s\n",__LINE__,#x);return 1;} } while(0)

namespace {
const vise_host_api_v1* api{};
int registrations{};
vise_status_t VISE_CALL init(const vise_host_api_v1* h,vise_plugin_info_v1* info){
    api=h;
    return vise::fill_info(info,"radio-test","1","test");
}
vise_status_t add(void*,std::string_view,uint32_t* row) noexcept {
    ++registrations;
    *row=100;
    return VISE_OK;
}
vise_status_t remove(void*,uint32_t) noexcept { return VISE_OK; }
vise_status_t set(void*,uint32_t,bool,bool) noexcept { return VISE_OK; }
}

int main(){
    const Core::PauseMenuBackend backend{nullptr,add,remove,set};
    Core core;
    Core::Plugin plugin(core);
    REQUIRE(plugin.start(init)==VISE_OK);
    REQUIRE(api && api->abi_major==1 && api->abi_minor>=10);
    core.set_pause_menu_backend(&backend);
    PausePage page;
    REQUIRE(page.supported(api));
    REQUIRE(!PausePage::passes_press(api));
    const bool use_host_row=page.supported(api) && PausePage::passes_press(api);
    REQUIRE(!use_host_row);
    REQUIRE(core.dispatch(0.016)==VISE_OK);
    REQUIRE(page.register_on_tick()==PausePage::Result::idle);
    REQUIRE(core.pause_entry_count()==0 && registrations==0);
    plugin.stop();
    std::puts("PASS VISE 0.9.5 routes the radio to its own pause row without registering a host row");
}
