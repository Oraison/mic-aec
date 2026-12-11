#include <initguid.h>
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include "wasapi_engine.hpp"
#include "ring.hpp"

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <future>
#include <thread>

namespace {

constexpr int kRate = AecCore::kRate;
constexpr size_t kFrame = AecCore::kFrame;
constexpr size_t kRefHigh = kRate * 200 / 1000;   // ref backlog that triggers a resync
constexpr size_t kRefTarget = kRate * 40 / 1000;  // ref backlog kept after a resync
constexpr size_t kOutHigh = kRate * 100 / 1000;   // output backlog that triggers a drop
constexpr size_t kOutTarget = kRate * 20 / 1000;  // output backlog kept after a drop

template <class T>
class Com {
public:
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { reset(); }
    void reset() {
        if (p_) p_->Release();
        p_ = nullptr;
    }
    T** put() {
        reset();
        return &p_;
    }
    void** put_void() { return reinterpret_cast<void**>(put()); }
    T* operator->() const { return p_; }
    T* get() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }

private:
    T* p_ = nullptr;
};

struct CoTaskStr {
    LPWSTR p = nullptr;
    ~CoTaskStr() { CoTaskMemFree(p); }
};

std::wstring hr_text(const wchar_t* what, HRESULT hr) {
    wchar_t buf[256];
    swprintf(buf, 256, L"%ls 실패 (0x%08lX)", what, static_cast<unsigned long>(hr));
    std::wstring s = buf;
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) s += L" — 장치가 분리되었습니다";
    if (hr == E_ACCESSDENIED) s += L" — 마이크 접근 권한을 확인하세요 (설정 → 개인 정보 → 마이크)";
    return s;
}

// ---------------------------------------------------------------- formats

// KSDATAFORMAT_SUBTYPE_* (defined here: mingw's ksmedia.h only declares them).
const GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

enum class Kind { F32, I16, I24, I32 };

struct Fmt {
    int rate = kRate;
    int ch = 1;
    Kind kind = Kind::F32;
    int block = 4;
};

bool parse_fmt(const WAVEFORMATEX* w, Fmt* f) {
    f->rate = static_cast<int>(w->nSamplesPerSec);
    f->ch = w->nChannels;
    f->block = w->nBlockAlign;
    bool is_float = w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    bool is_pcm = w->wFormatTag == WAVE_FORMAT_PCM;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(w);
        is_float = IsEqualGUID(x->SubFormat, kSubtypeFloat);
        is_pcm = IsEqualGUID(x->SubFormat, kSubtypePcm);
    }
    if (is_float && w->wBitsPerSample == 32) f->kind = Kind::F32;
    else if (is_pcm && w->wBitsPerSample == 16) f->kind = Kind::I16;
    else if (is_pcm && w->wBitsPerSample == 24) f->kind = Kind::I24;
    else if (is_pcm && w->wBitsPerSample == 32) f->kind = Kind::I32;
    else return false;
    return f->ch > 0 && f->rate > 0;
}

float read_sample(const BYTE* p, Kind k) {
    switch (k) {
    case Kind::F32: { float v; std::memcpy(&v, p, 4); return v; }
    case Kind::I16: { int16_t v; std::memcpy(&v, p, 2); return v / 32768.f; }
    case Kind::I24: { int32_t v = (p[0] << 8) | (p[1] << 16) | (p[2] << 24); return v / 2147483648.f; }
    case Kind::I32: { int32_t v; std::memcpy(&v, p, 4); return v / 2147483648.f; }
    }
    return 0;
}

void write_sample(BYTE* p, Kind k, float v) {
    v = std::clamp(v, -1.f, 1.f);
    switch (k) {
    case Kind::F32: std::memcpy(p, &v, 4); break;
    case Kind::I16: { int16_t s = static_cast<int16_t>(v * 32767.f); std::memcpy(p, &s, 2); break; }
    case Kind::I24: {
        int32_t s = static_cast<int32_t>(v * 8388607.f);
        p[0] = s & 0xff; p[1] = (s >> 8) & 0xff; p[2] = (s >> 16) & 0xff;
        break;
    }
    case Kind::I32: { int32_t s = static_cast<int32_t>(v * 2147483647.f); std::memcpy(p, &s, 4); break; }
    }
}

int bytes_per_sample(Kind k) { return k == Kind::I16 ? 2 : k == Kind::I24 ? 3 : 4; }

// Linear-interpolating resampler; only used when Windows can't convert for us.
struct Linear {
    double step = 1, t = 0;
    float prev = 0;
    template <class F>
    void push(float cur, F&& emit) {
        while (t <= 1.0) {
            emit(prev + (cur - prev) * static_cast<float>(t));
            t += step;
        }
        t -= 1.0;
        prev = cur;
    }
};

