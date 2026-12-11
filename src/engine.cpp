// Three PipeWire streams:
//   mic  — captures the real microphone (near end: your voice + speaker echo)
//   ref  — captures the speaker sink's monitor (far end: what is being played)
//   out  — a virtual Audio/Source node that apps (Discord, OBS, ...) record from
//
// Every 10 ms of mic audio is run through WebRTC's AudioProcessing (AEC3)
// together with the matching 10 ms of speaker audio, and the cleaned result is
// published on the virtual source.

#include "engine.hpp"
#include "ring.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include <algorithm>
#include <cstring>

namespace {

constexpr int kRate = 48000;
constexpr size_t kFrame = kRate / 100;            // 10 ms = 480 samples
constexpr size_t kRefHigh = kRate * 200 / 1000;   // ref backlog that triggers a resync
constexpr size_t kRefTarget = kRate * 40 / 1000;  // ref backlog kept after a resync
constexpr size_t kOutHigh = kRate * 100 / 1000;   // output backlog that triggers a drop
constexpr size_t kOutTarget = kRate * 20 / 1000;  // output backlog kept after a drop

float* buffer_samples(pw_buffer* b, uint32_t* n_samples) {
    spa_data& d = b->buffer->datas[0];
    if (!d.data || !d.chunk) return nullptr;
    *n_samples = d.chunk->size / sizeof(float);
    return static_cast<float*>(SPA_PTROFF(d.data, d.chunk->offset, void));
}

}  // namespace

struct Engine::Impl {
    Engine* owner;
    pw_thread_loop* tl = nullptr;
    pw_stream* mic = nullptr;
    pw_stream* ref = nullptr;
    pw_stream* out = nullptr;

    AecCore core;

    Ring ref_ring{1 << 16};
    Ring out_ring{1 << 16};

    // Only touched from the audio thread.
    float mic_acc[kFrame]{};
    size_t mic_acc_n = 0;
    float ref_frame[kFrame]{};
    float out_frame[kFrame]{};

    EngineStats stats;

    void process_frame();
    void destroy();
};

void Engine::Impl::process_frame() {
    // Keep the ref backlog bounded so the mic/speaker offset stays inside what
    // AEC3's delay estimator can track.
    size_t fill = ref_ring.size();
    if (fill > kRefHigh) {
        ref_ring.skip(fill - kRefTarget);
        stats.ref_resyncs++;
    }
    size_t got = ref_ring.read(ref_frame, kFrame);
    if (got < kFrame) {
        std::memset(ref_frame + got, 0, (kFrame - got) * sizeof(float));
        stats.ref_underruns++;
    }
    stats.ref_fill = ref_ring.size();

    core.process(mic_acc, ref_frame, out_frame, owner->bypass_.load(std::memory_order_relaxed));
    stats.mic_db = core.mic_db.load();
    stats.ref_db = core.ref_db.load();
    stats.out_db = core.out_db.load();
    stats.erle = core.erle.load();
    stats.delay_ms = core.delay_ms.load();

    out_ring.write(out_frame, kFrame);
}

namespace {

void on_mic_process(void* data) {
    auto& d = *static_cast<Engine::Impl*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(d.mic);
    if (!b) return;
    uint32_t n = 0;
    if (const float* p = buffer_samples(b, &n)) {
        for (uint32_t i = 0; i < n;) {
            size_t take = std::min<size_t>(kFrame - d.mic_acc_n, n - i);
            std::memcpy(d.mic_acc + d.mic_acc_n, p + i, take * sizeof(float));
            d.mic_acc_n += take;
            i += take;
            if (d.mic_acc_n == kFrame) {
                d.process_frame();
                d.mic_acc_n = 0;
            }
        }
    }
    pw_stream_queue_buffer(d.mic, b);
}

void on_ref_process(void* data) {
    auto& d = *static_cast<Engine::Impl*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(d.ref);
    if (!b) return;
    uint32_t n = 0;
    if (const float* p = buffer_samples(b, &n)) d.ref_ring.write(p, n);
    pw_stream_queue_buffer(d.ref, b);
}

void on_out_process(void* data) {
    auto& d = *static_cast<Engine::Impl*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(d.out);
    if (!b) return;
    spa_data& sd = b->buffer->datas[0];
    if (sd.data) {
        uint32_t want = sd.maxsize / sizeof(float);
        if (b->requested && b->requested < want) want = b->requested;

        size_t fill = d.out_ring.size();
        if (fill > kOutHigh + want) {
            d.out_ring.skip(fill - kOutTarget - want);
            d.stats.out_drops++;
        }
        auto* p = static_cast<float*>(sd.data);
        size_t got = d.out_ring.read(p, want);
        if (got < want) {
            std::memset(p + got, 0, (want - got) * sizeof(float));
            d.stats.out_underruns++;
        }
        sd.chunk->offset = 0;
        sd.chunk->stride = sizeof(float);
        sd.chunk->size = want * sizeof(float);
    }
    pw_stream_queue_buffer(d.out, b);
}

template <int Idx>
void on_state(void* data, pw_stream_state, pw_stream_state state, const char*) {
    static_cast<Engine::Impl*>(data)->stats.state[Idx] = state;
}

pw_stream_events make_events(void (*process)(void*),
                             void (*state)(void*, pw_stream_state, pw_stream_state, const char*)) {
    pw_stream_events ev{};
    ev.version = PW_VERSION_STREAM_EVENTS;
    ev.process = process;
    ev.state_changed = state;
    return ev;
}

const pw_stream_events mic_events = make_events(on_mic_process, on_state<0>);
const pw_stream_events ref_events = make_events(on_ref_process, on_state<1>);
const pw_stream_events out_events = make_events(on_out_process, on_state<2>);

int connect(pw_stream* s, pw_direction dir) {
    uint8_t buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = kRate;
    info.channels = 1;
    info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
    auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                              PW_STREAM_FLAG_RT_PROCESS);
    return pw_stream_connect(s, dir, PW_ID_ANY, flags, params, 1);
}

