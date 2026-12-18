#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "mic_steering.h"

// Dev A/B toggles (env read once at engine start; unset = shipped
// current live chain). PSCAM_MIC_REPAIR=bridge|min|off (default bridge;
// legacy "clock" value maps to bridge - clock expansion removed, see
// Early measurements: 49680 Hz clock refuted by carrier measurement -
// blanking-gap verification: 808 of every 828 samples
// are delivered (20-sample gap/frame); carrier preserved, sidebands +
// boundary-jump measurements confirm. PSCAM_MIC_GAPPLC=on|off (default
// on; off = legacy bridge15 @48480 exactly as shipped)),
// PSCAM_MIC_ALIGN=on|off|auto (default on), PSCAM_MIC_HP90=on|off (default on).
struct MicToggles {
    int repair = 0; // 0=bridge15 (default), 1=minimal(3..6), 2=off
    bool align = true, autoAlign = false;
    bool hp90 = true;
    bool audioFilters = true; // tray switch (env PSCAM_AUDIO_FILTERS=0 -> raw)
    bool gapPlc = true; // blanking-gap PLC (env PSCAM_MIC_GAPPLC=off -> legacy bridge15)
    double fixedGain = 0.0; // >0 = fixed-gain dynamics bypass (PSCAM_MIC_FIXEDGAIN)
    static const MicToggles& Current() {
        static const MicToggles value = Read();
        return value;
    }
    static MicToggles Read() {
        MicToggles tg;
        if (const char* e = std::getenv("PSCAM_MIC_REPAIR")) {
            if (!std::strcmp(e, "clock")) tg.repair = 0; // clock mode removed -> bridge
            else if (!std::strcmp(e, "off")) tg.repair = 2;
            else if (!std::strcmp(e, "min")) tg.repair = 1;
        }
        if (const char* e = std::getenv("PSCAM_MIC_ALIGN")) {
            tg.align = std::strcmp(e, "off") != 0;
            tg.autoAlign = std::strcmp(e, "auto") == 0;
        }
        if (const char* e = std::getenv("PSCAM_MIC_GAPPLC")) tg.gapPlc = std::strcmp(e, "off") != 0;
        if (const char* e = std::getenv("PSCAM_MIC_HP90")) tg.hp90 = std::strcmp(e, "off") != 0;
        if (const char* e = std::getenv("PSCAM_AUDIO_FILTERS")) tg.audioFilters = std::strcmp(e, "0") != 0;
        if (const char* e = std::getenv("PSCAM_MIC_FIXEDGAIN")) tg.fixedGain = std::atof(e);
        return tg;
    }
};

