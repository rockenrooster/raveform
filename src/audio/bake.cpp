#include "audio/bake.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "audio/dsp.h"
#include "audio/fft.h"
#include "core/log.h"
#include "core/save_file.h"

namespace rf::audio {

namespace {

constexpr double kTau = 2.0 * kPiD;

float* alloc(u32 n) { return static_cast<float*>(std::calloc(n ? n : 1, sizeof(float))); }

void normPeak(float* x, u32 n, float peak = 1.0f) {
    float m = 0.0f;
    for (u32 i = 0; i < n; ++i) m = std::fabs(x[i]) > m ? std::fabs(x[i]) : m;
    if (m > 0.0f) {
        const float g = peak / m;
        for (u32 i = 0; i < n; ++i) x[i] *= g;
    }
}

// musicproto.fade_out: the last int(seconds * SR) samples times linspace(1, 0, n).
void fadeOut(float* x, u32 n, double seconds, double sr) {
    u32 m = framesFor(seconds, sr);
    if (m > n) m = n;
    for (u32 i = 0; i < m; ++i) x[n - m + i] *= m > 1 ? 1.0f - static_cast<float>(i) / static_cast<float>(m - 1) : 1.0f;
}

// sin(2 pi cumsum(f) / SR): the phase includes the current sample's frequency.
struct PhaseSine {
    double phase = 0.0;
    double next(double hz, double sr) {
        phase += hz / sr;
        phase -= std::floor(phase);
        return std::sin(kTau * phase);
    }
};

// sfxproto.sweep: a sine whose frequency glides exponentially from f0 to f1.
void addSweep(float* out, u32 n, double f0, double f1, double tau, double sr, float gain = 1.0f) {
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        out[i] += gain * static_cast<float>(s.next(f1 + (f0 - f1) * std::exp(-t / tau), sr));
    }
}

bool noise(float* out, u32 n, u64 seed, const SpectralShape& shape, double sr) {
    Random rng(seed);
    return filteredNoise(out, n, rng, shape, sr);
}

// sfxproto.lowpass_sweep: the prototype's SVF with an exponential cutoff glide (per-sample tan).
void lowpassSweep(float* x, u32 n, double f0, double f1, double tau, double q, double sr) {
    SvfLowpass f;
    const float k = static_cast<float>(1.0 / q);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = f.tick(x[i], svfG(static_cast<float>(f1 + (f0 - f1) * std::exp(-t / tau)), static_cast<float>(sr)), k);
    }
}

void addSaw(float* out, u32 n, double hz, double sr, float gain) {
    SawOsc o;
    o.dt = static_cast<float>(hz / sr);
    for (u32 i = 0; i < n; ++i) out[i] += gain * o.next();
}

// ---------------------------------------------------------------- musicproto one-shots

