// WASAPI front end for AecCore (Windows).
//
//   mic  — shared-mode capture of the real microphone
//   ref  — loopback capture of the speaker endpoint (what is being played)
//   out  — shared-mode render into a virtual cable (e.g. VB-Audio "CABLE Input");
//          apps then record from the cable's other end ("CABLE Output").
#pragma once
#include "aec_core.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct AudioDevice {
    std::wstring id, name;
};

// flow: 0 = render (speakers / cable input), 1 = capture (microphones)
std::vector<AudioDevice> list_audio_devices(int flow);
std::wstring default_audio_device(int flow);
bool is_virtual_cable(const std::wstring& name);

struct WinEngineStats {
    std::atomic<unsigned> ref_underruns{0}, ref_resyncs{0}, out_underruns{0}, out_drops{0};
    std::atomic<size_t> ref_fill{0};
};

class WinEngine {
public:
    struct Devices {
        std::wstring mic, ref, out;  // endpoint IDs
    };

    WinEngine();
    ~WinEngine();

    bool start(const Devices& dev, const Settings& s, std::wstring* error);
    void stop();
    bool running() const { return running_; }
    // Set when the audio thread stopped by itself (device unplugged, ...).
    bool failed(std::wstring* error);

    void set_bypass(bool on) { bypass_ = on; }
    bool bypass() const { return bypass_; }
    void set_settings(const Settings& s) { core_.set_settings(s); }

    const AecCore& core() const { return core_; }
    const WinEngineStats& stats() const { return stats_; }

    struct Impl;

private:
    std::unique_ptr<Impl> d_;
    AecCore core_;
    WinEngineStats stats_;
    std::atomic<bool> bypass_{false};
    std::atomic<bool> running_{false};
};
