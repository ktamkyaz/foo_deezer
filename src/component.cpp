#include <SDK/foobar2000.h>
#include <SDK/componentversion.h>
#include "storage.h"
#include "native_services.h"

DECLARE_COMPONENT_VERSION("Deezer", "0.2.1", "Native Deezer Library and Search for foobar2000. \n\n https://github.com/ktamkyaz/foo_deezer MIT");
VALIDATE_COMPONENT_FILENAME("foo_deezer.dll");

namespace foodeez {
namespace {
class Startup : public initquit {
public:
    void on_init() override {
        try {
            auto native = filesystem::g_get_native_path(core_api::get_profile_path());
            auto directory = std::filesystem::path(wide_from_utf8(narrow_to_utf8(native))) / L"foodeez";
            Cache::initialize(directory);
            Sessions::get().initialize(directory);
            sync_deezer_favorites();
        } catch (...) {
            console::print("Foodeez: could not initialize profile storage. Check profile directory permissions and saved sessions.");
        }
    }
};
static initquit_factory_t<Startup> startup_factory;
}
}
