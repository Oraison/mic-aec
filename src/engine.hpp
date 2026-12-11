// Echo-cancellation engine shared by the CLI and the GUI.
#pragma once
#include "aec_core.hpp"

#include <atomic>
#include <cmath>
#include <memory>
#include <string>

struct EngineStats {
    std::atomic<float> mic_db{-120}, ref_db{-120}, out_db{-120};
    std::atomic<float> erle{NAN};
    std::atomic<int> delay_ms{-1};
    std::atomic<unsigned> ref_underruns{0}, ref_resyncs{0}, out_underruns{0}, out_drops{0};
    std::atomic<size_t> ref_fill{0};
    // pw_stream_state of mic / ref / out (PW_STREAM_STATE_*), -2 = not created
    std::atomic<int> state[3]{-2, -2, -2};
};

class Engine {
public:
    struct Devices {
        std::string mic, ref;  // node names; empty = PipeWire default
        std::string node_name = "mic_aec_source";
        std::string description = "Echo-Cancelled Mic";
    };

    Engine();
    ~Engine();

    // Starts (or restarts) the three streams. Returns false with a message on failure.
    bool start(const Devices& dev, const Settings& s, std::string* error);
    void stop();
    bool running() const;

    void set_bypass(bool on) { bypass_ = on; }
    bool bypass() const { return bypass_; }
    // Applied from the audio thread at the next 10 ms frame.
    void set_settings(const Settings& s);

    const EngineStats& stats() const;

    struct Impl;

private:
    std::unique_ptr<Impl> d_;
    std::atomic<bool> bypass_{false};
};

const char* stream_state_name(int state);