// Parser-owned history. Delays measured on the 808-row 60 fps mode only.
// Preserve the raw four-channel dump so a replay never repairs it twice.
struct MicArray {
    MicSteering steering;
    MicSteering::Delays delay=steering.target;
    bool autoAlign=false;
    int16_t history[4][16]{};
    unsigned cursor = 0;
    bool alignOn = true;   // dev toggle (default current live alignment)
    int repairMode = 0;    // 0=bridge15 (default), 1=minimal, 2=off (legacy path only)
    // Gap PLC (mono-after-mix domain, matching the blind-validated python
    // prototype): the mono stream
    // is missing 20 samples at
    // every 808 boundary (828 delivered per true frame @49680). Per frame after
    // the first, insert K=20 pitch-concealed samples (copy from t-T of the
    // previous frame, raised-cosine crossfade over the first 12 post samples)
    // and output 828 samples; bridge15 is skipped on this path. Pitch lag:
    // NCC pitch over prev frame tail [24..808], lags 80..600 (prototype used
    // unbiased autocorr 80..480; NCC+600 validated in replica),
    // voiced acceptance peak>=0.5 and 100<=T<=600; lag continuity holds the
    // previous lag when the new estimate is within +-12.5% (anti-pop), and the
    // copy source [808-T .. 808-T+32] never touches splice-corrupted samples
    // at frame starts. Unvoiced fallback: repeat prev tail (prototype).
    bool gapPlc = false;
    static constexpr int kGapK = 20;
    int16_t prevMono_[808]{};
    bool havePrev_ = false;
    int gapLagPrev_ = 0;
    double plcPitchLag(const int16_t* seg, double& peakOut) const { // seg = 784 samples
        // Normalized cross-correlation per lag (range 80..600): the unbiased
        // autocorr used by the python prototype biases argmax at large lags
        // on short segments; NCC replica validated on synth 90-250 Hz + real
        // speech jump (early measurement) before adoption here.
        double x[784]; double mean = 0;
        for (int i = 0; i < 784; ++i) mean += seg[i];
        mean /= 784;
        for (int i = 0; i < 784; ++i) x[i] = seg[i] - mean;
        double vals[521]; double best = -1e300; int bi = 0;
        for (int lag = 80; lag <= 600; ++lag) {
            double num = 0, e1 = 0, e2 = 0;
            for (int i = 0; i + lag < 784; ++i) { num += x[i] * x[i + lag]; e1 += x[i] * x[i]; e2 += x[i + lag] * x[i + lag]; }
            const double den = std::sqrt(e1 * e2);
            vals[lag - 80] = (den > 0) ? num / den : 0.0;
            if (vals[lag - 80] > best) { best = vals[lag - 80]; bi = lag - 80; }
        }
        peakOut = best;
        double frac = 0;
        if (bi > 0 && bi < 520) {
            const double y0 = vals[bi-1], y1 = vals[bi], y2 = vals[bi+1];
            const double den = (y0 - 2*y1 + y2);
            if (den != 0) frac = 0.5 * (y0 - y2) / den;
        }
        return (bi + 80) + frac;
    }
    int plcFinish(int16_t* mono) { // mono[0..807] = current frame; writes 828 (or 808 first frame)
        if (!havePrev_) { std::memcpy(prevMono_, mono, sizeof(prevMono_)); havePrev_ = true; return 808; }
        double peak = 0;
        const double T = plcPitchLag(prevMono_ + 24, peak);
        double c[32];
        if (peak >= 0.5 && T >= 100.0 && T <= 600.0) {
            int lag = (int)std::lrint(T);
            if (gapLagPrev_ > 0 && std::abs(lag - gapLagPrev_) <= 0.125 * gapLagPrev_) lag = gapLagPrev_;
            gapLagPrev_ = lag;
            const int start = 808 - lag;
            for (int n = 0; n < 32; ++n) c[n] = prevMono_[start + n];
        } else {
            for (int n = 0; n < kGapK; ++n) c[n] = prevMono_[788 + n];
            for (int n = 0; n < 12; ++n) c[kGapK + n] = mono[n];
        }
        int16_t cur[808];
        std::memcpy(cur, mono, sizeof(cur));
        std::memmove(mono + kGapK, mono, sizeof(cur));
        for (int n = 0; n < kGapK; ++n) mono[n] = (int16_t)std::lrint(c[n]);
        constexpr double kPi = 3.14159265358979323846;
        for (int n = 0; n < 12; ++n) {
            const double w = 0.5 - 0.5 * std::cos(kPi * (n + 0.5) / 12.0);
            mono[kGapK + n] = (int16_t)std::lrint((1 - w) * c[kGapK + n] + w * cur[n]);
        }
        std::memcpy(prevMono_, cur, sizeof(cur));
        return 808 + kGapK;
    }
    int mix808(const int16_t* four, int16_t* mono) { // returns samples written (808 legacy / 828 PLC; mono capacity >= 828 when gapPlc)
        if (alignOn && autoAlign) steering.observe(four);
        MicSteering::Delays step{};
        if (autoAlign) for(int c=0;c<4;++c)
            step[c]=std::clamp(steering.target[c]-delay[c],-.125,.125)/808.;
        for (int i = 0; i < 808; ++i) {
            double sum = 0;
            if (alignOn) {
                for (int c = 0; c < 4; ++c) {
                    if(autoAlign) delay[c]+=step[c];
                    history[c][cursor] = four[4*i+c];
                    const unsigned k = (unsigned)delay[c];
                    const double t = delay[c] - k;
                    sum += (1-t)*history[c][(cursor-k)&15] + t*history[c][(cursor-k-1)&15];
                }
            } else {
                for (int c = 0; c < 4; ++c) sum += four[4*i+c];
            }
            mono[i] = (int16_t)std::lrint(sum * .25);
            cursor = (cursor+1)&15;
        }
        if (gapPlc) return plcFinish(mono); // conceal the 20-sample blanking gap; bridge15 skipped
        // FIR group delay ~4 rows + up to 6 rows of steering. A jump here
        // excites a broadband burst every video frame. Bridge the corrupted
        // interval without changing the sample clock or adding a frame delay.
        if (repairMode == 0) {
            for (int i = 2; i < 17; ++i)
                mono[i] = (int16_t)std::lrint(mono[1] + (mono[17]-mono[1])*((i-1)/16.0));
        } else if (repairMode == 1) { // minimal: samples 3..6 between anchors 2 and 7
            for (int i = 3; i < 7; ++i)
                mono[i] = (int16_t)std::lrint(mono[2] + (mono[7]-mono[2])*((i-2)/5.0));
        }
        return 808;
    }
};

