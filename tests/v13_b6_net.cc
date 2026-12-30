// Use the original NetcmdRegression assertions and the real retire hooks.
#include "v13_b6_net.inc"

int main(int argc, char** argv) {
    check(argc == 2 && tomo::command_registry_init(false), "netcmd section");
    using R = tomo::NetcmdRegression;
    const std::string_view mode(argv[1]);
    if (mode == "output") R::output();
    else if (mode == "pubsub") R::pubsub();
    else if (mode == "pubsub-timeout") R::pubsub_timeout();
    else if (mode == "suppressed-retire") R::suppressed_retire_scope();
    else if (mode == "receive") R::receive_segments();
    else return 2;
    std::printf("PASS netcmd %s\n", argv[1]);
}
