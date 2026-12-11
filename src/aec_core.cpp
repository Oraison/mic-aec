#include "aec_core.hpp"

#include <modules/audio_processing/include/audio_processing.h>

#include <algorithm>
#include <cstring>

namespace {

float to_db(double sumsq, size_t n) {
    if (n == 0 || sumsq <= 0) return -120.f;
    return 10.f * std::log10(static_cast<float>(sumsq / n));
}

double sumsq(const float* p, size_t n) {
    double s = 0;
    for (size_t i = 0; i < n; i++) s += double(p[i]) * p[i];
    return s;
}

webrtc::AudioProcessing::Config make_config(const Settings& s) {
    webrtc::AudioProcessing::Config c;
    c.echo_canceller.enabled = true;
    c.echo_canceller.mobile_mode = false;
    c.high_pass_filter.enabled = s.hpf;
    if (s.ns >= 0) {
        c.noise_suppression.enabled = true;
        c.noise_suppression.level =
            static_cast<webrtc::AudioProcessing::Config::NoiseSuppression::Level>(std::min(s.ns, 3));
    }
    if (s.agc) {
        c.gain_controller2.enabled = true;
        c.gain_controller2.adaptive_digital.enabled = true;
    }
    if (s.mic_gain_db != 0.f) {
        c.pre_amplifier.enabled = true;
        c.pre_amplifier.fixed_gain_factor = std::pow(10.f, s.mic_gain_db / 20.f);
    }
    return c;
}

}  // namespace

AecCore::AecCore() = default;
AecCore::~AecCore() = default;

void AecCore::reset(const Settings& s) {
    apm_.reset(webrtc::AudioProcessingBuilder().Create());
    apm_->ApplyConfig(make_config(s));
    webrtc::StreamConfig sc(kRate, 1);
    webrtc::ProcessingConfig pc{{sc, sc, sc, sc}};
    apm_->Initialize(pc);
    has_pending_ = false;
    sq_mic_ = sq_ref_ = sq_out_ = 0;
    sq_n_ = 0;
    mic_db = ref_db = out_db = -120.f;
    erle = NAN;
    delay_ms = -1;
}

void AecCore::set_settings(const Settings& s) {
    std::lock_guard<std::mutex> lk(pending_mu_);
    pending_ = s;
    has_pending_ = true;
}

void AecCore::process(const float* mic, float* ref, float* out, bool bypass) {
    if (has_pending_.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(pending_mu_, std::try_to_lock);
        if (lk.owns_lock()) {
            apm_->ApplyConfig(make_config(pending_));
            has_pending_ = false;
        }
    }

    sq_mic_ += sumsq(mic, kFrame);
    sq_ref_ += sumsq(ref, kFrame);

    webrtc::StreamConfig sc(kRate, 1);
    float* ref_ch[1] = {ref};
    // Always feed the far end so the filter stays converged while bypassed.
    apm_->ProcessReverseStream(ref_ch, sc, sc, ref_ch);
    if (bypass) {
        std::memcpy(out, mic, kFrame * sizeof(float));
    } else {
        const float* mic_ch[1] = {mic};
        float* out_ch[1] = {out};
        apm_->set_stream_delay_ms(0);
        apm_->ProcessStream(mic_ch, sc, sc, out_ch);
    }

    sq_out_ += sumsq(out, kFrame);
    if (++sq_n_ == 25) {
        size_t n = sq_n_ * kFrame;
        mic_db = to_db(sq_mic_, n);
        ref_db = to_db(sq_ref_, n);
        out_db = to_db(sq_out_, n);
        sq_mic_ = sq_ref_ = sq_out_ = 0;
        sq_n_ = 0;
        auto st = apm_->GetStatistics();
        erle = st.echo_return_loss_enhancement ? float(*st.echo_return_loss_enhancement) : NAN;
        delay_ms = st.delay_ms ? *st.delay_ms : -1;
    }
}
