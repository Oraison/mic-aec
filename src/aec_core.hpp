// Platform-independent part of mic-aec: WebRTC AudioProcessing on 10 ms mono
// frames at 48 kHz, plus level/AEC statistics. Used by the PipeWire engine
// (Linux) and the WASAPI engine (Windows).
#pragma once
#include <atomic>
#include <cmath>
#include <cstddef>
#include <memory>
#include <mutex>

namespace webrtc {
class AudioProcessing;
}

struct Settings {
    int ns = -1;              // -1 off, 0 low .. 3 very high
    bool agc = false;
    bool hpf = true;
    float mic_gain_db = 0.f;  // pre-amplifier, applied before echo cancellation
};

class AecCore {
public:
    static constexpr int kRate = 48000;
    static constexpr size_t kFrame = kRate / 100;  // 10 ms

    AecCore();
    ~AecCore();

    void reset(const Settings& s);
    // Thread-safe; applied from the processing thread at the next frame.
    void set_settings(const Settings& s);

    // Processes one 10 ms frame. ref is modified in place by WebRTC.
    void process(const float* mic, float* ref, float* out, bool bypass);

    // Published every 0.25 s from the processing thread.
    std::atomic<float> mic_db{-120}, ref_db{-120}, out_db{-120};
    std::atomic<float> erle{NAN};
    std::atomic<int> delay_ms{-1};

private:
    std::unique_ptr<webrtc::AudioProcessing> apm_;
    std::mutex pending_mu_;
    Settings pending_;
    std::atomic<bool> has_pending_{false};
    double sq_mic_ = 0, sq_ref_ = 0, sq_out_ = 0;
    size_t sq_n_ = 0;
};
