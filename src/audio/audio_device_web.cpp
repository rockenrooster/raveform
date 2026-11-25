// The browser build's audio output (docs/WEB.md). SDL's Web Audio device is a ScriptProcessor: the browser asks the page's one
// thread for the next 43 ms every 43 ms, so any frame that runs late is heard as a gap (the owner, 2026-11-24: "very glitchy
// sounding" on Safari and Chrome). Here the band renders at the start of each frame (update(), from App::frame) and the blocks are
// queued in Web Audio ahead of the speaker (AudioBufferSourceNodes at 48 kHz, the browser resampling to its own rate), so the
// audio thread plays on through a late frame. The queue's clock gives exact timestamps (getOutputTimestamp): the stream frame at
// the speaker and when, on performance.now(), which is audioNowNs()'s clock here.
//
// Until the page may play sound (the first tap or key; again after it was away on a phone) the band keeps time by the wall clock,
// silent, so the title moves on; the queue starts from the present at the first tap. A queue that ran dry (a frame later than the
// lead) restarts from the present with a longer lead, up to kMaxLead.
#include <emscripten.h>

#include <chrono>
#include <cstring>

#include "audio/audio_device.h"
#include "core/log.h"

// (JavaScript strings in double quotes: see platform/web/web_glue.cpp)
EM_JS(int, rf_wa_open, (), {
    const AC = window.AudioContext || window.webkitAudioContext;
    if (!AC) return 0;
    let a = Module.rfAudio;
    if (!a) {
        let ctx;
        try {
            ctx = new AC({ latencyHint: "interactive", sampleRate: 48000 });
        } catch (e) {
            ctx = new AC();  // (a browser that cannot run at 48 kHz resamples the 48 kHz blocks itself)
        }
        a = Module.rfAudio = { ctx: ctx, next: 0, anchorTime: 0, anchorFrame: 0 };
        a.out = function() {
            const c = a.ctx;
            if (c.getOutputTimestamp) {
                const t = c.getOutputTimestamp();
                if (t && t.contextTime > 0 && t.performanceTime > 0) return t;
            }
            return { contextTime: c.currentTime - (c.outputLatency || c.baseLatency || 0), performanceTime: performance.now() };
        };
    }
    a.next = 0;
    a.anchorTime = 0;
    if (a.ctx.state !== "running") a.ctx.resume().catch(function() {});
    return 1;
});

EM_JS(int, rf_wa_running, (), {
    const a = Module.rfAudio;
    return a && a.ctx.state === "running" ? 1 : 0;
});

// Seconds queued beyond the next block the context renders (negative: the queue ran dry, or has not started).
EM_JS(double, rf_wa_ahead, (), {
    const a = Module.rfAudio;
    return a.next > 0 ? a.next - a.ctx.currentTime : -1;
});

// Queues `frames` interleaved stereo frames at 48 kHz, the stream's frame `streamFrame` first. A queue that ran dry starts again
// a little after the present, and the anchor (which stream frame plays at which context time) moves there.
EM_JS(void, rf_wa_queue, (const float* data, int frames, double streamFrame), {
    const a = Module.rfAudio;
    const ctx = a.ctx;
    const now = ctx.currentTime;
    if (a.next < now + 0.005) {
        a.next = now + 0.02;
        a.anchorTime = a.next;
        a.anchorFrame = streamFrame;
    }
    const buf = ctx.createBuffer(2, frames, 48000);
    const l = buf.getChannelData(0);
    const r = buf.getChannelData(1);
    const at = data >> 2;
    for (let i = 0; i < frames; ++i) {
        l[i] = HEAPF32[at + 2 * i];
        r[i] = HEAPF32[at + 2 * i + 1];
    }
    const src = ctx.createBufferSource();
    src.buffer = buf;
    src.connect(ctx.destination);
    src.start(a.next);
    a.next += frames / 48000;
});

// The stream frame at the speaker, and the performance.now() time (ms) it is there.
EM_JS(int, rf_wa_timestamp, (double* position, double* timeMs), {
    const a = Module.rfAudio;
    if (!a || !a.anchorTime || a.ctx.state !== "running") return 0;
    const t = a.out();
    HEAPF64[position >> 3] = a.anchorFrame + (t.contextTime - a.anchorTime) * 48000;
    HEAPF64[timeMs >> 3] = t.performanceTime;
    return 1;
});

EM_JS(void, rf_wa_close, (), {
    const a = Module.rfAudio;
    if (a) {
        a.next = 0;
        a.anchorTime = 0;
    }
});

