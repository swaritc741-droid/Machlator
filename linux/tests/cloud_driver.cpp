// One game session of a device: driver <data_dir> <Steam mode at start> <Steam mode at the end> <what the game does>
#include "host_cloud.hpp"

#include <unistd.h>

#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    setenv("FAKE_MODE", argv[2], 1);
    machlator::linux_host::cloud_pull(argv[1]);
    if (std::system(argv[4]) != 0) return 3;
    setenv("FAKE_MODE", argv[3], 1);
    // Steam's Stop, then the push this many seconds later.
    if (const char* quit = std::getenv("FAKE_QUIT")) {
        machlator::linux_host::cloud_quit_requested();
        sleep(static_cast<unsigned>(std::atoi(quit)));
    }
    machlator::linux_host::cloud_push();
    return 0;
}