// Device frames -> mono float at 48 kHz.
struct InConv {
    Fmt f;
    Linear rs;
    void init(const Fmt& fmt) {
        f = fmt;
        rs = Linear{double(f.rate) / kRate};
    }
    void convert(const BYTE* data, UINT32 frames, bool silent, std::vector<float>& out) {
        int bps = bytes_per_sample(f.kind);
        for (UINT32 i = 0; i < frames; i++) {
            float m = 0;
            if (!silent) {
                const BYTE* fr = data + size_t(i) * f.block;
                for (int c = 0; c < f.ch; c++) m += read_sample(fr + c * bps, f.kind);
                m /= f.ch;
            }
            if (f.rate == kRate) out.push_back(m);
            else rs.push(m, [&](float v) { out.push_back(v); });
        }
    }
};

// Mono float at 48 kHz -> interleaved float frames at the device rate/channels.
struct OutConv {
    Fmt f;
    Linear rs;
    void init(const Fmt& fmt) {
        f = fmt;
        rs = Linear{double(kRate) / f.rate};
    }
    void convert(const float* in, size_t n, std::vector<float>& q) {
        auto put = [&](float v) {
            for (int c = 0; c < f.ch; c++) q.push_back(v);
        };
        for (size_t i = 0; i < n; i++) {
            if (f.rate == kRate) put(in[i]);
            else rs.push(in[i], put);
        }
    }
};

// Opens a shared-mode client, preferring 48 kHz mono float converted by Windows.
HRESULT open_client(IMMDevice* dev, bool render, bool loopback, HANDLE event, Com<IAudioClient>& ac, Fmt* fmt,
                    UINT32* buffer_frames) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, ac.put_void());
    if (FAILED(hr)) return hr;

    DWORD flags = AUDCLNT_STREAMFLAGS_NOPERSIST;
    if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    if (event) flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    REFERENCE_TIME dur = render ? 400000 : 2000000;  // 40 ms / 200 ms

    WAVEFORMATEXTENSIBLE want{};
    want.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    want.Format.nChannels = 1;
    want.Format.nSamplesPerSec = kRate;
    want.Format.wBitsPerSample = 32;
    want.Format.nBlockAlign = 4;
    want.Format.nAvgBytesPerSec = kRate * 4;
    want.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    want.Samples.wValidBitsPerSample = 32;
    want.dwChannelMask = SPEAKER_FRONT_CENTER;
    want.SubFormat = kSubtypeFloat;

    hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                        flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, dur, 0,
                        &want.Format, nullptr);
    if (SUCCEEDED(hr)) {
        *fmt = Fmt{};
    } else {
        // Fall back to the engine's mix format and convert ourselves.
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, ac.put_void());
        if (FAILED(hr)) return hr;
        WAVEFORMATEX* mix = nullptr;
        hr = ac->GetMixFormat(&mix);
        if (FAILED(hr)) return hr;
        bool ok = parse_fmt(mix, fmt);
        if (ok) hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, dur, 0, mix, nullptr);
        CoTaskMemFree(mix);
        if (!ok) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (FAILED(hr)) return hr;
    }
    if (event) {
        hr = ac->SetEventHandle(event);
        if (FAILED(hr)) return hr;
    }
    return ac->GetBufferSize(buffer_frames);
}

}  // namespace

// ---------------------------------------------------------------- device list

std::vector<AudioDevice> list_audio_devices(int flow) {
    std::vector<AudioDevice> out;
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                en.put_void())))
        return out;
    Com<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(flow ? eCapture : eRender, DEVICE_STATE_ACTIVE, col.put()))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        Com<IMMDevice> dev;
        if (FAILED(col->Item(i, dev.put()))) continue;
        CoTaskStr id;
        if (FAILED(dev->GetId(&id.p))) continue;
        AudioDevice d{id.p, id.p};
        Com<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.put()))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) d.name = v.pwszVal;
            PropVariantClear(&v);
        }
        out.push_back(std::move(d));
    }
    return out;
}

std::wstring default_audio_device(int flow) {
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                en.put_void())))
        return {};
    Com<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(flow ? eCapture : eRender, eConsole, dev.put()))) return {};
    CoTaskStr id;
    if (FAILED(dev->GetId(&id.p))) return {};
    return id.p;
}

bool is_virtual_cable(const std::wstring& name) {
    std::wstring s = name;
    for (auto& c : s) c = static_cast<wchar_t>(std::towupper(c));
    return s.find(L"CABLE") != std::wstring::npos || s.find(L"VB-AUDIO") != std::wstring::npos ||
           s.find(L"VOICEMEETER") != std::wstring::npos;
}

// ---------------------------------------------------------------- engine

struct WinEngine::Impl {
    WinEngine* owner;
    Devices dev;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::mutex err_mu;
    std::wstring error;
    std::atomic<bool> has_error{false};