struct MicDynamics {
    struct Section {
        double b, a1, a2, z1=0, z2=0;
        double filter(double x) {
            const double y = b*x + z1;
            z1 = -2*b*x - a1*y + z2;
            z2 = b*x - a2*y;
            return y;
        }
    } hp[2]{};
    // Start near the measured post-HP room floor. Initial power matches
    // the nominal -24 dBFS target at 6x, avoiding a cold-start gain ramp.
    // Initial gate = .03/gain so effective cold-start pause gain is always .03.
    double rate, noise=.0015, env=0, hold=0, power=.00011, gain=6, gate=.005;
    bool voiced=false;
    explicit MicDynamics(double hz) : rate(hz) {
        const double w = 2*3.141592653589793*90/rate;
        const double q[] = {.541196100146147, 1.306562964876377};
        for (int i=0; i<2; ++i) {
            const double a = std::sin(w)/(2*q[i]);
            hp[i] = {(1+std::cos(w))*.5/(1+a), -2*std::cos(w)/(1+a), (1-a)/(1+a)};
        }
    }
    bool hpOn = true; // dev toggle (default current HP90 on)
    void process(float* samples, unsigned n, double fixed) {
        if (!n) return;
        double sum=0;
        if (hpOn) {
            for (unsigned i=0; i<n; ++i) {
                const double y=hp[1].filter(hp[0].filter(samples[i]));
                samples[i]=(float)y;
                sum+=y*y;
            }
        } else {
            for (unsigned i=0; i<n; ++i) sum += (double)samples[i] * (double)samples[i];
        }
        const double dt=n/rate, rms=std::sqrt(sum/n);
        const double oldGain=gain, oldGate=gate;
        if (fixed<=0) {
            auto alpha=[dt](double tau){return 1-std::exp(-dt/tau);};
            env += (rms-env)*alpha(rms>env ? .012 : .085);
            // Do not seed the ambient estimate from the first partial
            // envelope sample or let sustained speech raise the threshold.
            const double ambient=std::clamp(rms,.00003,voiced ? 1.5*noise : 1.);
            noise += (ambient-noise)*alpha(ambient<noise ? .6 : (voiced ? 120. : 3.));
            const double snr=env/noise;
            voiced = voiced ? snr>1.55 : (snr>2.35 || rms>3*noise);
            hold = voiced ? .40 : (std::max)(0.,hold-dt);
            // Freeze the level estimate as well as gain during pauses.
            if (voiced && rms>1.55*noise) {
                power += (rms*rms-power)*alpha(.65);
                const double desired=std::clamp(.0631/std::sqrt(power),1.,12.);
                if (desired<gain*.85 || desired>gain*1.15) gain += (desired-gain)*alpha(desired<gain ? .35 : (gain<3. ? 2. : 18.));
            }
            // Constant-pause-floor decoupling: closed-gate target is 0.03/gain
            // so effective pause gain (gain * gate) is always 0.03 (-30.5 dB)
            // regardless of frozen AGC gain history. Multiplicative (dB-linear)
            // release (tau=0.20 s, ~43 dB/s) settles uniformly across [1x, 12x].
            const double floorGate = .03 / gain;
            if (hold > 0) gate += (1. - gate) * alpha(.003);
            else gate = (std::max)(floorGate, gate * std::exp(-dt / .20));
        }
        // Ramp within the current callback, including on the opening edge.
        for (unsigned i=0; i<n; ++i) {
            const double t=(i+1.)/n;
            const double g=fixed>0 ? fixed : (oldGain+t*(gain-oldGain))*(oldGate+t*(gate-oldGate));
            const double y=samples[i]*g, a=std::fabs(y);
            samples[i]=(float)(a>.7 ? std::copysign(.7+.191*std::tanh((a-.7)/.191),y) : y);
        }
    }
};

// Shared by WASAPI and hardware-free stage replay.
inline float MicSrcSampleAt(const std::vector<float>& srcIn, uint64_t srcInBase,
                            double srcRatioEff, double pos) {
    double sum = 0.0, wsum = 0.0;
    double cutoff = srcRatioEff > 1.0 ? 1.0 / srcRatioEff : 1.0; // adaptive
    int64_t center = (int64_t)floor(pos);
    for (int k = -15; k <= 16; k++) {
        int64_t idx = center + k;
        if (idx < 0 || (uint64_t)idx < srcInBase || (uint64_t)idx >= srcInBase + srcIn.size()) continue;
        double d = (pos - (double)idx) * cutoff;
        double w = (fabs(d) < 1e-9) ? 1.0 : sin(3.141592653589793 * d) / (3.141592653589793 * d);
        double ph = (double)(k + 16) / 32.0;
        double win = 0.5 - 0.5 * cos(2.0 * 3.141592653589793 * ph);
        double weight = w * win * cutoff;
        sum += (double)srcIn[(size_t)((uint64_t)idx - srcInBase)] * weight;
        wsum += weight;
    }
    return (wsum > 1e-9) ? (float)(sum / wsum) : 0.0f;
}
