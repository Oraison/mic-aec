// mic-aec command-line front end. See engine.cpp for how it works.
#include "engine.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

namespace {

std::string run(const char* cmd) {
    std::string out;
    if (FILE* f = popen(cmd, "r")) {
        char line[512];
        while (std::fgets(line, sizeof(line), f)) out += line;
        pclose(f);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [options]\n"
                 "  --mic NODE        microphone node name (default: current default source)\n"
                 "  --ref NODE        speaker sink node name (default: current default sink)\n"
                 "  --name NODE       node.name of the virtual mic (default: mic_aec_source)\n"
                 "  --desc TEXT       shown name of the virtual mic (default: Echo-Cancelled Mic)\n"
                 "  --ns LEVEL        noise suppression: off|low|moderate|high|veryhigh (default: off)\n"
                 "  --agc             automatic gain control\n"
                 "  --gain DB         mic gain before processing, in dB (default: 0)\n"
                 "  --no-hpf          disable the high-pass filter\n"
                 "  --bypass          start with echo cancellation off (toggle with SIGUSR1)\n"
                 "  -v, --verbose     print levels and AEC statistics every second\n"
                 "\nNode names: pactl list short sources / pactl list short sinks\n"
                 "GUI: mic-aec-gui\n",
                 argv0);
}

}  // namespace

int main(int argc, char** argv) {
    Engine::Devices dev;
    Settings s;
    bool bypass = false, verbose = false;

    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", k.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (k == "--mic") dev.mic = val();
        else if (k == "--ref") dev.ref = val();
        else if (k == "--name") dev.node_name = val();
        else if (k == "--desc") dev.description = val();
        else if (k == "--ns") {
            std::string v = val();
            if (v == "off") s.ns = -1;
            else if (v == "low") s.ns = 0;
            else if (v == "moderate") s.ns = 1;
            else if (v == "high") s.ns = 2;
            else if (v == "veryhigh") s.ns = 3;
            else { std::fprintf(stderr, "bad --ns level: %s\n", v.c_str()); return 2; }
        }
        else if (k == "--agc") s.agc = true;
        else if (k == "--gain") s.mic_gain_db = std::strtof(val(), nullptr);
        else if (k == "--no-hpf") s.hpf = false;
        else if (k == "--bypass") bypass = true;
        else if (k == "-v" || k == "--verbose") verbose = true;
        else { usage(argv[0]); return 2; }
    }

    // Resolve defaults now, before our virtual source exists, so the mic stream
    // can never end up recording our own output.
    if (dev.mic.empty()) dev.mic = run("pactl get-default-source 2>/dev/null");
    if (dev.ref.empty()) dev.ref = run("pactl get-default-sink 2>/dev/null");
    if (dev.mic == dev.node_name) {
        std::fprintf(stderr, "The default source is %s itself; pass --mic with the real microphone.\n",
                     dev.node_name.c_str());
        return 1;
    }
    std::fprintf(stderr, "mic: %s\nspeaker: %s\nvirtual mic: %s (\"%s\")\n",
                 dev.mic.empty() ? "(default)" : dev.mic.c_str(), dev.ref.empty() ? "(default)" : dev.ref.c_str(),
                 dev.node_name.c_str(), dev.description.c_str());

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);  // before the PipeWire thread starts

    Engine engine;
    engine.set_bypass(bypass);
    std::string err;
    if (!engine.start(dev, s, &err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "running — Ctrl+C to stop, `pkill -USR1 mic-aec` toggles bypass\n");

    for (;;) {
        timespec one{1, 0};
        int sig = sigtimedwait(&set, nullptr, &one);
        if (sig == SIGINT || sig == SIGTERM) break;
        if (sig == SIGUSR1) {
            engine.set_bypass(!engine.bypass());
            std::fprintf(stderr, "echo cancellation %s\n", engine.bypass() ? "OFF (bypass)" : "ON");
            continue;
        }
        if (verbose) {
            auto& st = engine.stats();
            std::fprintf(stderr,
                         "mic %6.1f dB | spk %6.1f dB | out %6.1f dB | ERLE %5.1f dB | delay %4d ms | "
                         "ref fill %3zu ms | ref under/resync %u/%u | out under/drop %u/%u%s\n",
                         st.mic_db.load(), st.ref_db.load(), st.out_db.load(), st.erle.load(), st.delay_ms.load(),
                         st.ref_fill.load() * 1000 / 48000, st.ref_underruns.load(), st.ref_resyncs.load(),
                         st.out_underruns.load(), st.out_drops.load(), engine.bypass() ? "  [BYPASS]" : "");
        }
    }
    engine.stop();
    return 0;
}