    Ring ref_ring{1 << 16};
    Ring out_ring{1 << 16};
    float mic_acc[kFrame]{};
    size_t mic_acc_n = 0;
    float ref_frame[kFrame]{};
    float out_frame[kFrame]{};
    std::vector<float> tmp, dev_q;

    void run(std::promise<std::wstring> started);
    HRESULT pump_capture(IAudioCaptureClient* cc, InConv& conv, bool is_mic);
    HRESULT pump_render(IAudioClient* ac, IAudioRenderClient* rc, OutConv& conv, UINT32 buf_frames);
    void process_frame();
    void fail(const std::wstring& e) {
        std::lock_guard<std::mutex> lk(err_mu);
        error = e;
        has_error = true;
    }
};

void WinEngine::Impl::process_frame() {
    auto& st = owner->stats_;
    size_t fill = ref_ring.size();
    if (fill > kRefHigh) {
        ref_ring.skip(fill - kRefTarget);
        st.ref_resyncs++;
    }
    size_t got = ref_ring.read(ref_frame, kFrame);
    if (got < kFrame) {
        std::memset(ref_frame + got, 0, (kFrame - got) * sizeof(float));
        st.ref_underruns++;
    }
    st.ref_fill = ref_ring.size();
    owner->core_.process(mic_acc, ref_frame, out_frame, owner->bypass_.load(std::memory_order_relaxed));
    out_ring.write(out_frame, kFrame);
}

HRESULT WinEngine::Impl::pump_capture(IAudioCaptureClient* cc, InConv& conv, bool is_mic) {
    UINT32 pkt = 0;
    HRESULT hr;
    while (SUCCEEDED(hr = cc->GetNextPacketSize(&pkt)) && pkt) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = cc->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (FAILED(hr)) return hr;
        tmp.clear();
        conv.convert(data, frames, flags & AUDCLNT_BUFFERFLAGS_SILENT, tmp);
        cc->ReleaseBuffer(frames);

        if (!is_mic) {
            ref_ring.write(tmp.data(), tmp.size());
            continue;
        }
        for (size_t i = 0; i < tmp.size();) {
            size_t take = std::min(kFrame - mic_acc_n, tmp.size() - i);
            std::memcpy(mic_acc + mic_acc_n, tmp.data() + i, take * sizeof(float));
            mic_acc_n += take;
            i += take;
            if (mic_acc_n == kFrame) {
                process_frame();
                mic_acc_n = 0;
            }
        }
    }
    return hr;
}

HRESULT WinEngine::Impl::pump_render(IAudioClient* ac, IAudioRenderClient* rc, OutConv& conv, UINT32 buf_frames) {
    auto& st = owner->stats_;
    UINT32 pad = 0;
    HRESULT hr = ac->GetCurrentPadding(&pad);
    if (FAILED(hr)) return hr;
    UINT32 avail = buf_frames - pad;
    if (!avail) return S_OK;

    size_t fill = out_ring.size();
    if (fill > kOutHigh) {
        out_ring.skip(fill - kOutTarget);
        st.out_drops++;
    }
    const size_t ch = conv.f.ch;
    float chunk[kFrame];
    while (dev_q.size() / ch < avail && out_ring.size()) {
        size_t n = out_ring.read(chunk, kFrame);
        conv.convert(chunk, n, dev_q);
    }
    UINT32 n = static_cast<UINT32>(std::min<size_t>(avail, dev_q.size() / ch));
    // Never let the device buffer run dry: top it up to 10 ms with silence.
    UINT32 min_fill = static_cast<UINT32>(conv.f.rate / 100);
    UINT32 zeros = 0;
    if (pad + n < min_fill) {
        zeros = std::min(avail - n, min_fill - pad - n);
        if (zeros) st.out_underruns++;
    }
    if (!n && !zeros) return S_OK;

    BYTE* data = nullptr;
    hr = rc->GetBuffer(n + zeros, &data);
    if (FAILED(hr)) return hr;
    int bps = bytes_per_sample(conv.f.kind);
    for (size_t i = 0; i < size_t(n) * ch; i++) write_sample(data + i * bps, conv.f.kind, dev_q[i]);
    std::memset(data + size_t(n) * conv.f.block, 0, size_t(zeros) * conv.f.block);
    dev_q.erase(dev_q.begin(), dev_q.begin() + size_t(n) * ch);
    return rc->ReleaseBuffer(n + zeros, 0);
}

