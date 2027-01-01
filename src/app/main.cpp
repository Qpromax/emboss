#include "core/session.hpp"
#include "core/terminal.hpp"
#include "core/log.hpp"
#include "emboss/backend.hpp"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void usage(FILE* out) {
    std::fprintf(out,
                 "emboss - run a native app inside a kitty-protocol terminal pane\n"
                 "\n"
                 "usage: emboss [open] <app> [-- <app arguments>...]\n"
                 "\n"
                 "<app> is an application name, bundle identifier, or path to a .app.\n"
                 "Quit with Ctrl+Q inside the pane.\n");
}

}  // namespace

int main(int argc, char** argv) {
    const int helper = emboss::platform_helper_main(argc, argv);
    if (helper >= 0) return helper;

    int index = 1;
    if (index < argc && (std::strcmp(argv[index], "-h") == 0 ||
                         std::strcmp(argv[index], "--help") == 0)) {
        usage(stdout);
        return 0;
    }
    if (index < argc && std::strcmp(argv[index], "open") == 0) ++index;
    if (index >= argc) {
        usage(stderr);
        return 2;
    }

    emboss::AppSpec spec;
    spec.target = argv[index++];
    if (index < argc && std::strcmp(argv[index], "--") == 0) ++index;
    for (; index < argc; ++index) spec.args.emplace_back(argv[index]);

    emboss::Terminal terminal;
    std::string error;
    if (!terminal.open(error)) {
        std::fprintf(stderr, "emboss: %s\n", error.c_str());
        return 1;
    }
    const emboss::TerminalProbe probe = terminal.probe(error);
    if (!probe.graphics) {
        terminal.restore();
        std::fprintf(stderr, "emboss: %s\n", error.c_str());
        return 1;
    }
    const emboss::Geometry geometry = terminal.geometry();
    if (geometry.pxW <= 0 || geometry.pxH <= 0) {
        terminal.restore();
        std::fprintf(stderr,
                     "emboss: terminal did not report its text area size in pixels\n");
        return 1;
    }
    emboss::log_line("probe graphics=%d shm=%d keyboard=%d; viewport px=%dx%d cells=%dx%d "
                     "cell=%dx%d",
                     probe.graphics ? 1 : 0, probe.shm ? 1 : 0, probe.keyboard ? 1 : 0,
                     geometry.pxW, geometry.pxH, geometry.cols, geometry.rows, geometry.cellW,
                     geometry.cellH);
    std::unique_ptr<emboss::IBackend> backend = emboss::make_native_backend();
    if (!backend) {
        terminal.restore();
        std::fprintf(stderr, "emboss: no native backend was compiled in\n");
        return 1;
    }
    return emboss::run_session(terminal, probe, geometry, *backend, spec);
}
