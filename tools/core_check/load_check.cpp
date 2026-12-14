// Load levels through core/'s own load_level (the final authority on lift pads).
//
//   c++ -std=c++17 -O1 -I core/include tools/core_check/load_check.cpp \
//       core/build-host/libmarble_core.a -o /tmp/marble_load_check
//   /tmp/marble_load_check levels/*.json
//
// Prints OK/FAIL per file, the core's error text, and each lift as resolved by the core.
// Exit status: 0 when every file loads.
#include <marble/marble.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

int main(int argc, char **argv)
{
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        if (!f) {
            std::printf("FAIL %s: cannot open\n", argv[i]);
            bad++;
            continue;
        }
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string json = ss.str();
        marble::Level level;
        std::string err;
        if (!marble::load_level(json.data(), json.size(), level, err)) {
            std::printf("FAIL %s: %s\n", argv[i], err.c_str());
            bad++;
            continue;
        }
        std::printf("OK   %s: %zu lift(s)\n", argv[i], level.lifts().size());
        for (const marble::Lift &l : level.lifts())
            std::printf("     lift %s pad (%.1f, %.1f) r %.1f mm -> (%.1f, %.1f) on solid %d, z %.1f mm\n", l.id.c_str(),
                        l.pos.x * 1000, l.pos.y * 1000, l.radius * 1000, l.to.x * 1000, l.to.y * 1000, l.to_solid,
                        l.to_z * 1000);
    }
    return bad ? 1 : 0;
}
