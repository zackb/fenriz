#include "server.hpp"
#include "version.hpp"

#include "log.hpp"
#include "wlr.hpp"

int main(int argc, char** argv) {
    if (fenriz::print_version(argc, argv, "fenriz"))
        return 0;

    fenriz::log::init();

    fenriz::Server server;
    if (!server.start()) {
        wlr_log(WLR_ERROR, "fenriz: failed to start");
        return 1;
    }
    server.run();
    return 0;
}