float* makeKick(const SoundParams& p, double sr, u32& n, u64 clickSeed = kKickClickSeed) {
    const KickPatch& k = p.kick;
    n = framesFor(0.42, sr);
    float* x = alloc(n);
    float* click = alloc(n);
    if (!x || !click || !noise(click, n, clickSeed, SpectralShape::bandpass(1800.0, 6000.0), sr)) {
        std::free(x);
        std::free(click);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double f = p.kickHz + k.sweepHz * std::exp(-t / k.sweepTau) + k.settleHz * std::exp(-t / k.settleTau);
        const double att = t / k.attack < 1.0 ? t / k.attack : 1.0;
        const double body = s.next(f, sr) * std::exp(-t / k.decay) * att;
        const double c = click[i] * std::exp(-t / k.clickDecay) * k.click;
        x[i] = static_cast<float>(std::tanh(k.drive * (body + c)));
    }
    std::free(click);
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* makeClap(double sr, u32& n) {
    n = framesFor(0.34, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 2, SpectralShape::bandpass(750.0, 3600.0), sr)) {
        std::free(x);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double env = 0.0;
        for (double d : {0.0, 0.011, 0.021})
            if (t >= d) env += std::exp(-(t - d) / 0.006) * 0.8;
        if (t >= 0.030) env += std::exp(-(t - 0.030) / 0.085);
        x[i] = static_cast<float>(x[i] * env);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* makeSnare(double sr, u32& n) {
    n = framesFor(0.24, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 3, SpectralShape::bandpass(1800.0, 8500.0), sr)) {
        std::free(x);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double tone = s.next(185.0 + 140.0 * std::exp(-t / 0.012), sr) * std::exp(-t / 0.07);
        const double nz = x[i] * std::exp(-t / 0.09);
        x[i] = static_cast<float>(std::tanh(1.4 * (0.6 * tone + 0.9 * nz)));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* makeHat(double decay, u64 seed, double sr, u32& n) {
    n = framesFor(decay * 6.0 + 0.02, sr);
    float* metal = alloc(n);
    float* nz = alloc(n);
    if (!metal || !nz || !noise(nz, n, seed, SpectralShape::highpass(7000.0, 3), sr)) {
        std::free(metal);
        std::free(nz);
        return nullptr;
    }
    static const double kMetal[] = {3136.0, 4410.0, 5274.0, 6211.0, 7102.0, 8372.0};
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double m = 0.0;
        for (double f : kMetal) m += std::fmod(f * t, 1.0) < 0.5 ? 1.0 : -1.0;
        metal[i] = static_cast<float>(m);
    }
    if (!spectralFilter(metal, n, SpectralShape::highpass(6500.0, 3), sr)) {
        std::free(metal);
        std::free(nz);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        metal[i] = static_cast<float>((0.6 * metal[i] / 3.0 + 0.4 * nz[i]) * std::exp(-t / decay));
    }
    std::free(nz);
    normPeak(metal, n);
    fadeOut(metal, n, 0.004, sr);
    return metal;
}

float* makeShaker(double sr, u32& n) {
    n = framesFor(0.09, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 9, SpectralShape::bandpass(4500.0, 11000.0), sr)) {
        std::free(x);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(x[i] * (t / 0.006 < 1.0 ? t / 0.006 : 1.0) * std::exp(-t / 0.022));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

float* makePulse(double sr, u32& n) {
    n = framesFor(0.36, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 5, SpectralShape::bandpass(1500.0, 5000.0), sr)) {
        std::free(x);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = s.next(170.0 + 650.0 * std::exp(-t / 0.045), sr) * std::exp(-t / 0.13);
        v += 0.25 * x[i] * std::exp(-t / 0.03);
        x[i] = static_cast<float>(std::tanh(1.5 * v));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* makeImpact(double sr, u32& n) {
    n = framesFor(2.4, sr);
    float* boom = alloc(n);
    float* crash = alloc(n);
    if (!boom || !crash || !noise(boom, n, 6, SpectralShape::bandpass(140.0, 650.0), sr) ||
        !noise(crash, n, 7, SpectralShape::bandpass(3500.0, 11000.0), sr)) {
        std::free(boom);
        std::free(crash);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double sub = s.next(38.0 + 82.0 * std::exp(-t / 0.25), sr) * std::exp(-t / 0.7);
        const double b = boom[i] * std::exp(-t / 0.28) * 0.55;
        const double c = crash[i] * std::exp(-t / 0.65) * 0.30;
        boom[i] = static_cast<float>(std::tanh(1.3 * (sub + b)) + c);
    }
    std::free(crash);
    normPeak(boom, n);
    fadeOut(boom, n, 0.05, sr);
    return boom;
}

float* makeSwell(double seconds, double sr, u32& n) {
    n = framesFor(seconds, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 8, SpectralShape::highpass(2500.0), sr)) {
        std::free(x);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(x[i] * std::exp((t - seconds) / (seconds * 0.28)));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.01, sr);
    return x;
}

// musicproto.make_riser: twelve noise bands from 300 Hz to 9 kHz (bp(fc 0.8, fc 1.25) each, independent
// noise per band and channel) fading in one after another over the Build, times u^1.6. A sum of
// independent band noises with slowly moving gains is synthesised here frame by frame in the frequency
// domain: each 4096-sample frame is a random spectrum whose per-bin variance is the gain-weighted sum of
// the bands' exact |H(f)|^2 (the prototype's magnitude, no bilinear warping), windowed with a sqrt-Hann
// and overlap-added at 50%, which keeps the noise stationary. Same statistics, a fraction of the cost.
float* makeRiser(double seconds, double sr, u32& n) {
    n = framesFor(seconds, sr);
    constexpr u32 kN = 4096, kHop = kN / 2, kBins = kN / 2;
    float* out = alloc(n * 2);
    auto* spec = static_cast<Complex*>(std::malloc(sizeof(Complex) * kN));
    auto* shape = static_cast<float*>(std::malloc(sizeof(float) * 12 * kBins));  // |H_k(f)|^2
    float window[kN];
    if (!out || !spec || !shape) {
        std::free(out);
        std::free(spec);
        std::free(shape);
        return nullptr;
    }
    for (u32 i = 0; i < kN; ++i) window[i] = static_cast<float>(std::sin(kPiD * (i + 0.5) / kN));  // sqrt of a periodic Hann
    for (u32 k = 0; k < 12; ++k) {
        const double fc = 300.0 * std::pow(9000.0 / 300.0, k / 11.0);
        const SpectralShape bp = SpectralShape::bandpass(fc * 0.8, fc * 1.25);
        for (u32 b = 0; b < kBins; ++b) {
            const double g = bp.gain(b * sr / kN);
            shape[k * kBins + b] = static_cast<float>(g * g);
        }
    }
    for (u32 ch = 0; ch < 2; ++ch) {
        Random rng(100 + ch);
        for (i64 start = -static_cast<i64>(kHop); start < static_cast<i64>(n); start += kHop) {
            const double centre = (static_cast<double>(start) + kN / 2) / sr / seconds;  // u at the frame centre
            double weight[12];
            for (u32 k = 0; k < 12; ++k) {
                double gate = (centre - k / 13.0) * 4.0;
                gate = gate < 0.0 ? 0.0 : (gate > 1.0 ? 1.0 : gate);
                const double a = gate * gate * (3.0 - 2.0 * gate);  // the band's amplitude weight
                weight[k] = a * a;
            }
            spec[0] = {0.0, 0.0};
            spec[kBins] = {0.0, 0.0};
            const double scale = std::sqrt(kN / 2.0);
            for (u32 b = 1; b < kBins; ++b) {
                double var = 0.0;
                for (u32 k = 0; k < 12; ++k) var += weight[k] * shape[k * kBins + b];
                const double amp = std::sqrt(var) * scale;
                spec[b] = {rng.gaussian() * amp, rng.gaussian() * amp};
                spec[kN - b] = {spec[b].re, -spec[b].im};
            }
            fftPow2(spec, kN, true);
            for (u32 i = 0; i < kN; ++i) {
                const i64 t = start + static_cast<i64>(i);
                if (t < 0 || t >= static_cast<i64>(n)) continue;
                // Windowed twice (analysis-free synthesis): sqrt-Hann^2 sums to one at 50% overlap.
                out[static_cast<size_t>(t) * 2 + ch] += static_cast<float>(spec[i].re / kN) * window[i];
            }
        }
        for (u32 i = 0; i < n; ++i) out[i * 2 + ch] *= static_cast<float>(std::pow((i / sr) / seconds, 1.6));
    }
    std::free(spec);
    std::free(shape);
    normPeak(out, n * 2);
    return out;
}
// ---------------------------------------------------------------- sfxproto effects

// sfxproto.bell (FM).
void addBell(float* out, u32 cap, u32 at, double hz, double dur, double ratio, double index, double sr, float gain) {
    const u32 n = framesFor(dur, sr);
    const u32 fade = framesFor(0.008, sr) < n ? framesFor(0.008, sr) : n;
    for (u32 i = 0; i < n && at + i < cap; ++i) {
        const double t = i / sr;
        const double mod = std::sin(kTau * hz * ratio * t) * index * std::exp(-t / 0.15);
        double x = std::sin(kTau * hz * t + mod) * std::exp(-t / (dur / 3.5)) * (t / 0.002 < 1.0 ? t / 0.002 : 1.0);
        if (i >= n - fade) x *= fade > 1 ? 1.0 - static_cast<double>(i - (n - fade)) / (fade - 1) : 1.0;
        out[at + i] += gain * static_cast<float>(x);
    }
}

float* sfxKillSmall(double hz, double sr, u32& n) {
    n = framesFor(0.13, sr);
    float* x = alloc(n);
    float* click = alloc(n);
    if (!x || !click || !noise(click, n, static_cast<u64>(hz), SpectralShape::bandpass(2000.0, 7000.0), sr)) {
        std::free(x);
        std::free(click);
        return nullptr;
    }
    addSweep(x, n, hz * 1.6, hz, 0.012, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(std::tanh(1.3 * (x[i] * std::exp(-t / 0.045) + click[i] * std::exp(-t / 0.010) * 0.5)));
    }
    std::free(click);
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* sfxKillMedium(double hz, double sr, u32& n) {
    n = framesFor(0.30, sr);
    float* body = alloc(n);
    float* nz = alloc(n);
    if (!body || !nz || !noise(nz, n, static_cast<u64>(hz) + 1, SpectralShape::bandpass(700.0, 4500.0), sr)) {
        std::free(body);
        std::free(nz);
        return nullptr;
    }
    addSweep(body, n, hz * 2.0, hz, 0.02, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double b = body[i] * std::exp(-t / 0.09);
        const double ring = b * std::sin(kTau * hz * 2.76 * t) * 0.3;
        body[i] = static_cast<float>(std::tanh(1.4 * (b + ring + nz[i] * std::exp(-t / 0.06) * 0.6)));
    }
    std::free(nz);
    normPeak(body, n);
    fadeOut(body, n, 0.008, sr);
    return body;
}

float* sfxKillLarge(double hz, double sr, u32& n) {
    n = framesFor(0.75, sr);
    float* sub = alloc(n);
    float* zap = alloc(n);
    float* crash = alloc(n);
    if (!sub || !zap || !crash || !noise(crash, n, static_cast<u64>(hz) + 2, SpectralShape::bandpass(500.0, 6500.0), sr)) {
        std::free(sub);
        std::free(zap);
        std::free(crash);
        return nullptr;
    }
    addSweep(sub, n, 150.0, 55.0, 0.06, sr);
    addSaw(zap, n, hz, sr, 1.0f);
    lowpassSweep(zap, n, 3000.0, 300.0, 0.07, 1.4, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double v = sub[i] * std::exp(-t / 0.22) + 0.7 * zap[i] * std::exp(-t / 0.16) + crash[i] * std::exp(-t / 0.20) * 0.7;
        sub[i] = static_cast<float>(std::tanh(1.5 * v));
    }
    std::free(zap);
    std::free(crash);
    normPeak(sub, n);
    fadeOut(sub, n, 0.03, sr);
    return sub;
}

float* sfxShard(double hz, double sr, u32& n) {
    n = framesFor(0.10, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    addSweep(x, n, hz * 0.9, hz, 0.010, sr);
    addSweep(x, n, hz * 1.8, hz * 2.0, 0.010, sr, 0.3f);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(x[i] * std::exp(-t / 0.03) * (t / 0.001 < 1.0 ? t / 0.001 : 1.0));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

float* sfxBoost(double sr, u32& n, bool major = false) {
    n = framesFor(1.1, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    const int notes[] = {69, 76, 81, major ? 85 : 84};  // M5: the top note a major third on the major Tracks
    for (int k = 0; k < 4; ++k)
        addBell(x, n, framesFor(k * 0.055, sr), midiHz(notes[k]), 0.55, 3.5, 4.0, sr, static_cast<float>(0.8 + 0.07 * k));
    addBell(x, n, framesFor(0.24, sr), midiHz(100), 0.5, 2.0, 1.5, sr, 0.25f);
    normPeak(x, n);
    return x;
}

float* sfxUpgrade(double sr, u32& n, bool major = false, bool noNinth = false) {
    n = framesFor(1.3, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    const int chord[] = {57, major ? 61 : 60, 64, major ? 68 : 67, 71};  // M5: Amaj9 on the major Tracks (both minor thirds raised)
    for (int m : chord) {
        if (noNinth && m == 71) continue;  // M5 (sound_m5.json effectsInKey): a ninth outside the scale is left out
        addSaw(x, n, midiHz(m), sr, 0.1f);
        addSaw(x, n, midiHz(m) * std::pow(2.0, 8.0 / 1200.0), sr, 0.1f);
    }
    lowpassSweep(x, n, 2600.0, 900.0, 0.5, 0.9, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(x[i] * (t / 0.08 < 1.0 ? t / 0.08 : 1.0) * std::exp(-t / 0.45));
    }
    const int bells[] = {76, major ? 80 : 79, 83, 88};
    for (int k = 0; k < 4; ++k)  // ... and in the arpeggio it becomes the chord's third in that octave (B5 -> C6)
        addBell(x, n, framesFor(0.10 + k * 0.07, sr), midiHz(noNinth && bells[k] == 83 ? 84 : bells[k]), 0.6, 3.5, 4.0, sr, 0.5f);
    normPeak(x, n);
    fadeOut(x, n, 0.05, sr);
    return x;
}

float* sfxDash(double sr, u32& n) {
    n = framesFor(0.24, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    Random rng(41);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(rng.gaussian() * (t / 0.010 < 1.0 ? t / 0.010 : 1.0) * std::exp(-t / 0.060));
    }
    SvfLowpass f;
    const float k = static_cast<float>(1.0 / 1.2);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = f.tick(x[i], svfG(static_cast<float>(600.0 + 5400.0 * (t / 0.11 < 1.0 ? t / 0.11 : 1.0)), static_cast<float>(sr)), k);
    }
    if (!spectralFilter(x, n, SpectralShape::highpass(400.0), sr)) {
        std::free(x);
        return nullptr;
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

float* sfxPerfectDash(double sr, u32& n) {
    u32 nd = 0;
    float* d = sfxDash(sr, nd);
    if (!d) return nullptr;
    const u32 nb = framesFor(0.75, sr);
    n = nd > nb ? nd : nb;
    float* x = alloc(n);
    if (!x) {
        std::free(d);
        return nullptr;
    }
    for (u32 i = 0; i < nd; ++i) x[i] = d[i];
    std::free(d);
    addBell(x, n, 0, 1318.5, 0.75, 2.0, 2.0, sr, 0.6f);
    normPeak(x, n);
    return x;
}

float* sfxHit(double sr, u32& n) {
    n = framesFor(0.62, sr);
    float* growl = alloc(n);
    float* nz = alloc(n);
    if (!growl || !nz || !noise(nz, n, 43, SpectralShape::bandpass(300.0, 5000.0), sr)) {
        std::free(growl);
        std::free(nz);
        return nullptr;
    }
    double ph = 0.0;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        ph += (55.0 + 165.0 * std::exp(-t / 0.10)) / sr;
        growl[i] = static_cast<float>(2.0 * (ph - std::floor(ph)) - 1.0);
    }
    lowpassSweep(growl, n, 2500.0, 200.0, 0.12, 1.6, sr);
    float* thud = alloc(n);
    if (!thud) {
        std::free(growl);
        std::free(nz);
        return nullptr;
    }
    addSweep(thud, n, 120.0, 45.0, 0.05, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double g = std::tanh(3.0 * growl[i]) * std::exp(-t / 0.20);
        growl[i] = static_cast<float>(0.7 * g + 0.6 * nz[i] * std::exp(-t / 0.08) + 0.8 * thud[i] * std::exp(-t / 0.18));
    }
    std::free(nz);
    std::free(thud);
    normPeak(growl, n);
    fadeOut(growl, n, 0.03, sr);
    return growl;
}

float* sfxInhale(double dur, double sr, u32& n) {
    n = framesFor(dur, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 44, SpectralShape::highpass(1500.0), sr)) {
        std::free(x);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr, u = t / dur;
        const double rise = s.next(180.0 + 720.0 * u * u, sr) * u * u * 0.4;
        x[i] = static_cast<float>(x[i] * std::exp((t - dur) / (dur * 0.3)) + rise);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.006, sr);
    return x;
}

float* sfxNovaBlast(double sr, u32& n) {
    float* imp = makeImpact(sr, n);
    float* burst = imp ? alloc(n) : nullptr;
    if (!imp || !burst || !noise(burst, n, 45, SpectralShape::bandpass(200.0, 8000.0), sr)) {
        std::free(imp);
        std::free(burst);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) imp[i] += static_cast<float>(burst[i] * std::exp(-(i / sr) / 0.12) * 0.8);
    std::free(burst);
    normPeak(imp, n);
    return imp;
}

float* sfxSpawn(double hz, double sr, u32& n) {
    const double dur = 0.5;
    n = framesFor(dur, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr, u = t / dur;
        x[i] = static_cast<float>((std::sin(kTau * hz * t) + 0.3 * std::sin(kTau * hz * 2.0 * t)) * u * u * u);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

float* sfxTone(double hz, double dur, double tau, double fade, double sr, u32& n) {
    n = framesFor(dur, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(std::sin(kTau * hz * t) * std::exp(-t / tau));
    }
    fadeOut(x, n, fade, sr);
    return x;
}

float* sfxEnemyShot(double sr, u32& n) {
    n = framesFor(0.09, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    SquareOsc o;
    o.dt = static_cast<float>(180.0 / sr);
    for (u32 i = 0; i < n; ++i) x[i] = o.next();
    if (!spectralFilter(x, n, SpectralShape::lowpass(1500.0), sr)) {
        std::free(x);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) x[i] = static_cast<float>(x[i] * std::exp(-(i / sr) / 0.03));
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

float* sfxElite(double sr, u32& n) {
    n = framesFor(1.3, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    for (int m : {45, 52}) {
        addSaw(x, n, midiHz(m), sr, 0.25f);
        addSaw(x, n, midiHz(m) * std::pow(2.0, 12.0 / 1200.0), sr, 0.25f);
    }
    lowpassSweep(x, n, 1400.0, 500.0, 0.3, 1.2, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = x[i] * (t / 0.02 < 1.0 ? t / 0.02 : 1.0) * std::exp(-t / 0.5);
        v += 0.5 * std::sin(kTau * midiHz(33) * t) * std::exp(-t / 0.4);
        x[i] = static_cast<float>(std::tanh(1.6 * v));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.05, sr);
    return x;
}

float* sfxTwoNote(double a, double b, double da, double db, bool soft, double sr, u32& n) {
    const u32 na = framesFor(da, sr), nb = framesFor(db, sr);
    n = na + nb;
    float* x = alloc(n);
    if (!x) return nullptr;
    for (u32 i = 0; i < na; ++i) x[i] = static_cast<float>(std::sin(kTau * a * (i / sr)) * std::exp(-(i / sr) / (da * 0.6)));
    for (u32 i = 0; i < nb; ++i) x[na + i] = static_cast<float>(std::sin(kTau * b * (i / sr)) * std::exp(-(i / sr) / (db * 0.5)));
    fadeOut(x, na, 0.004, sr);
    fadeOut(x + na, nb, 0.006, sr);
    if (soft) {
        for (u32 i = 0; i < na; ++i)
            x[i] += static_cast<float>(0.25 * std::sin(kTau * 2.0 * a * (i / sr)) * std::exp(-(i / sr) / (da * 0.4)));
        for (u32 i = 0; i < nb; ++i)
            x[na + i] += static_cast<float>(0.25 * std::sin(kTau * 2.0 * b * (i / sr)) * std::exp(-(i / sr) / (db * 0.4)));
    }
    normPeak(x, n);
    return x;
}

float* sfxGameOver(double sr, u32& n, bool major = false) {
    n = framesFor(2.6, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    const int notes[] = {81, 76, major ? 73 : 72, 69, 64, 57};
    for (int k = 0; k < 6; ++k)
        addBell(x, n, framesFor(k * 0.13, sr), midiHz(notes[k]), 0.9, 2.0, 2.5, sr, static_cast<float>(1.0 - 0.08 * k));
    const u32 nb = framesFor(1.4, sr), at = framesFor(0.78, sr);
    PhaseSine s;
    for (u32 i = 0; i < nb && at + i < n; ++i) {
        const double t = i / sr;
        x[at + i] += static_cast<float>(s.next(35.0 + 55.0 * std::exp(-t / 0.12), sr) * std::exp(-t / 0.45) * 0.9);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.1, sr);
    return x;
}

// ---------------------------------------------------------------- M5: sound_m5.json "recipes"

// tom: the pulse voice at a note: a sine from 4.8 x the note to the note in 45 ms, 130 ms decay, with its noise tick.
float* recTom(double hz, double sr, u32& n) {
    n = framesFor(0.36, sr);
    float* x = alloc(n);
    if (!x || !noise(x, n, 5, SpectralShape::bandpass(1500.0, 5000.0), sr)) {
        std::free(x);
        return nullptr;
    }
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = s.next(hz + 3.8 * hz * std::exp(-t / 0.045), sr) * std::exp(-t / 0.13);
        v += 0.25 * x[i] * std::exp(-t / 0.03);
        x[i] = static_cast<float>(std::tanh(1.5 * v));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// Gravity Rounds' thup: a soft low sine from 180 to 120 Hz, 40 ms.
float* recThup(double sr, u32& n) {
    n = framesFor(0.2, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(s.next(120.0 + 60.0 * std::exp(-t / 0.015), sr) * std::exp(-t / 0.04) * (t / 0.002 < 1.0 ? t / 0.002 : 1.0));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// sub_drop: the impact's sine alone, 120 -> 38 Hz, 700 ms.
float* recSubDrop(double sr, u32& n) {
    n = framesFor(2.4, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    PhaseSine s;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(s.next(38.0 + 82.0 * std::exp(-t / 0.25), sr) * std::exp(-t / 0.7));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.05, sr);
    return x;
}

// zap: the medium kill without its noise: a sine from twice the pitch to the pitch, 90 ms, ring-modulated at 2.76 x.
float* recZap(double hz, double sr, u32& n) {
    n = framesFor(0.30, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    addSweep(x, n, hz * 2.0, hz, 0.02, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double b = x[i] * std::exp(-t / 0.09);
        x[i] = static_cast<float>(std::tanh(1.4 * (b + b * std::sin(kTau * hz * 2.76 * t) * 0.3)));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// glass: three sines at 3, 4.2 and 5.4 x a note of the seventh octave, 60 ms.
float* recGlass(double hz, double sr, u32& n) {
    n = framesFor(0.25, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = 0.0;
        for (double m : {3.0, 4.2, 5.4}) v += hz * m < 0.45 * sr ? std::sin(kTau * hz * m * t) : 0.0;
        x[i] = static_cast<float>(v * std::exp(-t / 0.06) * (t / 0.001 < 1.0 ? t / 0.001 : 1.0));
    }
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

// woodblock: a sine falling from 1 kHz to 700 Hz in 8 ms, 35 ms decay, with a 3 kHz click.
float* recWoodblock(double sr, u32& n) {
    n = framesFor(0.15, sr);
    float* x = alloc(n);
    float* click = alloc(n);
    if (!x || !click || !noise(click, n, 46, SpectralShape::bandpass(2500.0, 3600.0), sr)) {
        std::free(x);
        std::free(click);
        return nullptr;
    }
    addSweep(x, n, 1000.0, 700.0, 0.008 / 3.0, sr);
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        x[i] = static_cast<float>(x[i] * std::exp(-t / 0.035) + 0.5 * click[i] * std::exp(-t / 0.002));
    }
    std::free(click);
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

// sweep: the Dash's noise through a low-pass opening (600 Hz -> 6 kHz) or closing over one second (stretched to the
// time asked for by the playback rate).
float* recSweep(bool closing, double sr, u32& n) {
    n = framesFor(1.0, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    Random rng(closing ? 48 : 47);
    SvfLowpass f;
    const float k = static_cast<float>(1.0 / 1.2);
    for (u32 i = 0; i < n; ++i) {
        const double u = static_cast<double>(i) / n;
        const double fc = closing ? 6000.0 * std::pow(0.1, u) : 600.0 * std::pow(10.0, u);
        const double env = closing ? std::exp(-u * 3.0) : std::min(1.0, (1.0 - u) * 20.0) * (0.3 + 0.7 * u);
        x[i] = f.tick(static_cast<float>(rng.gaussian() * env), svfG(static_cast<float>(fc), static_cast<float>(sr)), k);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// rev_cymbal: the impact's crash reversed (it ends at full level, faded in from silence).
float* recRevCymbal(double sr, u32& n) {
    n = framesFor(2.4, sr);
    float* c = alloc(n);
    float* x = alloc(n);
    if (!c || !x || !noise(c, n, 7, SpectralShape::bandpass(3500.0, 11000.0), sr)) {
        std::free(c);
        std::free(x);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) x[n - 1 - i] = static_cast<float>(c[i] * std::exp(-(i / sr) / 0.65));
    std::free(c);
    normPeak(x, n);
    return x;
}

// whoosh: noise through a band-pass sweeping 400 Hz -> 3 kHz over a second (and back over another for a return; M5, the
// Comet: mode 2 is the return alone, 3 kHz -> 400 Hz).
float* recWhoosh(int mode, double sr, u32& n) {
    const bool back = mode == 1;
    n = framesFor(back ? 2.0 : 1.0, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    Random rng(mode == 0 ? 49 : (mode == 1 ? 50 : 51));
    float ic1 = 0.0f, ic2 = 0.0f;
    const float k = 1.0f / 1.5f;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double u = back ? (t < 1.0 ? t : 2.0 - t) : (mode == 2 ? 1.0 - t : t);  // 0..1 (..0)
        const double fc = 400.0 * std::pow(3000.0 / 400.0, u);
        const SvfCoefs c = svfCoefs(svfG(static_cast<float>(fc), static_cast<float>(sr)), k);
        const float v0 = static_cast<float>(rng.gaussian());
        const float v3 = v0 - ic2, v1 = c.a1 * ic1 + c.a2 * v3, v2 = ic2 + c.a2 * ic1 + c.a3 * v3;
        ic1 = 2.0f * v1 - ic1;
        ic2 = 2.0f * v2 - ic2;
        const double env = std::sin(kPiD * (back ? t / 2.0 : t));  // swells and fades with the pass
        x[i] = static_cast<float>(v1 * env);
    }
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// M5 (appended): rim shot: a short wooden click at a note: a sine at the note (25 ms) and one at 2.45 x it (12 ms) over a
// 1.5 ms click of 2.5-6 kHz noise, through a light tanh (Carom King's walls).
float* recRimShot(double hz, double sr, u32& n) {
    n = framesFor(0.12, sr);
    float* x = alloc(n);
    float* click = alloc(n);
    if (!x || !click || !noise(click, n, 52, SpectralShape::bandpass(2500.0, 6000.0), sr)) {
        std::free(x);
        std::free(click);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double v = std::sin(kTau * hz * t) * std::exp(-t / 0.025) + 0.5 * std::sin(kTau * hz * 2.45 * t) * std::exp(-t / 0.012) +
                         0.6 * click[i] * std::exp(-t / 0.0015);
        x[i] = static_cast<float>(std::tanh(1.6 * v));
    }
    std::free(click);
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

// M5, the fights' pending sounds (appended). A glass crack (traits.md Splitting): a 3 ms burst of 3-9 kHz noise, then the
// glass's three sines (3, 4.2, 5.4 x a note of the seventh octave) slightly detuned against each other, 90 ms.
float* recCrack(double hz, double sr, u32& n) {
    n = framesFor(0.3, sr);
    float* x = alloc(n);
    float* burst = alloc(n);
    if (!x || !burst || !noise(burst, n, 53, SpectralShape::bandpass(3000.0, 9000.0), sr)) {
        std::free(x);
        std::free(burst);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = 0.0;
        for (double m : {3.0, 4.23, 5.37}) v += hz * m < 0.45 * sr ? std::sin(kTau * hz * m * t) : 0.0;
        v *= 0.6 * std::exp(-t / 0.09) * (t / 0.002 < 1.0 ? t / 0.002 : 1.0);
        v += 1.4 * burst[i] * std::exp(-t / 0.003);
        x[i] = static_cast<float>(v);
    }
    std::free(burst);
    normPeak(x, n);
    fadeOut(x, n, 0.006, sr);
    return x;
}

// Play test 3 (GAME_DESIGN 7.6, appended): a shot on a weak point, a bright tick at a note: the note's sine (25 ms) with its
// second and third harmonics (8 and 6 ms) over a 1 ms click of 4-10 kHz noise, a 0.5 ms attack.
float* recTick(double hz, double sr, u32& n) {
    n = framesFor(0.12, sr);
    float* x = alloc(n);
    float* click = alloc(n);
    if (!x || !click || !noise(click, n, 56, SpectralShape::bandpass(4000.0, 10000.0), sr)) {
        std::free(x);
        std::free(click);
        return nullptr;
    }
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        double v = std::sin(kTau * hz * t) * std::exp(-t / 0.025);
        if (hz * 2.0 < 0.45 * sr) v += 0.35 * std::sin(kTau * hz * 2.0 * t) * std::exp(-t / 0.008);
        if (hz * 3.0 < 0.45 * sr) v += 0.3 * std::sin(kTau * hz * 3.0 * t) * std::exp(-t / 0.006);
        v = v * (t / 0.0005 < 1.0 ? t / 0.0005 : 1.0) + 0.8 * click[i] * std::exp(-t / 0.001);
        x[i] = static_cast<float>(v);
    }
    std::free(click);
    normPeak(x, n);
    fadeOut(x, n, 0.004, sr);
    return x;
}

// A shot on armour, a dull low knock: a sine falling 220 -> 150 Hz (6 ms), 25 ms, a woody partial at 2.3 x it (15 ms) and a
// 4 ms thud of 250-1200 Hz noise, through a light tanh. No pitch of the key: armour gives nothing back.
float* recKnock(double sr, u32& n) {
    n = framesFor(0.18, sr);
    float* x = alloc(n);
    float* thud = alloc(n);
    if (!x || !thud || !noise(thud, n, 57, SpectralShape::bandpass(250.0, 1200.0), sr)) {
        std::free(x);
        std::free(thud);
        return nullptr;
    }
    PhaseSine s, w;
    for (u32 i = 0; i < n; ++i) {
        const double t = i / sr;
        const double hz = 150.0 + 70.0 * std::exp(-t / 0.006);
        double v = s.next(hz, sr) * std::exp(-t / 0.025) + 0.7 * w.next(hz * 2.3, sr) * std::exp(-t / 0.015);
        v = v * (t / 0.001 < 1.0 ? t / 0.001 : 1.0) + 0.9 * thud[i] * std::exp(-t / 0.004);
        x[i] = static_cast<float>(std::tanh(1.3 * v));
    }
    std::free(thud);
    normPeak(x, n);
    fadeOut(x, n, 0.008, sr);
    return x;
}

// The crackle as a one-shot (sound_m5.json recipes.crackle: 5 ms bursts of 2 to 6 kHz noise at a given density), a second
// long: flat (about 40 bursts a second, Volatile's mark) or swelling (density 6 -> 90 a second and level 0.15 -> 1 toward its
// end, which is the loudest: the Weaver's cage going off).
float* recCrackle(bool swell, double sr, u32& n) {
    n = framesFor(1.0, sr);
    float* x = alloc(n);
    if (!x) return nullptr;
    Random rng(swell ? 55 : 54);
    const float k = 1.0f / 0.9f;
    const SvfCoefs c = svfCoefs(svfG(3500.0f, static_cast<float>(sr)), k);
    float bp1 = 0.0f, bp2 = 0.0f, env = 0.0f;
    u32 burst = 0, gap = 0;
    for (u32 i = 0; i < n; ++i) {
        const double u = static_cast<double>(i) / n;
        const double density = swell ? 6.0 + 84.0 * u * u : 40.0;
        if (!burst) {
            if (gap) {
                --gap;
            } else {
                burst = framesFor(0.005, sr);
                env = 1.0f;
                gap = static_cast<u32>(-std::log(1.0 - rng.uniform()) * sr / density);
            }
        }
        float in = 0.0f;
        if (burst) {
            --burst;
            in = static_cast<float>(rng.uniform() * 2.0 - 1.0) * 1.7320508f * env;
            env *= 0.99f;
        }
        const float v3 = in - bp2, v1 = c.a1 * bp1 + c.a2 * v3, v2 = bp2 + c.a2 * bp1 + c.a3 * v3;
        bp1 = 2.0f * v1 - bp1;
        bp2 = 2.0f * v2 - bp2;
        x[i] = v1 * static_cast<float>(swell ? 0.15 + 0.85 * u : (u < 0.8 ? 1.0 : 1.0 - (u - 0.8) / 0.2));
    }
    normPeak(x, n);
    if (!swell) fadeOut(x, n, 0.02, sr);
    return x;
}

// A one-shot reversed (the Dash's sweep for the Mirror Mimic's late copy): it ends at full level.
float* reversed(float* x, u32 n) {
    if (!x) return nullptr;
    for (u32 i = 0; i < n / 2; ++i) {
        const float t = x[i];
        x[i] = x[n - 1 - i];
        x[n - 1 - i] = t;
    }
    return x;
}

}  // namespace

i32 SampleBank::recipe(Recipe r, i32 midi, u16 tag) const {
    const u32 k = static_cast<u32>(r);
    if (k >= kRecipeCount || !recipeCount_[k]) return -1;
    i32 best = -1;
    i32 bestDist = 1 << 30;
    for (u32 i = 0; i < recipeCount_[k]; ++i) {
        const i32 id = recipeFirst_[k] + static_cast<i32>(i);
        if (samples_[id].tag != tag) continue;
        const i32 d = midi < 0 || samples_[id].midi < 0 ? 0 : std::abs(samples_[id].midi - midi);
        if (d < bestDist) {
            bestDist = d;
            best = id;
        }
    }
    return best;
}

float* bakeKickWithSeed(const SoundParams& params, double sampleRate, u64 seed, u32& frames) {
    return makeKick(params, sampleRate, frames, seed);
}

const char* sfxName(Sfx s) {
    static const char* const kNames[] = {"kill_small", "kill_medium", "kill_large", "shard",   "boost",      "upgrade",
                                         "dash",       "perfect",     "hit",        "inhale",  "blast",      "spawn",
                                         "tick",       "enemy_shot",  "elite",      "ui_tick", "ui_confirm", "ui_back",
                                         "shield",     "game_over"};
    const u32 i = static_cast<u32>(s);
    return i < countOf(kNames) ? kNames[i] : "?";
}

float sfxLevel(Sfx s) {
    // sfxproto.LEVEL; the interface sounds and game over are not in it: the effect sheet plays them at 0.5.
    static const float kLevels[] = {0.13f, 0.22f, 0.40f, 0.085f, 0.30f, 0.34f, 0.22f, 0.20f, 0.55f, 0.30f,
                                    0.70f, 0.10f, 0.05f, 0.07f,  0.34f, 0.5f,  0.5f,  0.5f,  0.5f,  0.6f};
    const u32 i = static_cast<u32>(s);
    return i < countOf(kLevels) ? kLevels[i] : 0.0f;
}

SampleBank::~SampleBank() { release(); }

void SampleBank::release() {
    for (u32 i = 0; i < count_; ++i) std::free(samples_[i].data);
    count_ = 0;
    bytes_ = 0;
    riserCount_ = 0;
}

i32 SampleBank::add(float* data, u32 frames, u8 channels, i16 midi, u16 tag, const char* name) {
    if (!data || count_ >= kMaxSamples) {
        std::free(data);
        return -1;
    }
    Sample& s = samples_[count_];
    s.data = data;
    s.frames = frames;
    s.channels = channels;
    s.midi = midi;
    s.tag = tag;
    std::snprintf(s.name, sizeof s.name, "%s", name);
    bytes_ += static_cast<u64>(frames) * channels * sizeof(float);
    return static_cast<i32>(count_++);
}

i32 SampleBank::riser(u32 track, u32 bars) const {
    // The exact length, else the nearest one baked for the Track (the caller stretches it).
    i32 best = -1;
    u32 bestDist = ~0u;
    for (u32 i = 0; i < riserCount_; ++i) {
        // M5: a riser still being baked behind the game (bakeDeferred) is not there yet.
        if (risers_[i].track != track || !riserReady_[i].load(std::memory_order_acquire)) continue;
        const u32 d = risers_[i].bars > bars ? risers_[i].bars - bars : bars - risers_[i].bars;
        if (d < bestDist) {
            bestDist = d;
            best = risers_[i].id;
        }
    }
    return best;
}

i32 SampleBank::sfx(Sfx kind, i32 midi) const {
    const u32 k = static_cast<u32>(kind);
    if (k >= kSfxCount || !sfxCount_[k]) return -1;
    i32 best = sfxFirst_[k];
    if (midi < 0) return best;
    i32 bestDist = 1 << 30;
    for (u32 i = 0; i < sfxCount_[k]; ++i) {
        const i32 id = sfxFirst_[k] + static_cast<i32>(i);
        const i32 d = samples_[id].midi > midi ? samples_[id].midi - midi : midi - samples_[id].midi;
        if (d < bestDist) {
            bestDist = d;
            best = id;
        }
    }
    return best;
}

i32 SampleBank::inhale(u32 track, u32 steps32) const {
    if (track >= MusicData::kMaxTracks) return -1;
    if (steps32 < 1) steps32 = 1;
    if (steps32 > 8) steps32 = 8;
    return inhale_[track][steps32];
}

float SampleBank::bakeShare() const {
    // Each section's share of the bake on a Fire 7's Cortex-A53 (kits and drums 2.9 s, swells and risers 4.0, pitched effects
    // 1.4, the other effects 1.3, recipes 1.7, inhales 1.4), summed: the share done once that many sections have finished.
    static constexpr float kDone[7] = {0.0f, 0.23f, 0.54f, 0.65f, 0.76f, 0.89f, 1.0f};
    const u32 s = bakeStep_.load(std::memory_order_relaxed);
    return kDone[s < 6 ? s : 6];
}

bool SampleBank::bake(const MusicData& music, u32 sampleRate, bool deferRisers, u32 firstTrack) {
    release();
    bakeStep_.store(0, std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    const double sr = sampleRate;
    u32 n = 0;
    bool ok = true;
    char label[24] = "?";
    const auto put = [&](float* data, u8 channels = 1, i16 midi = -1, u16 tag = 0) {
        const i32 id = add(data, n, channels, midi, tag, label);
        if (id < 0) ok = false;
        return id;
    };

    // M5 (start-up): where the bake's time goes, logged at the end.
    double sectionMs[6] = {};
    auto lap = std::chrono::steady_clock::now();
    const auto section = [&](u32 k) {
        const auto now = std::chrono::steady_clock::now();
        sectionMs[k] += std::chrono::duration<double, std::milli>(now - lap).count();
        lap = now;
        bakeStep_.store(k + 1, std::memory_order_relaxed);
    };
    for (auto& k : kitReady_) k.store(true, std::memory_order_relaxed);
    for (u32 t = 0; t < music.trackCount; ++t) {
        // M5 (start-up): the later Tracks' kits (half the bake on the Moto) get their slots now and their sounds behind the
        // game, like their risers (bakeDeferred); kit() gives no sound until they are there.
        const bool later = deferRisers && t != firstTrack && count_ + 3 * music.variantCount <= kMaxSamples;
        for (u32 v = 0; v < music.variantCount; ++v) {
            const SoundParams& p = music.sound[t][v];
            DrumKit& kit = kits_[t][v];
            if (later) {
                kit.kick = static_cast<i32>(count_++);
                kit.hat = static_cast<i32>(count_++);
                kit.ohat = static_cast<i32>(count_++);
                for (const i32 id : {kit.kick, kit.hat, kit.ohat}) samples_[id] = Sample{};
                continue;
            }
            std::snprintf(label, sizeof label, "kick_%u_%u", t, v);
            kit.kick = put(makeKick(p, sr, n));
            std::snprintf(label, sizeof label, "hat_%u_%u", t, v);
            kit.hat = put(makeHat(p.hat.closedDecay, 21, sr, n));
            std::snprintf(label, sizeof label, "ohat_%u_%u", t, v);
            kit.ohat = put(makeHat(p.hat.openDecay, 22, sr, n));
        }
        kitReady_[t].store(!later, std::memory_order_release);
    }
    section(0);
    std::snprintf(label, sizeof label, "clap");
    clap_ = put(makeClap(sr, n));
    std::snprintf(label, sizeof label, "snare");
    snare_ = put(makeSnare(sr, n));
    std::snprintf(label, sizeof label, "shaker");
    shaker_ = put(makeShaker(sr, n));
    std::snprintf(label, sizeof label, "pulse");
    pulse_ = put(makePulse(sr, n));
    std::snprintf(label, sizeof label, "impact");
    impact_ = put(makeImpact(sr, n));
    section(0);

    for (u32 t = 0; t < music.trackCount; ++t) {
        const Track& tr = music.tracks[t];
        const double bar = 240.0 / tr.bpm;
        std::snprintf(label, sizeof label, "swellhalf_%u", t);
        swellHalf_[t] = put(makeSwell(bar * 0.5, sr, n));
        std::snprintf(label, sizeof label, "swellbar_%u", t);
        swellBar_[t] = put(makeSwell(bar, sr, n));
        // Risers for every Build length the staged arrangement and the phrase cycle use.
        u32 lengths[4];
        u32 nl = 0;
        const auto want = [&](u32 bars) {
            for (u32 i = 0; i < nl; ++i)
                if (lengths[i] == bars) return;
            if (nl < 4) lengths[nl++] = bars;
        };
        // The staged arrangement's Builds and the phrase cycle's (four bars in both forms since play test 2).
        for (u32 i = 0; i < tr.partCount; ++i)
            if (tr.parts[i].section == Section::Build) want(tr.parts[i].bars);
        want(4);
        for (u32 i = 0; i < nl && riserCount_ < countOf(risers_); ++i) {
            std::snprintf(label, sizeof label, "riser_%u_%u", t, lengths[i]);
            if (deferRisers && t != firstTrack && count_ < kMaxSamples) {
                // M5 (start-up): the slot now, the sound later (bakeDeferred, on a worker while Track 1 plays).
                Sample& s = samples_[count_];
                s = Sample{};
                s.channels = 2;
                s.tag = static_cast<u16>(lengths[i]);
                std::snprintf(s.name, sizeof s.name, "%s", label);
                riserReady_[riserCount_].store(false, std::memory_order_relaxed);
                risers_[riserCount_++] = {t, lengths[i], static_cast<i32>(count_++)};
                continue;
            }
            float* r = makeRiser(lengths[i] * bar, sr, n);
            const i32 id = put(r, 2, -1, static_cast<u16>(lengths[i]));
            riserReady_[riserCount_].store(true, std::memory_order_relaxed);
            risers_[riserCount_++] = {t, lengths[i], id};
        }
        // Shard scale: a pentatonic from the tonic (the first chord's bass) three octaves up, inside the Track's scale
        // (sfxproto's run is Track 1's A minor pentatonic): minor where the scale has a minor third (aeolian, dorian,
        // phrygian), else major (M5: Afterglow and Arcadia are major, Mirage lydian; the minor one put a minor third and
        // seventh over them).
        static const u8 kMinorPenta[] = {0, 3, 5, 7, 10}, kMajorPenta[] = {0, 2, 4, 7, 9};
        bool minorThird = tr.scaleCount == 0;
        for (u32 i = 0; i < tr.scaleCount; ++i) minorThird = minorThird || tr.scale[i] == 3;
        const u8* penta = minorThird ? kMinorPenta : kMajorPenta;
        // (the key's tonic at or below the first chord's bass, three octaves up: the bass itself in the ten and in Toybox)
        const i32 bass = tr.chords[tr.progression[0]].bass;
        const u8 tonic = static_cast<u8>(bass - (((bass - static_cast<i32>(tr.tonic)) % 12) + 12) % 12 + 36);
        for (u32 i = 0; i < 10; ++i) shardScale_[t][i] = static_cast<u8>(tonic + 12 * (i / 5) + penta[i % 5]);
    }

    section(1);
    // Pitched effects: every note the Tracks' chords ask for.
    const auto bakePitched = [&](Sfx kind, auto&& notesOf, auto&& make) {
        sfxFirst_[static_cast<u32>(kind)] = static_cast<i32>(count_);
        i16 done[128];  // M5: the notes of ten Tracks
        u32 nd = 0;
        for (u32 t = 0; t < music.trackCount; ++t) {
            i16 notes[32];
            const u32 nn = notesOf(music.tracks[t], t, notes);
            for (u32 i = 0; i < nn; ++i) {
                bool dup = false;
                for (u32 j = 0; j < nd; ++j) dup = dup || done[j] == notes[i];
                if (dup || nd >= countOf(done)) continue;
                done[nd++] = notes[i];
                std::snprintf(label, sizeof label, "%s_%d", sfxName(kind), notes[i]);
                put(make(midiHz(notes[i])), 1, notes[i]);
                ++sfxCount_[static_cast<u32>(kind)];
            }
        }
    };
    const auto stabTones = [](const Track& tr, u32, i16* out, int offset) {
        u32 k = 0;
        for (u32 c = 0; c < tr.chordCount; ++c)
            for (u32 s = 0; s < tr.chords[c].stabCount && k < 32; ++s) out[k++] = static_cast<i16>(tr.chords[c].stab[s] + offset);
        return k;
    };
    bakePitched(Sfx::KillSmall, [&](const Track& tr, u32 t, i16* o) { return stabTones(tr, t, o, 12); },
                [&](double hz) { return sfxKillSmall(hz, sr, n); });
    bakePitched(Sfx::KillMedium, [&](const Track& tr, u32 t, i16* o) { return stabTones(tr, t, o, 0); },
                [&](double hz) { return sfxKillMedium(hz, sr, n); });
    bakePitched(Sfx::KillLarge,
                [&](const Track& tr, u32, i16* o) {
                    u32 k = 0;
                    for (u32 c = 0; c < tr.chordCount && k < 32; ++c) o[k++] = static_cast<i16>(tr.chords[c].stab[0] - 12);
                    return k;
                },
                [&](double hz) { return sfxKillLarge(hz, sr, n); });
    bakePitched(Sfx::Shard,
                [&](const Track&, u32 t, i16* o) {
                    for (u32 i = 0; i < 10; ++i) o[i] = shardScale_[t][i];
                    return 10u;
                },
                [&](double hz) { return sfxShard(hz, sr, n); });
    bakePitched(Sfx::Spawn,
                [&](const Track& tr, u32, i16* o) {
                    u32 k = 0;
                    for (u32 c = 0; c < tr.chordCount && k < 32; ++c) o[k++] = static_cast<i16>(tr.chords[c].bass + 12);
                    return k;
                },
                [&](double hz) { return sfxSpawn(hz, sr, n); });

    section(2);
    const auto single = [&](Sfx kind, float* data) {
        std::snprintf(label, sizeof label, "%s", sfxName(kind));
        sfxFirst_[static_cast<u32>(kind)] = put(data);
        sfxCount_[static_cast<u32>(kind)] = 1;
    };
    single(Sfx::Boost, sfxBoost(sr, n));
    single(Sfx::Upgrade, sfxUpgrade(sr, n));
    single(Sfx::Dash, sfxDash(sr, n));
    single(Sfx::PerfectDash, sfxPerfectDash(sr, n));
    single(Sfx::Hit, sfxHit(sr, n));
    single(Sfx::NovaBlast, sfxNovaBlast(sr, n));
    single(Sfx::Tick, sfxTone(3000.0, 0.03, 0.006, 0.003, sr, n));
    single(Sfx::EnemyShot, sfxEnemyShot(sr, n));
    single(Sfx::Elite, sfxElite(sr, n));
    single(Sfx::UiTick, sfxTone(1800.0, 0.03, 0.008, 0.003, sr, n));
    single(Sfx::UiConfirm, sfxTwoNote(1318.5, 1760.0, 0.04, 0.09, false, sr, n));
    single(Sfx::UiBack, sfxTwoNote(1760.0, 1318.5, 0.04, 0.09, false, sr, n));
    single(Sfx::Shield, sfxTwoNote(659.3, 880.0, 0.07, 0.16, true, sr, n));
    single(Sfx::GameOver, sfxGameOver(sr, n));
    // M5: the effects written in A minor have a major-third variant for the major and lydian Tracks; the engine
    // transposes either to the Track's root (keyedSfx).
    for (u32 k = 0; k < kSfxCount; ++k) sfxMajor_[k] = -1;
    std::snprintf(label, sizeof label, "boost_major");
    sfxMajor_[static_cast<u32>(Sfx::Boost)] = put(sfxBoost(sr, n, true));
    std::snprintf(label, sizeof label, "upgrade_major");
    sfxMajor_[static_cast<u32>(Sfx::Upgrade)] = put(sfxUpgrade(sr, n, true));
    std::snprintf(label, sizeof label, "upgrade_no9");
    upgradeNoNinth_ = put(sfxUpgrade(sr, n, false, true));
    std::snprintf(label, sizeof label, "game_over_major");
    sfxMajor_[static_cast<u32>(Sfx::GameOver)] = put(sfxGameOver(sr, n, true));

    section(3);
    // M5: the recipes (sound_m5.json). Pitched ones on a grid of notes three semitones apart (the engine plays the
    // nearest at a rate, at most 1.5 semitones off), the rest once; Chirp is the Shard's, Roll the snare's, and the
    // held voices (Drone, PadVoice, Crackle) and SawGlide are synthesised live.
    const auto recipeGrid = [&](Recipe r, i32 lo, i32 hi, auto&& make) {
        recipeFirst_[static_cast<u32>(r)] = static_cast<i32>(count_);
        for (i32 m = lo; m <= hi; m += 3) {
            std::snprintf(label, sizeof label, "recipe%u_%d", static_cast<u32>(r), m);
            put(make(midiHz(m)), 1, static_cast<i16>(m));
            ++recipeCount_[static_cast<u32>(r)];
        }
    };
    const auto recipeOnce = [&](Recipe r, float* data, u8 channels, i16 midi, u16 tag) {
        if (!recipeCount_[static_cast<u32>(r)]) recipeFirst_[static_cast<u32>(r)] = static_cast<i32>(count_);
        std::snprintf(label, sizeof label, "recipe%u_%u", static_cast<u32>(r), tag);
        put(data, channels, midi, tag);
        ++recipeCount_[static_cast<u32>(r)];
    };
    recipeGrid(Recipe::Tom, 36, 84, [&](double hz) { return recTom(hz, sr, n); });
    recipeOnce(Recipe::Tom, recThup(sr, n), 1, -1, 2);  // tag 2: Gravity Rounds' thup (sine 180 -> 120 Hz, 40 ms)
    recipeGrid(Recipe::Bell, 48, 96, [&](double hz) {
        n = framesFor(0.36, sr);
        float* x = alloc(n);
        if (x) addBell(x, n, 0, hz, 0.36, 2.0, 2.4, sr, 1.0f);
        return x;
    });
    recipeGrid(Recipe::Gong, 42, 54, [&](double hz) {  // the bell two octaves under the note asked for
        n = framesFor(2.5, sr);
        float* x = alloc(n);
        if (x) {
            addBell(x, n, 0, hz, 2.5, 1.4, 3.0, sr, 1.0f);
            normPeak(x, n);
        }
        return x;
    });
    // M5 (appended, cache version 8; right after the grid: a recipe's samples are contiguous): Armored's "gong, short", the
    // same bell over 0.7 s (tag 1).
    for (i32 m = 42; m <= 54; m += 3) {
        n = framesFor(0.7, sr);
        float* x = alloc(n);
        if (x) {
            addBell(x, n, 0, midiHz(m), 0.7, 1.4, 3.0, sr, 1.0f);
            normPeak(x, n);
        }
        std::snprintf(label, sizeof label, "recipe%u_%d_short", static_cast<u32>(Recipe::Gong), m);
        put(x, 1, static_cast<i16>(m), 1);
        ++recipeCount_[static_cast<u32>(Recipe::Gong)];
    }
    recipeGrid(Recipe::Zap, 48, 96, [&](double hz) { return recZap(hz, sr, n); });
    recipeGrid(Recipe::Glass, 96, 105, [&](double hz) { return recGlass(hz, sr, n); });
    recipeOnce(Recipe::SubDrop, recSubDrop(sr, n), 1, -1, 0);
    recipeOnce(Recipe::Woodblock, recWoodblock(sr, n), 1, 83, 0);  // 1 kHz is near B5 (83.2)
    recipeOnce(Recipe::Sweep, recSweep(false, sr, n), 1, -1, 0);
    recipeOnce(Recipe::Sweep, recSweep(true, sr, n), 1, -1, 1);
    recipeOnce(Recipe::RevCymbal, recRevCymbal(sr, n), 1, -1, 0);
    recipeOnce(Recipe::Whoosh, recWhoosh(0, sr, n), 1, -1, 0);
    recipeOnce(Recipe::Whoosh, recWhoosh(1, sr, n), 1, -1, 1);
    recipeOnce(Recipe::Whoosh, recWhoosh(2, sr, n), 1, -1, 2);  // M5: the Comet's return alone
    recipeGrid(Recipe::RimShot, 48, 96, [&](double hz) { return recRimShot(hz, sr, n); });  // M5, appended
    // M5, the fights' pending sounds (appended; cache version 8).
    recipeGrid(Recipe::Crack, 96, 105, [&](double hz) { return recCrack(hz, sr, n); });
    recipeOnce(Recipe::CrackleShot, recCrackle(false, sr, n), 1, -1, 0);
    recipeOnce(Recipe::CrackleShot, recCrackle(true, sr, n), 1, -1, 1);
    {
        float* d = sfxDash(sr, n);
        recipeOnce(Recipe::DashReverse, reversed(d, n), 1, -1, 0);
    }
    recipeOnce(Recipe::Thup, recThup(sr, n), 1, 47, 0);  // its 120 Hz is near B2 (46.9)
    // Play test 3 (appended; cache version 9): a boss's hits.
    recipeGrid(Recipe::Tick, 84, 108, [&](double hz) { return recTick(hz, sr, n); });
    recipeOnce(Recipe::Knock, recKnock(sr, n), 1, -1, 0);
    section(4);
    // Nova inhale: from the press to the next beat, 1..8 thirty-seconds of each Track's tempo.
    sfxFirst_[static_cast<u32>(Sfx::NovaInhale)] = static_cast<i32>(count_);
    for (u32 t = 0; t < music.trackCount; ++t) {
        const double step32 = 240.0 / music.tracks[t].bpm / 32.0;
        for (u32 s = 1; s <= 8; ++s) {
            std::snprintf(label, sizeof label, "inhale_%u_%u", t, s);
            inhale_[t][s] = put(sfxInhale(s * step32, sr, n), 1, -1, static_cast<u16>(s));
            ++sfxCount_[static_cast<u32>(Sfx::NovaInhale)];
        }
    }

    bakeSeconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!ok) {
        RF_ERR("audio: baking the one-shots failed (out of memory or too many samples)");
        return false;
    }
    section(5);
    RF_LOG("audio: baked %u one-shots (%.1f MB) in %.0f ms (kits and drums %.0f, swells and risers %.0f, pitched effects %.0f, "
           "the other effects %.0f, recipes %.0f, inhales %.0f)",
           count_, bytes_ / 1048576.0, bakeSeconds_ * 1000.0, sectionMs[0], sectionMs[1], sectionMs[2], sectionMs[3], sectionMs[4], sectionMs[5]);
    return true;
}

bool SampleBank::bakeDeferred(const MusicData& music, u32 sampleRate) {
    const auto t0 = std::chrono::steady_clock::now();
    bool ok = true;
    // M5: the later Tracks' drum kits first (a Track change is minutes away, a --track run plays at once), then the risers.
    for (u32 t = 0; t < music.trackCount; ++t) {
        if (kitReady_[t].load(std::memory_order_acquire)) continue;
        for (u32 v = 0; v < music.variantCount; ++v) {
            const SoundParams& p = music.sound[t][v];
            const DrumKit& kit = kits_[t][v];
            const struct {
                i32 id;
                const char* what;
            } parts[3] = {{kit.kick, "kick"}, {kit.hat, "hat"}, {kit.ohat, "ohat"}};
            for (const auto& part : parts) {
                u32 n = 0;
                float* data = part.id == kit.kick ? makeKick(p, sampleRate, n)
                                                  : makeHat(part.id == kit.hat ? p.hat.closedDecay : p.hat.openDecay, part.id == kit.hat ? 21 : 22,
                                                            sampleRate, n);
                if (!data) {
                    ok = false;
                    continue;
                }
                Sample& s = samples_[part.id];
                s.data = data;
                s.frames = n;
                s.channels = 1;
                std::snprintf(s.name, sizeof s.name, "%s_%u_%u", part.what, t, v);
                bytes_ += static_cast<u64>(n) * sizeof(float);
            }
        }
        kitReady_[t].store(true, std::memory_order_release);  // the audio thread may take them from now on
    }
    for (u32 i = 0; i < riserCount_; ++i) {
        if (riserReady_[i].load(std::memory_order_acquire)) continue;
        const RiserRef& rr = risers_[i];
        u32 n = 0;
        float* data = makeRiser(rr.bars * 240.0 / music.tracks[rr.track].bpm, sampleRate, n);
        if (!data) {
            ok = false;
            continue;
        }
        Sample& s = samples_[rr.id];
        s.data = data;
        s.frames = n;
        bytes_ += static_cast<u64>(n) * 2 * sizeof(float);
        riserReady_[i].store(true, std::memory_order_release);  // the audio thread may take it from now on
    }
    RF_LOG("audio: baked the later Tracks' drum kits and risers in %.0f ms (behind the game)",
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    return ok;
}

bool SampleBank::complete() const {
    for (u32 i = 0; i < riserCount_; ++i)
        if (!riserReady_[i].load(std::memory_order_acquire)) return false;
    for (const auto& k : kitReady_)
        if (!k.load(std::memory_order_acquire)) return false;
    return true;
}

// ---------------------------------------------------------------------------------------------- cache

namespace {
constexpr u32 kCacheMagic = 0x42534652u;  // "RFSB"
constexpr u32 kCacheVersion = 9;  // M5: tables sized for ten Tracks; the major-third effects; the recipes; (6) the upgrades'
                                  // one-shots; (7) the rim shot; (8) the fights' recipes (crack, crackle, reversed Dash, thup,
                                  // short gong); (9) a boss's hits (tick, knock)
constexpr u32 kCacheVersion16 = kCacheVersion | 0x10000u;  // the same, each sample's values in 16 bits (saveCache's pcm16)
constexpr size_t kChunk16 = 4096;
template <typename T>
bool put(FILE* f, const T& v) { return std::fwrite(&v, sizeof v, 1, f) == 1; }
template <typename T>
bool get(FILE* f, T& v) { return std::fread(&v, sizeof v, 1, f) == 1; }
}  // namespace

bool SampleBank::saveCache(const char* path, u64 key, bool pcm16) const {
    // M7 (crash-safe saves): written to a temporary file, flushed and renamed over the old one (core/save_file).
    SaveFile sf;
    if (!saveBegin(sf, path)) return false;
    FILE* f = sf.f;
    bool ok = put(f, kCacheMagic) && put(f, pcm16 ? kCacheVersion16 : kCacheVersion) && put(f, key) && put(f, count_) && put(f, bytes_);
    for (u32 i = 0; ok && i < count_; ++i) {
        const Sample& s = samples_[i];
        ok = put(f, s.frames) && put(f, s.channels) && put(f, s.midi) && put(f, s.tag) && std::fwrite(s.name, sizeof s.name, 1, f) == 1;
        const size_t n = static_cast<size_t>(s.frames) * s.channels;
        if (!ok || !n) continue;
        if (!pcm16) {
            ok = std::fwrite(s.data, sizeof(float), n, f) == n;
            continue;
        }
        // The sample's peak, then each value in steps of peak / 32767 (within half a step: 96 dB under the peak).
        float peak = 0.0f;
        for (size_t k = 0; k < n; ++k) peak = std::fmax(peak, std::fabs(s.data[k]));
        ok = put(f, peak);
        const float to = peak > 0.0f ? 32767.0f / peak : 0.0f;
        i16 chunk[kChunk16];
        for (size_t k = 0; ok && k < n; k += kChunk16) {
            const size_t m = n - k < kChunk16 ? n - k : kChunk16;
            for (size_t j = 0; j < m; ++j) chunk[j] = static_cast<i16>(std::lrint(s.data[k + j] * to));
            ok = std::fwrite(chunk, sizeof(i16), m, f) == m;
        }
    }
    ok = ok && put(f, kits_) && put(f, clap_) && put(f, snare_) && put(f, shaker_) && put(f, pulse_) && put(f, impact_) && put(f, risers_) &&
         put(f, riserCount_) && put(f, swellHalf_) && put(f, swellBar_) && put(f, sfxFirst_) && put(f, sfxCount_) && put(f, inhale_) &&
         put(f, shardScale_) && put(f, sfxMajor_) && put(f, upgradeNoNinth_) && put(f, recipeFirst_) && put(f, recipeCount_) && put(f, kCacheMagic);
    return saveCommit(sf, ok);
}

void SampleBank::resetTables() {
    // The tables as constructed (M7: after a damaged cache).
    for (auto& track : kits_)
        for (DrumKit& k : track) k = DrumKit{};
    clap_ = snare_ = shaker_ = pulse_ = impact_ = upgradeNoNinth_ = -1;
    riserCount_ = 0;
    for (u32 t = 0; t < MusicData::kMaxTracks; ++t) {
        swellHalf_[t] = swellBar_[t] = -1;
        for (i32& v : inhale_[t]) v = 0;
        for (u8& v : shardScale_[t]) v = 0;
    }
    for (u32 k = 0; k < kSfxCount; ++k) sfxFirst_[k] = 0, sfxCount_[k] = 0, sfxMajor_[k] = 0;
    for (u32 k = 0; k < kRecipeCount; ++k) recipeFirst_[k] = 0, recipeCount_[k] = 0;
}

bool SampleBank::cacheTablesValid() const {
    // M7 (crash-safe saves): a file whose header and tail are right can still be damaged in between; every index the tables
    // hold must name a sample the file brought (or none), so a damaged cache is baked again instead of read out of bounds.
    const i32 n = static_cast<i32>(count_);
    const auto id = [n](i32 v) { return v >= -1 && v < n; };
    const auto span = [n](i32 first, u32 count) { return count == 0 || (first >= 0 && static_cast<i64>(first) + count <= n); };
    if (riserCount_ > MusicData::kMaxTracks * 4) return false;
    if (!id(clap_) || !id(snare_) || !id(shaker_) || !id(pulse_) || !id(impact_) || !id(upgradeNoNinth_)) return false;
    for (const auto& track : kits_)
        for (const DrumKit& k : track)
            if (!id(k.kick) || !id(k.hat) || !id(k.ohat)) return false;
    for (u32 i = 0; i < riserCount_; ++i)
        if (!id(risers_[i].id) || risers_[i].track >= MusicData::kMaxTracks) return false;
    for (u32 t = 0; t < MusicData::kMaxTracks; ++t) {
        if (!id(swellHalf_[t]) || !id(swellBar_[t])) return false;
        for (i32 v : inhale_[t])
            if (!id(v)) return false;
    }
    for (u32 k = 0; k < kSfxCount; ++k)
        if (!id(sfxFirst_[k]) || !span(sfxFirst_[k], sfxCount_[k]) || !id(sfxMajor_[k])) return false;
    for (u32 k = 0; k < kRecipeCount; ++k)
        if (!id(recipeFirst_[k]) || !span(recipeFirst_[k], recipeCount_[k])) return false;
    return true;
}

bool SampleBank::loadCache(const char* path, u64 key) {
    const auto t0 = std::chrono::steady_clock::now();
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    u32 magic = 0, version = 0, count = 0;
    u64 fileKey = 0, bytes = 0;
    bool ok = get(f, magic) && get(f, version) && get(f, fileKey) && get(f, count) && get(f, bytes) && magic == kCacheMagic &&
              (version == kCacheVersion || version == kCacheVersion16) && fileKey == key && count <= kMaxSamples;
    const bool pcm16 = version == kCacheVersion16;
    release();
    for (u32 i = 0; ok && i < count; ++i) {
        Sample& s = samples_[i];
        ok = get(f, s.frames) && get(f, s.channels) && get(f, s.midi) && get(f, s.tag) && std::fread(s.name, sizeof s.name, 1, f) == 1 &&
             s.channels >= 1 && s.channels <= 2 && s.frames < 48000u * 120u;
        const size_t n = static_cast<size_t>(s.frames) * s.channels;
        if (!ok) break;
        s.data = static_cast<float*>(std::malloc(sizeof(float) * (n ? n : 1)));
        count_ = i + 1;
        if (!s.data || n == 0) {
            ok = s.data != nullptr;
        } else if (!pcm16) {
            ok = std::fread(s.data, sizeof(float), n, f) == n;
        } else {
            float peak = 0.0f;
            ok = get(f, peak) && std::isfinite(peak) && peak >= 0.0f;
            const float from = peak / 32767.0f;
            i16 chunk[kChunk16];
            for (size_t k = 0; ok && k < n; k += kChunk16) {
                const size_t m = n - k < kChunk16 ? n - k : kChunk16;
                ok = std::fread(chunk, sizeof(i16), m, f) == m;
                for (size_t j = 0; ok && j < m; ++j) s.data[k + j] = static_cast<float>(chunk[j]) * from;
            }
        }
    }
    u32 tail = 0;
    ok = ok && get(f, kits_) && get(f, clap_) && get(f, snare_) && get(f, shaker_) && get(f, pulse_) && get(f, impact_) && get(f, risers_) &&
         get(f, riserCount_) && get(f, swellHalf_) && get(f, swellBar_) && get(f, sfxFirst_) && get(f, sfxCount_) && get(f, inhale_) &&
         get(f, shardScale_) && get(f, sfxMajor_) && get(f, upgradeNoNinth_) && get(f, recipeFirst_) && get(f, recipeCount_) && get(f, tail) &&
         tail == kCacheMagic;
    std::fclose(f);
    if (ok) {
        count_ = count;
        ok = cacheTablesValid();  // M7: damaged between a right header and tail
    }
    if (!ok) {
        release();
        resetTables();  // (M7: nothing half-read stays behind; the bank is baked again)
        return false;
    }
    count_ = count;
    bytes_ = bytes;
    for (u32 i = 0; i < riserCount_; ++i) riserReady_[i].store(true, std::memory_order_release);
    for (auto& k : kitReady_) k.store(true, std::memory_order_release);
    bakeSeconds_ =std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    RF_LOG("audio: %u one-shots (%.1f MB) from the cache in %.0f ms", count_, bytes_ / 1048576.0, bakeSeconds_ * 1000.0);
    return true;
}

}  // namespace rf::audio
