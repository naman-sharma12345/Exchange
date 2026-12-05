// kx-engine - the KernelX sequencer.
//
//   kx-engine [--instance main] [--data data/main] [--role primary|replica]
//             [--durability none|os|disk] [--scheduler fifo|drr|stride|cancel-first]
//             [--clock wall|external] [--config FILE] [--checkpoint-every N]
//             [--pin CPU] [--mmcss] [--spin] [--quiet]

#include "engine.hpp"

#include "kx/win/error.hpp"
#include "kx/win/shutdown.hpp"

#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage: kx-engine [--instance NAME] [--data DIR] [--role primary|replica]\n"
                 "                 [--durability none|os|disk] [--scheduler fifo|drr|stride|cancel-first]\n"
                 "                 [--clock wall|external] [--config FILE] [--checkpoint-every N]\n"
                 "                 [--pin CPU] [--mmcss] [--spin] [--quiet]\n");
}

}  // namespace

int main(int argc, char** argv) {
    using namespace kx::engine;
    EngineOptions o;
    std::string role = "primary";
    bool data_given = false;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::runtime_error(a + " needs a value");
                }
                return argv[++i];
            };
            if (a == "--instance") {
                o.instance = next();
            } else if (a == "--data") {
                o.data_dir = next();
                data_given = true;
            } else if (a == "--role") {
                role = next();
            } else if (a == "--durability") {
                const auto d = kx::journal::parse_durability(next());
                if (!d) {
                    throw std::runtime_error("durability must be none, os or disk");
                }
                o.durability = *d;
            } else if (a == "--scheduler") {
                const auto p = parse_policy(next());
                if (!p) {
                    throw std::runtime_error("scheduler must be fifo, drr, stride or cancel-first");
                }
                o.policy = *p;
            } else if (a == "--clock") {
                o.external_clock = next() == "external";
            } else if (a == "--config") {
                o.config_file = next();
            } else if (a == "--checkpoint-every") {
                o.checkpoint_every = std::stoull(next());
            } else if (a == "--pin") {
                o.pin_cpu = std::stoi(next());
            } else if (a == "--mmcss") {
                o.mmcss = true;
            } else if (a == "--window") {
                o.window = static_cast<u32>(std::stoul(next()));
            } else if (a == "--spin") {
                o.spin = true;
            } else if (a == "--quiet") {
                o.verbose = false;
            } else if (a == "--help" || a == "-h") {
                usage();
                return 0;
            } else {
                throw std::runtime_error("unknown option " + a);
            }
        }
        if (!data_given) {
            o.data_dir = std::filesystem::path("data") / o.instance;
        }
        kx::win::ShutdownSignal::instance();  // install the console control handler early
        Engine engine(o);
        return role == "replica" ? engine.run_replica() : engine.run_primary();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-engine: %s\n", e.what());
        usage();
        return 1;
    }
}