void WinEngine::Impl::run(std::promise<std::wstring> started) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task_idx = 0;
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    HANDLE mic_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE out_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::wstring err;
    {
        Com<IMMDeviceEnumerator> en;
        Com<IMMDevice> mic_dev, ref_dev, out_dev;
        Com<IAudioClient> mic_ac, ref_ac, out_ac;
        Com<IAudioCaptureClient> mic_cc, ref_cc;
        Com<IAudioRenderClient> out_rc;
        Fmt mic_fmt, ref_fmt, out_fmt;
        UINT32 mic_buf = 0, ref_buf = 0, out_buf = 0;
        InConv mic_conv, ref_conv;
        OutConv out_conv;

        auto check = [&](HRESULT hr, const wchar_t* what) {
            if (FAILED(hr) && err.empty()) err = hr_text(what, hr);
            return SUCCEEDED(hr);
        };

        bool ok = check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                         __uuidof(IMMDeviceEnumerator), en.put_void()),
                        L"오디오 장치 열거") &&
                  check(en->GetDevice(dev.mic.c_str(), mic_dev.put()), L"마이크 찾기") &&
                  check(en->GetDevice(dev.ref.c_str(), ref_dev.put()), L"스피커 찾기") &&
                  check(en->GetDevice(dev.out.c_str(), out_dev.put()), L"출력 장치 찾기") &&
                  check(open_client(mic_dev.get(), false, false, mic_ev, mic_ac, &mic_fmt, &mic_buf), L"마이크 열기") &&
                  check(open_client(ref_dev.get(), false, true, nullptr, ref_ac, &ref_fmt, &ref_buf),
                        L"스피커 루프백 열기") &&
                  check(open_client(out_dev.get(), true, false, out_ev, out_ac, &out_fmt, &out_buf),
                        L"출력 장치 열기") &&
                  check(mic_ac->GetService(__uuidof(IAudioCaptureClient), mic_cc.put_void()), L"마이크 캡처") &&
                  check(ref_ac->GetService(__uuidof(IAudioCaptureClient), ref_cc.put_void()), L"루프백 캡처") &&
                  check(out_ac->GetService(__uuidof(IAudioRenderClient), out_rc.put_void()), L"출력 렌더");
        if (ok) {
            mic_conv.init(mic_fmt);
            ref_conv.init(ref_fmt);
            out_conv.init(out_fmt);
            tmp.reserve(1 << 14);
            dev_q.reserve(1 << 16);
            ok = check(pump_render(out_ac.get(), out_rc.get(), out_conv, out_buf), L"출력 준비") &&
                 check(out_ac->Start(), L"출력 시작") && check(ref_ac->Start(), L"루프백 시작") &&
                 check(mic_ac->Start(), L"마이크 시작");
        }
        started.set_value(err);

        if (ok) {
            HANDLE events[2] = {mic_ev, out_ev};
            while (!stop.load()) {
                // Loopback has no event while nothing plays, so poll every 5 ms.
                WaitForMultipleObjects(2, events, FALSE, 5);
                HRESULT hr = pump_capture(ref_cc.get(), ref_conv, false);
                if (SUCCEEDED(hr)) hr = pump_capture(mic_cc.get(), mic_conv, true);
                if (SUCCEEDED(hr)) hr = pump_render(out_ac.get(), out_rc.get(), out_conv, out_buf);
                if (FAILED(hr)) {
                    fail(hr_text(L"오디오 처리", hr));
                    break;
                }
            }
            mic_ac->Stop();
            ref_ac->Stop();
            out_ac->Stop();
        }
    }

    CloseHandle(mic_ev);
    CloseHandle(out_ev);
    if (task) AvRevertMmThreadCharacteristics(task);
    CoUninitialize();
    owner->running_ = false;
}

WinEngine::WinEngine() = default;
WinEngine::~WinEngine() { stop(); }

bool WinEngine::start(const Devices& dev, const Settings& s, std::wstring* error) {
    stop();
    if (dev.mic.empty() || dev.ref.empty() || dev.out.empty()) {
        if (error) *error = L"마이크, 스피커, 출력 장치를 모두 선택하세요.";
        return false;
    }
    if (dev.ref == dev.out) {
        if (error) *error = L"스피커와 출력 장치가 같으면 안 됩니다.";
        return false;
    }
    core_.reset(s);
    stats_.ref_underruns = stats_.ref_resyncs = stats_.out_underruns = stats_.out_drops = 0;

    d_ = std::make_unique<Impl>();
    d_->owner = this;
    d_->dev = dev;
    running_ = true;
    std::promise<std::wstring> started;
    auto fut = started.get_future();
    d_->thread = std::thread(&Impl::run, d_.get(), std::move(started));
    std::wstring err = fut.get();
    if (!err.empty()) {
        if (error) *error = err;
        stop();
        return false;
    }
    return true;
}

void WinEngine::stop() {
    if (!d_) return;
    d_->stop = true;
    if (d_->thread.joinable()) d_->thread.join();
    d_.reset();
    running_ = false;
}

bool WinEngine::failed(std::wstring* error) {
    if (!d_ || !d_->has_error) return false;
    std::lock_guard<std::mutex> lk(d_->err_mu);
    if (error) *error = d_->error;
    return true;
}