struct PwInit {
    PwInit() { pw_init(nullptr, nullptr); }
};

}  // namespace

void Engine::Impl::destroy() {
    if (tl) pw_thread_loop_stop(tl);
    if (out) pw_stream_destroy(out);
    if (ref) pw_stream_destroy(ref);
    if (mic) pw_stream_destroy(mic);
    out = ref = mic = nullptr;
    if (tl) pw_thread_loop_destroy(tl);
    tl = nullptr;
    for (auto& s : stats.state) s = -2;
}

Engine::Engine() {
    static PwInit init;
}

Engine::~Engine() { stop(); }

bool Engine::running() const { return d_ && d_->tl; }

const EngineStats& Engine::stats() const {
    static EngineStats idle;
    return d_ ? d_->stats : idle;
}

void Engine::set_settings(const Settings& s) {
    if (!d_) return;
    d_->core.set_settings(s);
}

void Engine::stop() {
    if (d_) d_->destroy();
    d_.reset();
}

bool Engine::start(const Devices& dev, const Settings& s, std::string* error) {
    stop();
    auto d = std::make_unique<Impl>();
    d->owner = this;

    d->core.reset(s);

    d->tl = pw_thread_loop_new("mic-aec", nullptr);
    if (!d->tl) {
        if (error) *error = "pw_thread_loop_new failed";
        return false;
    }
    pw_loop* loop = pw_thread_loop_get_loop(d->tl);
    const std::string latency = std::to_string(kFrame) + "/" + std::to_string(kRate);

    pw_thread_loop_lock(d->tl);
    pw_properties* p = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Communication",
        PW_KEY_NODE_NAME, "mic_aec.capture", PW_KEY_NODE_DESCRIPTION, "mic-aec microphone input",
        PW_KEY_NODE_LATENCY, latency.c_str(), PW_KEY_NODE_DONT_RECONNECT, "true", nullptr);
    if (!dev.mic.empty()) pw_properties_set(p, PW_KEY_TARGET_OBJECT, dev.mic.c_str());
    d->mic = pw_stream_new_simple(loop, "mic-aec mic", p, &mic_events, d.get());

    p = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE,
                          "Communication", PW_KEY_STREAM_CAPTURE_SINK, "true", PW_KEY_NODE_NAME,
                          "mic_aec.reference", PW_KEY_NODE_DESCRIPTION, "mic-aec speaker reference",
                          PW_KEY_NODE_LATENCY, latency.c_str(), PW_KEY_NODE_DONT_RECONNECT, "true", nullptr);
    if (!dev.ref.empty()) pw_properties_set(p, PW_KEY_TARGET_OBJECT, dev.ref.c_str());
    d->ref = pw_stream_new_simple(loop, "mic-aec reference", p, &ref_events, d.get());

    p = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_NODE_NAME,
                          dev.node_name.c_str(), PW_KEY_NODE_DESCRIPTION, dev.description.c_str(),
                          PW_KEY_NODE_LATENCY, latency.c_str(), nullptr);
    d->out = pw_stream_new_simple(loop, "mic-aec source", p, &out_events, d.get());

    int r = 0;
    bool ok = d->mic && d->ref && d->out;
    if (ok) {
        if ((r = connect(d->mic, PW_DIRECTION_INPUT)) < 0 || (r = connect(d->ref, PW_DIRECTION_INPUT)) < 0 ||
            (r = connect(d->out, PW_DIRECTION_OUTPUT)) < 0)
            ok = false;
    }
    pw_thread_loop_unlock(d->tl);

    if (!ok) {
        if (error) *error = r < 0 ? std::string("stream connect failed: ") + spa_strerror(r)
                                  : "failed to create streams (is PipeWire running?)";
        d->destroy();
        return false;
    }
    if (pw_thread_loop_start(d->tl) < 0) {
        if (error) *error = "failed to start PipeWire thread";
        d->destroy();
        return false;
    }
    d_ = std::move(d);
    return true;
}

const char* stream_state_name(int state) {
    if (state == -2) return "stopped";
    return pw_stream_state_as_string(static_cast<pw_stream_state>(state));
}