namespace rf {

namespace {
constexpr u32 kRate = 48000;
constexpr u32 kChunk = 1024;                  // frames a block (21 ms)
constexpr double kStartLead = 0.10;           // seconds queued ahead of the speaker
constexpr double kMaxLead = 0.30;
constexpr double kLeadStep = 0.04;            // added after the queue ran dry
}  // namespace

i64 audioNowNs() {
    // (steady_clock is performance.now() in a browser: the clock rf_wa_timestamp's times are on)
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct AudioDevice::Impl {
    AudioRenderFn fn = nullptr;
    void* user = nullptr;
    bool open = false;
    bool queued = false;        // blocks are in the browser's queue (the page may play sound)
    bool muted = false;         // --silent: rendered and queued as silence
    std::atomic<u32> generation{0};
    i64 streamFrames = 0;       // frames rendered since open (the band's stream frames)
    i64 wallStartNs = 0;        // while silent: when the wall clock took over, and the stream frame then
    i64 wallStartFrame = 0;
    double lead = kStartLead;
    u32 underruns = 0;
    CallbackMeter meter;
    float block[kChunk * 2] = {};

    void render() {
        const auto t0 = std::chrono::steady_clock::now();
        fn(user, block, kChunk, 2, kRate);
        if (muted) std::memset(block, 0, sizeof block);
        meter.record(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                     kChunk);
    }
};

void AudioDevice::setMuted(bool on) {
    if (!impl_) impl_ = new Impl();
    impl_->muted = on;
}

bool AudioDevice::open(AudioRenderFn fn, void* user) {
    if (!impl_) impl_ = new Impl();
    if (impl_->open) return true;
    if (!rf_wa_open()) {
        RF_ERR("audio: this browser has no Web Audio");
        return false;
    }
    impl_->fn = fn;
    impl_->user = user;
    impl_->open = true;
    impl_->queued = false;
    impl_->streamFrames = 0;
    impl_->wallStartNs = 0;
    impl_->generation.fetch_add(1, std::memory_order_release);
    RF_LOG("audio: Web Audio, blocks of %u frames at %u Hz queued %.0f ms ahead (up to %.0f ms after a gap)", kChunk, kRate,
           impl_->lead * 1e3, kMaxLead * 1e3);
    return true;
}

void AudioDevice::close() {
    if (!impl_ || !impl_->open) return;
    impl_->open = false;
    rf_wa_close();
}

bool AudioDevice::isOpen() const { return impl_ && impl_->open; }

void AudioDevice::update() {
    Impl* d = impl_;
    if (!d || !d->open || !d->fn) return;
    if (!rf_wa_running()) {
        // Silent (no tap yet, or the page was away): the stream follows the wall clock, a lead ahead, and is not played.
        const i64 now = audioNowNs();
        if (!d->wallStartNs) {
            d->wallStartNs = now;
            d->wallStartFrame = d->streamFrames;
        }
        const i64 due = d->wallStartFrame + static_cast<i64>(static_cast<double>(now - d->wallStartNs) * kRate * 1e-9 + d->lead * kRate);
        for (u32 n = 0; d->streamFrames < due && n < 64; ++n) {  // (at most 1.4 s of catching up a frame)
            d->render();
            d->streamFrames += kChunk;
        }
        d->queued = false;
        return;
    }
    d->wallStartNs = 0;
    double ahead = rf_wa_ahead();
    if (d->queued && ahead < 0.0) {
        // The queue ran dry (a frame later than the lead): it restarts from the present, with a longer lead.
        ++d->underruns;
        if (d->lead < kMaxLead) d->lead = d->lead + kLeadStep < kMaxLead ? d->lead + kLeadStep : kMaxLead;
        if (d->underruns <= 8) RF_LOG("audio: the queue ran dry (%u); %.0f ms ahead from now on", d->underruns, d->lead * 1e3);
    }
    if (ahead < 0.0) ahead = 0.0;
    for (u32 n = 0; ahead < d->lead && n < 32; ++n) {
        d->render();
        rf_wa_queue(d->block, static_cast<int>(kChunk), static_cast<double>(d->streamFrames));
        d->streamFrames += kChunk;
        ahead += static_cast<double>(kChunk) / kRate;
    }
    d->queued = true;
}

AudioStats AudioDevice::stats() const {
    AudioStats s;
    if (!impl_) return s;
    s.callbacks = impl_->meter.callbacks.load(std::memory_order_relaxed);
    s.framesRendered = impl_->meter.frames.load(std::memory_order_relaxed);
    s.worstCallbackMs = static_cast<float>(impl_->meter.worstNs.load(std::memory_order_relaxed) * 1e-6);
    if (!impl_->open) return s;
    s.open = true;
    s.api = "webaudio";
    s.sampleRate = kRate;
    s.channels = 2;
    s.framesPerBurst = kChunk;
    s.bufferFrames = static_cast<u32>(impl_->lead * kRate);
    s.underruns = static_cast<i32>(impl_->underruns);
    return s;
}

void AudioDevice::resetPeaks() {
    if (impl_) impl_->meter.resetRequests.fetch_add(1, std::memory_order_relaxed);
}

bool AudioDevice::timestamp(AudioTimestamp& out) const {
    if (!impl_ || !impl_->open || !impl_->queued) return false;
    double position = 0.0, ms = 0.0;
    if (!rf_wa_timestamp(&position, &ms)) return false;
    out.position = static_cast<i64>(position);
    out.timeNs = static_cast<i64>(ms * 1e6);
    return true;
}

u32 AudioDevice::generation() const { return impl_ ? impl_->generation.load(std::memory_order_acquire) : 0; }

u32 AudioDevice::bufferedFrames() const {
    // (the band's estimate without a timestamp, while silent: the lead the wall clock runs ahead by)
    return impl_ && impl_->open ? static_cast<u32>(impl_->lead * kRate) : 0u;
}

}  // namespace rf
