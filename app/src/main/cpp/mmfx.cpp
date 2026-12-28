// MYmusic Cutter sound engine (C++).
// Runs inside the native player's audio pipeline: every decoded block passes through here
// before it reaches the speaker or headphones. Nothing travels back and forth through the
// web page, so there is no feedback delay. The chain is the one from version 2.1:
// rumble > hum > bass > 8 bands > clarity > hiss > [click repair] > [tube amp] > [bass enhancer]
//   > [tape NR] > [B-decode] > [tube amp] > [bass enhancer] > [Mach3 bass] > [MP3 enhance] > [clarity HD]
//   > [dialogue + stereo width] > [wide 3D] > [virtualizer] > [volume leveler] > [limiter]
// Stages added from 4.8 on are skipped entirely while their slider is at 0.
// (tube amp and wide 3D are no longer offered by the app: their settings always arrive as 0)
// When every setting is neutral the sound is copied through untouched.

#include <jni.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

constexpr int NPARAM = 76;   // 70-72 True bass centre Hz (0 = 80) / overtones % + 1 (0 = 100 %) / width 0..3 (0 = medium); 73-75 the same for Mach3 bass (defaults 60 Hz, 0 %, medium)
// (earlier:) NPARAM was 70;   // 69 True bass (0-100)
// (earlier:) NPARAM was 69;   // 68 de-swirl (0-100)
// (earlier:) NPARAM was 68;   // 67 wow & flutter fix (0-100)
// (earlier:) NPARAM was 67;   // 66 Mega bass (0/1, faded)
// (earlier:) NPARAM was 66;   // 65 ViVA 3D stereo (0-100)
// (earlier:) NPARAM was 65;   // 63 classic virtualizer strength (0-100), 64 classic bass boost strength (0-100)
// (earlier:) NPARAM was 63;   // 57/58 loudness shelves (dB), 59 speaker-safe bass, 60 de-esser, 61 mono->stereo, 62 true-peak limiter;   // 56: lower edge of the bass boost range (Hz, 30 = no lower edge)
// 0..7 bands, 8 bass, 9 clarity, 10 virtual, 11 hiss, 12 click, 13 hum, 14 rumble, 15 tube,
// 16 warmth, 17 dialog, 18 width, 19 bassx, 20 level, 21 limiter on, 22 neutral,
// 23 tape NR, 24 B-decode, 25 clarity HD, 26 wide 3D, 27 MP3 enhance, 28 Mach3 bass,
// 29 equal-volume gain (dB), 30 headphone crossfeed, 31 exciter,
// 32 preamp (dB), 33 equalizer layout (8 / 10 / 20 bands), 34 bass-boost frequency (Hz, 0 = 100),
// 35..54 band gains of the 10- and 20-band layouts
std::atomic<float> gParam[NPARAM];
std::atomic<int> gAnalyse{0};
std::atomic<float> gGrMin{1.f}, gHrDb{0.f}, gPkPre{0.f};   // + loudest sample reaching the limiter since last read   // limiter's deepest gain since last read, current auto headroom (dB)

inline float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
inline double dbToGain(double db) { return std::pow(10.0, db / 20.0); }

void enableFlushToZero() {
#if defined(__aarch64__)
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    asm volatile("msr fpcr, %0" ::"r"(fpcr | (1ull << 24)));
#elif defined(__x86_64__) || defined(__i386__)
    uint32_t csr;
    asm volatile("stmxcsr %0" : "=m"(csr));
    csr |= 0x8040;
    asm volatile("ldmxcsr %0" ::"m"(csr));
#endif
}

// Biquad filters with the same formulas the web version used (Web Audio specification).
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1[2] = {0, 0}, z2[2] = {0, 0};
    inline float run(float x, int c) {
        double y = b0 * x + z1[c];
        z1[c] = b1 * x - a1 * y + z2[c];
        z2[c] = b2 * x - a2 * y;
        return (float)y;
    }
    void reset() { z1[0] = z1[1] = z2[0] = z2[1] = 0; }
    // |H| squared at normalised angular frequency w
    double mag2(double w) const {
        double c1 = std::cos(w), s1 = std::sin(w), c2 = std::cos(2 * w), s2 = std::sin(2 * w);
        double nr = b0 + b1 * c1 + b2 * c2, ni = -(b1 * s1 + b2 * s2);
        double dr = 1 + a1 * c1 + a2 * c2, di = -(a1 * s1 + a2 * s2);
        return (nr * nr + ni * ni) / (dr * dr + di * di + 1e-30);
    }
    void norm(double B0, double B1, double B2, double A0, double A1, double A2) {
        b0 = B0 / A0; b1 = B1 / A0; b2 = B2 / A0; a1 = A1 / A0; a2 = A2 / A0;
    }
    // one section of a 4th-order (Butterworth-type) low shelf: m = 1 or 2, g = total linear gain
    void lowshelf4(double sr, double fc, double gdb, int m) {
        fc = std::min(fc, sr * 0.45);
        double g = std::pow(10.0, gdb / 20), K = 1 / std::tan(M_PI * fc / sr), th = (2 * m - 1) * M_PI / 8, c = 2 * std::sin(th);
        double a = c * std::pow(g, 0.25), b = std::sqrt(g);
        norm(K * K + a * K + b, 2 * (b - K * K), K * K - a * K + b, K * K + c * K + 1, 2 * (1 - K * K), K * K - c * K + 1);
    }
    // Q in dB for low/high-pass, like Web Audio
    void lowpass(double sr, double f, double qdb) {
        f = std::min(f, sr * 0.45);
        double w = 2 * M_PI * f / sr, cs = std::cos(w), al = std::sin(w) / (2 * std::pow(10.0, qdb / 20));
        norm((1 - cs) / 2, 1 - cs, (1 - cs) / 2, 1 + al, -2 * cs, 1 - al);
    }
    void highpass(double sr, double f, double qdb) {
        f = std::min(f, sr * 0.45);
        double w = 2 * M_PI * f / sr, cs = std::cos(w), al = std::sin(w) / (2 * std::pow(10.0, qdb / 20));
        norm((1 + cs) / 2, -(1 + cs), (1 + cs) / 2, 1 + al, -2 * cs, 1 - al);
    }
    void peaking(double sr, double f, double q, double gdb) {
        f = std::min(f, sr * 0.45);
        double A = std::pow(10.0, gdb / 40), w = 2 * M_PI * f / sr, cs = std::cos(w), al = std::sin(w) / (2 * q);
        norm(1 + al * A, -2 * cs, 1 - al * A, 1 + al / A, -2 * cs, 1 - al / A);
    }
    void lowshelf(double sr, double f, double gdb) {
        f = std::min(f, sr * 0.45);
        double A = std::pow(10.0, gdb / 40), w = 2 * M_PI * f / sr, cs = std::cos(w);
        double al = std::sin(w) / 2 * std::sqrt(2.0), sa = 2 * std::sqrt(A) * al;
        norm(A * ((A + 1) - (A - 1) * cs + sa), 2 * A * ((A - 1) - (A + 1) * cs), A * ((A + 1) - (A - 1) * cs - sa),
             (A + 1) + (A - 1) * cs + sa, -2 * ((A - 1) + (A + 1) * cs), (A + 1) + (A - 1) * cs - sa);
    }
    void highshelf(double sr, double f, double gdb) {
        f = std::min(f, sr * 0.45);
        double A = std::pow(10.0, gdb / 40), w = 2 * M_PI * f / sr, cs = std::cos(w);
        double al = std::sin(w) / 2 * std::sqrt(2.0), sa = 2 * std::sqrt(A) * al;
        norm(A * ((A + 1) + (A - 1) * cs + sa), -2 * A * ((A - 1) + (A + 1) * cs), A * ((A + 1) + (A - 1) * cs - sa),
             (A + 1) - (A - 1) * cs + sa, 2 * ((A - 1) - (A + 1) * cs), (A + 1) - (A - 1) * cs - sa);
    }
};

struct Delay {
    std::vector<float> b;
    uint32_t w = 0, mask = 0;
    void init(int minLen) {
        uint32_t n = 1;
        while (n < (uint32_t)minLen + 2) n <<= 1;
        b.assign(n, 0.f); mask = n - 1; w = 0;
    }
    inline void push(float x) { b[w & mask] = x; w++; }
    inline float tap(int d) const { return b[(w - 1 - d) & mask]; }
    void clear() { std::fill(b.begin(), b.end(), 0.f); }
};

// ---- De-swirl
// Low-bit-rate MP3 / AAC keep switching small parts of the treble on and off from one moment to the
// next; the ear hears that flicker as a watery "swirl" or tinkling "birdies". This takes 512-point
// spectra every 128 samples and, above 2.5 kHz only, bridges the sudden drop-outs: when a steady tone
// suddenly vanishes (more than 10 dB within 3 ms) it is carried on and let down over about 80 ms, so
// the on-off flicker becomes a steady tone. Rising sounds, drum hits and natural decays are followed
// exactly, so they stay crisp. Below 2.5 kHz the
// sound is rebuilt exactly. Delay: about 11 ms.
struct DeSwirl {
    static constexpr int N = 512, H = 128, NB = N / 2 + 1;
    double sr = 48000; int k0 = 53; float rel = 0.86f;
    std::vector<float> win, inL, inR, outL, outR, re, im;
    std::vector<float> env[2], phPrev[2], ph2[2], m1[2], m2[2]; std::vector<uint8_t> hole[2], stc[2];
    int inPos = 0, hop = 0; uint32_t oW = 0, omask = 0;
    void init(double rate) {
        sr = rate; k0 = std::max(1, (int)std::lround(2500.0 / (sr / N)));
        rel = (float)std::exp(-(double)H / sr / 0.080);
        win.resize(N); for (int i = 0; i < N; i++) win[i] = (float)std::sqrt(0.5 - 0.5 * std::cos(2 * M_PI * i / N));
        inL.assign(N, 0.f); inR.assign(N, 0.f); re.assign(N, 0.f); im.assign(N, 0.f);
        uint32_t n = 1; while (n < (uint32_t)(N * 4)) n <<= 1; outL.assign(n, 0.f); outR.assign(n, 0.f); omask = n - 1;
        for (int c = 0; c < 2; c++) { env[c].assign(NB, 0.f); phPrev[c].assign(NB, 0.f); ph2[c].assign(NB, 0.f); m1[c].assign(NB, 0.f); m2[c].assign(NB, 0.f); hole[c].assign(NB, 0); stc[c].assign(NB, 0); }
        reset();
    }
    void reset() {
        std::fill(inL.begin(), inL.end(), 0.f); std::fill(inR.begin(), inR.end(), 0.f);
        std::fill(outL.begin(), outL.end(), 0.f); std::fill(outR.begin(), outR.end(), 0.f);
        for (int c = 0; c < 2; c++) { std::fill(env[c].begin(), env[c].end(), 0.f); std::fill(phPrev[c].begin(), phPrev[c].end(), 0.f); std::fill(m1[c].begin(), m1[c].end(), 0.f); std::fill(m2[c].begin(), m2[c].end(), 0.f); std::fill(hole[c].begin(), hole[c].end(), 0); std::fill(stc[c].begin(), stc[c].end(), 0); std::fill(ph2[c].begin(), ph2[c].end(), 0.f); }
        inPos = 0; hop = 0; oW = 0;
    }
    void fft(bool inv) {
        for (int i = 1, j = 0; i < N; i++) { int bit = N >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); } }
        for (int len = 2; len <= N; len <<= 1) {
            double ang = (inv ? 2 : -2) * M_PI / len; float wr = (float)std::cos(ang), wi = (float)std::sin(ang);
            for (int i = 0; i < N; i += len) { float cr = 1, ci = 0;
                for (int j = 0; j < len / 2; j++) { int a = i + j, b = i + j + len / 2;
                    float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
                    float t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t; } } }
    }
    void frame(float strength) {
        for (int c = 0; c < 2; c++) {
            const std::vector<float> &x = c ? inR : inL;
            for (int i = 0; i < N; i++) { re[i] = x[(inPos + i) % N] * win[i]; im[i] = 0; }
            fft(false);
            for (int k = k0; k < NB; k++) {
                const float cur = std::sqrt(re[k] * re[k] + im[k] * im[k]);
                float &e = env[c][k]; uint8_t &h = hole[c][k], &st = stc[c][k];
                float &dph = ph2[c][k];                      // measured phase step per hop: the tone's real frequency
                const float p1 = m1[c][k];
                float ph = std::atan2(im[k], re[k]);
                if (h) {
                    e *= rel;
                    if (cur >= e * 0.7f || e < 1e-6f) { h = 0; st = 0; }   // the tone is back (or bridged long enough)
                } else {
                    const bool steadyNow = p1 > 1e-6f && cur > p1 * 0.6f && cur < p1 * 1.6f;
                    if (st >= 2 && cur < p1 * 0.5f) { h = 1; e = p1 * rel; }        // a steady tone dropping away
                    else { st = steadyNow ? (uint8_t)std::min(10, st + 1) : 0; if (cur > 1e-7f && p1 > 1e-7f) { float d = ph - phPrev[c][k]; d -= (float)(2 * M_PI) * std::floor((d + (float)M_PI) / (float)(2 * M_PI)); dph = d; } }
                }
                if (h) {   // bridge the gap: the tone carries on at its own frequency, slowly fading
                    ph = phPrev[c][k] + dph;
                    const float want = std::max(cur, e);
                    const float tr = re[k], ti = im[k];
                    re[k] = tr * (1 - strength) + want * std::cos(ph) * strength;
                    im[k] = ti * (1 - strength) + want * std::sin(ph) * strength;
                    m1[c][k] = std::max(cur, e);
                } else m1[c][k] = cur;
                phPrev[c][k] = ph;
            }
            for (int k = 1; k < NB - 1; k++) { re[N - k] = re[k]; im[N - k] = -im[k]; }
            im[0] = 0; im[N / 2] = 0;
            fft(true);
            std::vector<float> &o = c ? outR : outL;
            // sqrt-Hann in and out at 75 % overlap add up to 2, hence the 0.5
            const uint32_t start = oW + 1;
            for (int i = 0; i < N; i++) o[(start + i) & omask] += re[i] / N * win[i] * 0.5f;
        }
    }
    void process(float *L, float *R, int n, float strength) {
        for (int j = 0; j < n; j++) {
            inL[inPos] = L[j]; inR[inPos] = R[j]; inPos = (inPos + 1) % N;
            if (++hop >= H) { hop = 0; frame(strength); }
            L[j] = outL[oW & omask]; R[j] = outR[oW & omask];   // output lags the input by N samples
            outL[oW & omask] = 0; outR[oW & omask] = 0;
            oW++;
        }
    }
};

// ---- Wow & flutter fix
// Tape decks that ran unevenly make every note of a recording waver together (wow: slow, 0.3-6 Hz;
// flutter: faster). This follows the playing speed from the music itself: every 512 samples a
// 4096-point spectrum is taken, the exact frequency of each clear partial (instruments and voice) is
// found from its phase, and the median change of all partials from the previous frame gives how
// much the whole sound sped up or slowed down. Slow musical changes are ignored (only movements
// faster than about 0.1 Hz count), and the sound is read back from a short buffer at a speed that
// cancels the waver. Single notes moving on their own (a singer's vibrato, a slide) do not move the
// median, so they are left alone. Delay: about 70 ms.
struct WowFix {
    static constexpr int N = 4096, H = 512, NB = N / 2;
    double sr = 48000;
    std::vector<float> in, win, re, im, prevPh, prevF, buf;
    std::vector<uint8_t> prevPk;
    int inPos = 0, hopCount = 0, haveFrames = 0;
    uint32_t bw = 0, bmask = 0;
    double readOff = 0, cents = 0, centsLp = 0, rate = 1, rateTarget = 1, rateStep = 0;
    std::vector<float> scratch;
    void init(double rate_) {
        sr = rate_; in.assign(N, 0.f); win.resize(N); re.assign(N, 0.f); im.assign(N, 0.f);
        prevPh.assign(NB, 0.f); prevF.assign(NB, 0.f); prevPk.assign(NB, 0);
        for (int i = 0; i < N; i++) win[i] = 0.5f - 0.5f * (float)std::cos(2 * M_PI * i / N);
        uint32_t n = 1; while (n < (uint32_t)(N * 2 + 8)) n <<= 1; buf.assign(n * 2, 0.f); bmask = n - 1;
        reset();
    }
    void reset() {
        std::fill(in.begin(), in.end(), 0.f); std::fill(buf.begin(), buf.end(), 0.f);
        std::fill(prevPk.begin(), prevPk.end(), 0); inPos = 0; hopCount = 0; haveFrames = 0; bw = 0;
        readOff = 0; cents = 0; centsLp = 0; rate = 1; rateTarget = 1; rateStep = 0; hn = 0;
    }
    static float princarg(float p) { p = std::fmod(p + (float)M_PI, (float)(2 * M_PI)); if (p < 0) p += (float)(2 * M_PI); return p - (float)M_PI; }
    void fft() {
        for (int i = 1, j = 0; i < N; i++) { int bit = N >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); } }
        for (int len = 2; len <= N; len <<= 1) {
            double ang = -2 * M_PI / len; float wr = (float)std::cos(ang), wi = (float)std::sin(ang);
            for (int i = 0; i < N; i += len) { float cr = 1, ci = 0;
                for (int j = 0; j < len / 2; j++) { int a = i + j, b = i + j + len / 2;
                    float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
                    float t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t; } } }
    }
    // one analysis frame: how many cents the whole sound moved since the last frame
    void analyse() {
        for (int i = 0; i < N; i++) { re[i] = in[(inPos + i) % N] * win[i]; im[i] = 0; }
        fft();
        const double binHz = sr / N;
        const int k0 = std::max(2, (int)(250 / binHz)), k1 = std::min(NB - 2, (int)(6000 / binHz));
        float mx = 1e-12f;
        scratch.resize(NB);
        // peaks are judged against the loudest part of the WHOLE spectrum: when the 250-6000 Hz band holds only
        // leakage (a high tone, cymbals, hiss), its tiny ripples are not taken for notes, so nothing wavers
        double bandE = 0, allE = 1e-20;
        for (int k = 1; k < NB; k++) { float e = re[k] * re[k] + im[k] * im[k]; allE += e; mx = std::max(mx, e); if (k >= k0 - 1 && k <= k1 + 1) { scratch[k] = e; bandE += e; } }
        const bool bandOk = bandE > 0.15 * allE;
        std::vector<float> d; d.reserve(64);
        std::vector<float> curF(NB, 0.f); std::vector<uint8_t> curPk(NB, 0);
        for (int k = k0; k <= k1; k++) {
            float ph = std::atan2(im[k], re[k]);
            float exp_ = (float)(2 * M_PI * k * H / N);
            float dev = princarg(ph - prevPh[k] - exp_);
            prevPh[k] = ph;
            float p = scratch[k];
            if (!(p > scratch[k - 1] && p >= scratch[k + 1] && p > mx * 1e-3f)) continue;   // clear peaks only (-30 dB)
            float f = (float)((k + dev * N / (2 * M_PI * H)) * binHz);
            curF[k] = f; curPk[k] = 1;
            // the same partial one frame earlier (same bin or a neighbour)
            for (int q = -1; q <= 1; q++) {
                int kk = k + q;
                if (prevPk[kk] && prevF[kk] > 0 && f > 0) { float c = 1200.f * std::log2(f / prevF[kk]); if (std::fabs(c) < 40) d.push_back(c); break; }
            }
        }
        prevF.swap(curF); prevPk.swap(curPk);
        haveFrames++;
        double step = 0;
        if (bandOk && d.size() >= 3 && haveFrames > 2) { std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end()); step = d[d.size() / 2]; }
        // speed deviation in cents: accumulated steps, slowly pulled back to 0 (ignores drifts slower than ~0.1 Hz)
        const double hopRate = sr / H, leak = std::exp(-2 * M_PI * 0.1 / hopRate), lp = 1 - std::exp(-2 * M_PI * 12.0 / hopRate);
        cents = cents * leak + step;
        cents = std::max(-60.0, std::min(60.0, cents));
        centsLp += (cents - centsLp) * lp;
    }
    // speed history: one value per hop, smoothed over 3 hops centred on its own time, so the
    // correction lines up exactly with the sound it was measured on
    static constexpr int HN = 64;
    double hist[HN] = {0}, histT[HN] = {0}, sm[HN] = {0}; int hn = 0;
    static constexpr int D = N / 2 + H / 2 + 2 * H;   // read delay (samples): ~69 ms at 48 kHz
    double centsAt(double t) {
        // newest smoothed value belongs to hop hn-2
        int newest = hn - 2;
        if (newest < 1) return 0;
        int lo = std::max(1, newest - HN + 3);
        if (t >= histT[newest % HN]) return sm[newest % HN];
        for (int m = newest; m > lo; m--) {
            double t1 = histT[m % HN], t0 = histT[(m - 1) % HN];
            if (t >= t0) { double u = (t - t0) / std::max(1.0, t1 - t0); return sm[(m - 1) % HN] + (sm[m % HN] - sm[(m - 1) % HN]) * u; }
        }
        return sm[lo % HN];
    }
    // strength 0..1
    void process(float *L, float *R, int n, float strength) {
        for (int j = 0; j < n; j++) {
            buf[(bw & bmask) * 2] = L[j]; buf[(bw & bmask) * 2 + 1] = R[j]; bw++;
            in[inPos] = 0.5f * (L[j] + R[j]); inPos = (inPos + 1) % N;
            if (++hopCount >= H) {
                hopCount = 0; analyse();
                hist[hn % HN] = cents; histT[hn % HN] = (double)bw - N / 2 - H / 2;
                if (hn >= 2) { int m = hn - 1; sm[m % HN] = (hist[(m - 1) % HN] + 2 * hist[m % HN] + hist[(m + 1) % HN]) / 4; }
                hn++;
            }
            double pos = (double)bw - 1 - D + readOff;   // fractional read position
            double c = centsAt(pos) * strength;
            readOff += std::pow(2.0, -c / 1200.0) - 1;
            readOff = std::max(-(double)N * 0.3, std::min((double)N * 0.3, readOff));
            double fl = std::floor(pos); float t = (float)(pos - fl); uint32_t i1 = (uint32_t)(int64_t)fl;
            auto at = [&](uint32_t i, int ch) { return buf[(i & bmask) * 2 + ch]; };
            // 6-point Lagrange between the nearest samples: keeps cymbals and treble (Catmull-Rom lost about 2 dB)
            const double d = t, cm2 = -d * (d * d - 1) * (d - 2) * (d - 3) / 120, cm1 = d * (d - 1) * (d * d - 4) * (d - 3) / 24,
                         c0 = -(d * d - 1) * (d * d - 4) * (d - 3) / 12, c1 = d * (d + 1) * (d * d - 4) * (d - 3) / 12,
                         c2 = -d * (d * d - 1) * (d + 2) * (d - 3) / 24, c3 = d * (d * d - 1) * (d * d - 4) / 120;
            for (int ch = 0; ch < 2; ch++) {
                float v = (float)(cm2 * at(i1 - 2, ch) + cm1 * at(i1 - 1, ch) + c0 * at(i1, ch) + c1 * at(i1 + 1, ch) + c2 * at(i1 + 2, ch) + c3 * at(i1 + 3, ch));
                if (ch == 0) L[j] = v; else R[j] = v;
            }
        }
    }
};


struct Comb {
    std::vector<float> b; int i = 0; float store = 0;
    void init(int n) { b.assign(std::max(1, n), 0.f); i = 0; store = 0; }
    inline float run(float x, float fb, float damp) {
        float o = b[i];
        store = o * (1 - damp) + store * damp;
        b[i] = x + store * fb;
        if (++i >= (int)b.size()) i = 0;
        return o;
    }
};
struct Allpass {
    std::vector<float> b; int i = 0;
    void init(int n) { b.assign(std::max(1, n), 0.f); i = 0; }
    inline float run(float x) {
        float bo = b[i], o = -x + bo;
        b[i] = x + bo * 0.5f;
        if (++i >= (int)b.size()) i = 0;
        return o;
    }
};

constexpr int FFTN = 8192;

struct Engine {
    double sr = 48000;
    int inCh = 2;
    float S[NPARAM];     // smoothed settings
    float C[NPARAM];     // settings the filters were last designed for
    bool fresh = true;

    Biquad rumble, hum, bass, bands[8], clarity, hiss;
    Biquad bassR[4]; bool bassCutOn = false;   // bass range: steep shelves, boost between the lower and upper edge only
    Biquad eqx[20]; int eqMode = 8, eqN = 0;   // 10- or 20-band layout (the 8-band one uses bands[])
    // click repair (port of the web worklet)
    struct DC { std::vector<float> buf; std::vector<uint8_t> bad; float m = 1e-4f, x1 = 0, x2 = 0; int hold = 0; } dc[2];
    int64_t dcW = 0;
    // tube
    Biquad tDc, tLo, tHi; double tK = -1, tNorm = 1, tOff = 0, tGain = 1, tDrive = -1; float tPrev[2] = {0, 0};
    // bass enhancer
    Biquad bxLp, bxHp, bxTop, bxLp2, vxRoomHp; double bxEnv[2] = {0, 0}, bxEA = 0, bxER = 0;
    // dialogue / width
    Biquad ms0, ms1, ms2;
    // tape NR: treble split, envelope, learned hiss floor, smoothed gain
    Biquad nrHp, nrHp2, nrLp, nrLp2; double nrEnv = 0, nrFloor = 1e-3, nrG = 1, nrBlk = 0; int nrN = 0;
    double nrAtt = 0, nrRel = 0, nrOpen = 0, nrClose = 0, nrRise = 1;
    // B-decode: level-dependent treble cut
    Biquad bdHp, bdHp2, bdLp, bdLp2; double bdEnv = 0, bdG = 1, bdAtt = 0, bdRel = 0, bdSm = 0;
    // clarity HD: three bands, lows and mids slightly later than highs, dynamic high lift
    // clarity HD (reworked in 4.9): treble band only, lows slightly later, smooth treble lift
    Biquad bbDet, bbShelf, bbLow; Delay bbDL[2]; double bbEnv = 0, bbSlow = 0, bbA = 0, bbR = 0, bbSa = 0, bbSr = 0, bbG = 0, bbGs = 0, bbDesigned = -99;
    // MP3 enhance: rebuilds the treble a low-bit-rate encoder cut off above fc
    Biquad hfSrcHp1, hfSrcHp2, hfSrcLp1, hfSrcLp2, hfGenHp1, hfGenHp2, hfGenLp, hfDc;
    double hfFc = 0, hfEnvS[2] = {0, 0}, hfEnvG[2] = {0, 0}, hfK[2] = {0, 0}, hfEa = 0, hfKs = 0;
    static constexpr int HFN = 2048;
    std::vector<float> hfBuf, hfRe, hfIm, hfWin; std::vector<double> hfAvg; int hfPos = 0, hfBlocks = 0;
    // Mach3 bass: low band split off, deep boost, gently compressed so it stays tight
    Biquad m3Lp1, m3Lp2, m3Hp1, m3Hp2, m3Sub, m3Pk, m3hLp, m3hLp2, m3hHp, m3hHp2, m3hTop, m3hTop2;
    double m3Shape = -1, m3hDesigned = -1, m3hEnv = 0, m3hDc = 0, tbFDesigned = -1; double m3Env = 0, m3G = 1, m3A = 0, m3R = 0;
    // headphone crossfeed: low/mid part of each side, slightly later, into the other ear
    Biquad xfLp; Delay xfD[2]; int xfDelay = 13;
    // exciter: treble band gently saturated, only the new harmonics mixed back in
    Biquad exHp, exHp2, exLp, exOut, exOut2;
    // extras (all off by default)
    Biquad loudLo, loudHi; bool loudOn = false;
    Biquad svLp1, svLp2, svHp1, svHp2, svTop;
    Biquad spHp1, spHp2;                                   // speaker-safe bass: nothing below ~110 Hz reaches a phone speaker
    Biquad dsHp; double dsHi = 0, dsAll = 0, dsG = 1, dsAtt = 0, dsRel = 0, dsEnvK = 0;
    Delay p2sD; Biquad p2sHp, p2sLp; double p2sLL = 0, p2sRR = 0, p2sLR = 0, p2sAmt = 0, p2sK = 0; int p2sN = 0;
    float tpH[2][5] = {{0, 0, 0, 0, 0}, {0, 0, 0, 0, 0}};
    double bcG = -1, bcHi = -1, bcLo = -1, bcSr = -1;       // bass range filters are recalculated only when they change
    // wide 3D: side widening above the bass, a little space, bass lift
    Biquad wHpS, wAmbHp, wAmbLp, wBass; Delay wDel; int wAmbD = 600;
    // virtualizer
    Delay vxL, vxR, vxSide; Biquad vxShadow, vxRear; Comb cbL[4], cbR[4]; Allpass apL[2], apR[2];
    int itd = 13, sideD = 720;
    // classic Android effects (modelled on the AOSP bundle that phones like the Redmi 2 used)
    // bass boost: 2nd-order high-pass protecting the speaker, a band-pass at 90 Hz (Q 1.4) added on top
    // with up to +15 dB, and an automatic gain control that keeps the boosted bass from clipping
    Biquad cbHp, cbBp; double cbAgc = 1, cbAgcA = 0, cbAgcR = 0, cbG = 0;
    // virtualizer (headphone "concert sound"): stereo enhancer (side lifted above 150 Hz), a small
    // early-reflection room fed from both channels, a gentle treble lift, and level compensation
    Biquad cvSideHp, cvRevLp, cvTreb; Delay cvDL, cvDR; Allpass cvApL, cvApR; double cvK = 0;
    int cvT1 = 0, cvT2 = 0, cvT3 = 0, cvT4 = 0;
    // True bass (SRS TruBass style): the low bass (40-120 Hz) is turned into its upper harmonics
    // (100-320 Hz) which are mixed in, so the ear hears the deep note even on earphones and speakers
    // that cannot play it, plus a small real lift at 60 Hz
    Biquad tbHp, tbLp, tbHHp, tbHLp, tbLift, tbHp2, tbLp2, tbHHp2, tbHLp2; double tbDc = 0, tbDcA = 0, tbEnv = 0, tbEA = 0, tbER = 0; double tbDesigned = -1;
    WowFix wow; bool wowOn = false;
    DeSwirl dsw; bool dswOn = false;
    // Mega bass (Sony style): about +9 dB around 60 Hz, broad and warm, with a high-pass at 25 Hz so
    // the boost does not go into inaudible rumble
    Biquad mbPk, mbHp; float mbDesigned = -1;
    // ViVA 3D (BBE-style stereo expansion): the side signal lifted in the 200 Hz - 7 kHz range, plus a
    // little negative crosstalk (a fraction of a millisecond late) that throws the sound past the speakers;
    // centred sound (voice) is not touched, mono recordings pass unchanged
    Biquad vvHp, vvLp, vvXlp; Delay vvD; int vvT = 0;
    // leveler
    double levEnv = 0, levAtt = 0, levRel = 0;
    // anti-pumping leveler: bass-free side chain, average (not peak) loudness, dual-speed recovery,
    // gentle squeeze of loud parts and a gated lift of soft parts
    Biquad lvSc; double lvMs = 0, lvMsA = 0, lvFast = 0, lvSlow = 0, lvUp = 0, lvGain = 0;
    double lvFA = 0, lvFR = 0, lvSA = 0, lvSR = 0, lvUA = 0, lvGS = 0;
    // limiter (port of the web worklet)
    int L = 240; static constexpr int LN = 8192;
    std::vector<float> lb0, lb1, req; std::vector<double> dq; uint64_t lh = 0, lt = 0, lw = 0; double lg = 1, lRel = 0, lAtt = 0;
    int lHold = 0, lHoldN = 1440; double lAct = 0, lActK = 0, lgS = 1, lsAtt = 0, lsRel = 0, evG = 1, evK = 0;   // + slow limiter floor; equal-volume gain glide   // hold after each peak; how busy the limiter is (1 s average)
    // auto headroom: peak level of the music before and after the effects (preamp excluded), followed slowly
    double preLast = 1, preNext = 1;
    double hrTarget = 1, hrG = 1, hrPre = 0, hrPost = 0, hrRel = 0, hrDn = 0, hrUp = 0; float P55 = 0;
    // analysis
    std::vector<float> an, win; int anPos = 0; std::vector<float> re, im;
    std::mutex resM; float res[52] = {0};
    double anLL = 0, anRR = 0, anLR = 0, anPk = 0;   // stereo and peak stats for the analysis window

    void configure(int rate, int ch) {
        sr = rate > 0 ? rate : 48000; inCh = ch > 0 ? ch : 2; fresh = true;
        for (auto &d : dc) { d.buf.assign(4096, 0.f); d.bad.assign(4096, 0); d.m = 1e-4f; d.x1 = d.x2 = 0; d.hold = 0; }
        dcW = 0;
        itd = (int)std::lround(0.00027 * sr); sideD = (int)std::lround(0.015 * sr);
        vxL.init(itd + 4); vxR.init(itd + 4); vxSide.init(sideD + 4);
        vxShadow.lowpass(sr, 2200, 0.707); vxRear.lowpass(sr, 6500, 0.707);
        const int cl[4] = {1116, 1188, 1277, 1356}, al[2] = {556, 441};
        double sc = sr / 44100.0;
        for (int i = 0; i < 4; i++) { cbL[i].init((int)(cl[i] * sc)); cbR[i].init((int)((cl[i] + 23) * sc)); }
        for (int i = 0; i < 2; i++) { apL[i].init((int)(al[i] * sc)); apR[i].init((int)((al[i] + 23) * sc)); }
        cbAgcA = 1 - std::exp(-1.0 / (0.015 * sr)); cbAgcR = 1 - std::exp(-1.0 / (1.2 * sr)); cbAgc = 1;
        cvT1 = (int)std::lround(0.0074 * sr); cvT2 = (int)std::lround(0.0113 * sr); cvT3 = (int)std::lround(0.0157 * sr); cvT4 = (int)std::lround(0.0191 * sr);
        cvDL.init(cvT4 + 8); cvDR.init(cvT4 + 8);
        cvApL.init((int)std::lround(0.0051 * sr)); cvApR.init((int)std::lround(0.0067 * sr));
        cvSideHp.highpass(sr, 150, -3.01); cvRevLp.lowpass(sr, 5000, -3.01);
        vvHp.highpass(sr, 200, -3.01); vvLp.lowpass(sr, 7000, -3.01); vvXlp.lowpass(sr, 3000, -3.01);
        vvT = std::max(1, (int)std::lround(0.00025 * sr)); vvD.init(vvT + 8);
        wow.init(sr); wowOn = false;
        tbHp.highpass(sr, 30, -3.01); tbHp2 = tbHp; tbLp.lowpass(sr, 80, -3.01); tbLp2 = tbLp; tbHHp.highpass(sr, 70, -3.01); tbHHp2 = tbHHp; tbHLp.lowpass(sr, 240, -3.01); tbHLp2 = tbHLp; tbDcA = 1 - std::exp(-1.0 / (0.05 * sr)); tbEA = 1 - std::exp(-1.0 / (0.001 * sr)); tbER = 1 - std::exp(-1.0 / (0.2 * sr)); tbDesigned = -1; tbFDesigned = -1; m3hDesigned = -1; dsw.init(sr); dswOn = false;
        levAtt = std::exp(-1.0 / (0.008 * sr)); levRel = std::exp(-1.0 / (0.3 * sr)); levEnv = 0;
        lvSc.highpass(sr, 120, -3.01);   // the leveller listens above the bass: kick drums no longer make the voice duck (pumping)
        lvMsA = 1 - std::exp(-1.0 / (0.040 * sr));                                   // loudness: 40 ms average
        lvFA = 1 - std::exp(-1.0 / (0.030 * sr)); lvFR = 1 - std::exp(-1.0 / (0.25 * sr));   // quick part
        lvSA = 1 - std::exp(-1.0 / (0.40 * sr)); lvSR = 1 - std::exp(-1.0 / (2.5 * sr));    // slow part
        lvUA = 1 - std::exp(-1.0 / (1.2 * sr));                                       // lift of soft parts
        lvGS = 1 - std::exp(-1.0 / (0.010 * sr));                                     // final de-zipper
        lvMs = lvFast = lvSlow = lvUp = lvGain = 0;
        L = std::max(16, (int)std::lround(sr * 0.005));
        lb0.assign(LN, 0.f); lb1.assign(LN, 0.f); req.assign(LN, 1.f); dq.assign(LN, 0.0); lh = lt = lw = 0; lg = 1;
        lRel = std::exp(-1.0 / (0.08 * sr)); lAtt = std::exp(-4.0 / L); lHoldN = (int)(0.05 * sr); lActK = std::exp(-1.0 / sr); lsAtt = 1 - std::exp(-1.0 / (0.5 * sr)); lsRel = 1 - std::exp(-1.0 / (4.0 * sr)); evK = 1 - std::exp(-1.0 / (2.5 * sr));
        // per-sample time constants (scaled by the block length where they are used): peaks held ~10 s,
        // headroom lowered over ~6 s and raised again over ~60 s, never stepping
        hrRel = 1.0 / (10.0 * sr); hrDn = 1.0 / (6.0 * sr); hrUp = 1.0 / (60.0 * sr);
        hrPre = hrPost = 0;   // hrTarget is kept: the next song starts at the level the last one settled at
        an.assign(FFTN, 0.f); anPos = 0; re.assign(FFTN, 0.f); im.assign(FFTN, 0.f);
        win.resize(FFTN);
        for (int i = 0; i < FFTN; i++) win[i] = 0.5f - 0.5f * std::cos(2 * M_PI * i / (FFTN - 1));
        tK = -1; tDrive = -1;
        vxRoomHp.highpass(sr, 200, -3.01); bxLp.lowpass(sr, 120, 0.707); bxLp2 = bxLp; bxHp.highpass(sr, 90, 0.707); bxTop.lowpass(sr, 420, 0.707); bxEA = 1 - std::exp(-1.0 / (0.001 * sr)); bxER = 1 - std::exp(-1.0 / (0.2 * sr));
        tDc.highpass(sr, 12, 0.707);
        auto tc = [&](double sec) { return 1 - std::exp(-1.0 / (sec * sr)); };
        // Linkwitz-Riley crossovers: low + high add back to the original sound exactly
        nrHp.highpass(sr, 3500, -3.01); nrHp2 = nrHp; nrLp.lowpass(sr, 3500, -3.01); nrLp2 = nrLp;
        nrAtt = tc(0.005); nrRel = tc(0.10); nrOpen = tc(0.003); nrClose = tc(0.06);
        nrRise = std::pow(10.0, 3.0 / 20.0 * 64.0 / (2.0 * sr));   // the learned floor creeps up 3 dB per 2 s
        bdHp.highpass(sr, 1500, -3.01); bdHp2 = bdHp; bdLp.lowpass(sr, 1500, -3.01); bdLp2 = bdLp; bdAtt = tc(0.002); bdRel = tc(0.05); bdSm = tc(0.004);
        bbDet.highpass(sr, 4500, -3.01); bbDesigned = -99;
        for (int c = 0; c < 2; c++) bbDL[c].init(8);
        bbA = tc(0.005); bbR = tc(0.08); bbSa = tc(0.05); bbSr = tc(0.4); bbGs = tc(0.01);
        hfBuf.assign(HFN, 0.f); hfRe.assign(HFN, 0.f); hfIm.assign(HFN, 0.f); hfWin.resize(HFN); hfAvg.assign(HFN / 2, 0.0);
        for (int i = 0; i < HFN; i++) hfWin[i] = 0.5f - 0.5f * std::cos(2 * M_PI * i / (HFN - 1));
        hfPos = 0; hfBlocks = 0; hfFc = 0; hfEa = tc(0.01); hfKs = tc(0.02);
        hfDc.highpass(sr, 400, -3.01);
        m3Lp1.lowpass(sr, 120, -3.01); m3Lp2 = m3Lp1; m3Hp1.highpass(sr, 120, -3.01); m3Hp2 = m3Hp1; m3Sub.highpass(sr, 30, -3.01); m3Pk.peaking(sr, 60, 0.6, 0); m3G = 0; m3Shape = -1;
        m3A = tc(0.03); m3R = tc(0.35);   // slow enough not to bend the bass wave
        xfLp.lowpass(sr, 700, -3.01); xfDelay = (int)std::lround(0.0003 * sr);
        for (int c = 0; c < 2; c++) xfD[c].init(xfDelay + 4);
        spHp1.highpass(sr, 110, -5.33); spHp2.highpass(sr, 110, 2.32);
        svLp1.lowpass(sr, 150, -3.01); svLp2 = svLp1; svHp1.highpass(sr, 110, -3.01); svHp2 = svHp1; svTop.lowpass(sr, 400, -3.01);
        dsHp.highpass(sr, 5000, -3.01); dsAtt = 1 - std::exp(-1.0 / (0.001 * sr)); dsRel = 1 - std::exp(-1.0 / (0.06 * sr)); dsEnvK = 1 - std::exp(-1.0 / (0.004 * sr));
        p2sD.init((int)(0.012 * sr) + 4); p2sHp.highpass(sr, 300, -3.01); p2sLp.lowpass(sr, 6000, -3.01); p2sK = 1 - std::exp(-1.0 / (0.4 * sr));
        exHp.highpass(sr, 2500, -3.01); exHp2 = exHp; exLp.lowpass(sr, 7000, -3.01); exOut.highpass(sr, 5000, -3.01); exOut2 = exOut;
        wHpS.highpass(sr, 180, -3.01); wAmbHp.highpass(sr, 300, -3.01); wAmbLp.lowpass(sr, 7000, -3.01);
        wAmbD = (int)std::lround(0.013 * sr); wDel.init(wAmbD + 4);
        resetState();
    }
    void resetState() {
        Biquad *all[] = {&rumble, &hum, &bass, &bassR[0], &bassR[1], &bassR[2], &bassR[3], &clarity, &hiss, &tDc, &tLo, &tHi, &bxLp, &bxHp, &bxTop, &ms0, &ms1, &ms2, &vxShadow, &vxRear,
                         &nrHp, &nrHp2, &nrLp, &nrLp2, &bdHp, &bdHp2, &bdLp, &bdLp2, &bbDet, &bbShelf, &bbLow, &wHpS, &wAmbHp, &wAmbLp, &wBass,
                         &hfSrcHp1, &hfSrcHp2, &hfSrcLp1, &hfSrcLp2, &hfGenHp1, &hfGenHp2, &hfGenLp, &hfDc,
                         &m3Lp1, &m3Lp2, &m3Hp1, &m3Hp2, &m3Sub, &m3Pk, &xfLp, &exHp, &exHp2, &exLp, &exOut, &exOut2,
                         &loudLo, &loudHi, &spHp1, &spHp2, &svLp1, &svLp2, &svHp1, &svHp2, &svTop, &dsHp, &p2sHp, &p2sLp};
        for (auto *b : all) b->reset();
        wow.reset(); dsw.reset();
        p2sD.clear(); dsHi = dsAll = 0; dsG = 1; for (auto &h : tpH) for (auto &q : h) q = 0;
        for (auto &b : bands) b.reset();
        for (auto &b : eqx) b.reset();
        for (auto &d : dc) { std::fill(d.buf.begin(), d.buf.end(), 0.f); std::fill(d.bad.begin(), d.bad.end(), 0); d.x1 = d.x2 = 0; d.hold = 0; }
        vxL.clear(); vxR.clear(); vxSide.clear();
        for (auto &c : cbL) { std::fill(c.b.begin(), c.b.end(), 0.f); c.store = 0; }
        for (auto &c : cbR) { std::fill(c.b.begin(), c.b.end(), 0.f); c.store = 0; }
        for (auto &a : apL) std::fill(a.b.begin(), a.b.end(), 0.f);
        for (auto &a : apR) std::fill(a.b.begin(), a.b.end(), 0.f);
        std::fill(lb0.begin(), lb0.end(), 0.f); std::fill(lb1.begin(), lb1.end(), 0.f); std::fill(req.begin(), req.end(), 1.f);
        lh = lt = lw = 0; lg = 1; lHold = 0; lAct = 0; levEnv = 0; lvSc.reset(); lvMs = lvFast = lvSlow = lvUp = lvGain = 0; tPrev[0] = tPrev[1] = 0; anPos = 0;
        nrEnv = 0; nrFloor = 1e-3; nrG = 1; nrBlk = 0; nrN = 0; bdEnv = 0; bdG = 1; bbEnv = bbSlow = 0; bbG = 0; bbDesigned = -99;
        for (int c = 0; c < 2; c++) { if (!bbDL[c].b.empty()) bbDL[c].clear(); hfEnvS[c] = hfEnvG[c] = hfK[c] = 0; }
        m3Env = 0; m3G = -1;
        for (int c = 0; c < 2; c++) if (!xfD[c].b.empty()) xfD[c].clear();
        if (!wDel.b.empty()) wDel.clear();
    }

    void design() {
        if (S[64] > 0.01f) { cbHp.highpass(sr, 55, -3.01); cbBp.peaking(sr, 90, 1.0, 0); cbBpDesign(); }
        if (S[63] > 0.01f) cvTreb.highshelf(sr, 3000, 3.0 * S[63] / 100.0);
        rumble.highpass(sr, 20 + S[14] * 1.25, 0.707);
        hum.peaking(sr, 50, 5, -0.24 * S[13]);
        bass.lowshelf(sr, S[34] > 1 ? S[34] : 100, S[8]);
        // bass range: steep (4th-order) shelves up at the upper edge and back down at the lower edge,
        // so only the range between is lifted; the gain is trimmed so the range reaches the set boost
        bassCutOn = S[8] > 0.01f && S[56] > 30.5f && S[56] < (S[34] > 1 ? S[34] : 100) * 0.95f;
        loudOn = S[57] > 0.01f || S[58] > 0.01f;
        if (loudOn) { loudLo.lowshelf(sr, 90, S[57]); loudHi.highshelf(sr, 9000, S[58]); }
        if (bassCutOn && !(bcG == S[8] && bcHi == S[34] && bcLo == S[56] && bcSr == sr)) {
            bcG = S[8]; bcHi = S[34]; bcLo = S[56]; bcSr = sr;
            const double hiHz = S[34] > 1 ? S[34] : 100;
            double g2 = S[8];
            for (int it = 0; it < 5; it++) {
                bassR[0].lowshelf4(sr, hiHz, g2, 1); bassR[1].lowshelf4(sr, hiHz, g2, 2);
                bassR[2].lowshelf4(sr, S[56], -g2, 1); bassR[3].lowshelf4(sr, S[56], -g2, 2);
                double pk = 0;
                for (int k = 0; k < 64; k++) { double w = 2 * M_PI * 20.0 * std::pow(25.0, k / 63.0) / sr, m = 1; for (auto &q : bassR) m *= q.mag2(w); pk = std::max(pk, m); }
                double pkDb = 10 * std::log10(pk + 1e-30);
                if (pkDb < 0.1 || std::fabs(pkDb - S[8]) < 0.05) break;
                g2 = std::min(S[8] + 12.0, g2 * S[8] / pkDb);
            }
        }
        static const double F[8] = {70, 150, 400, 1000, 2400, 5000, 7000, 10000};
        for (int i = 0; i < 8; i++) bands[i].peaking(sr, F[i], 0.9, S[i]);
        {
            int m = (int)std::lround(S[33]);
            eqMode = (m == 10 || m == 20) ? m : 8;
            static const double F10[10] = {60, 100, 240, 500, 1000, 1800, 3400, 5700, 9000, 13000};
            static const double F20[20] = {40, 60, 80, 100, 120, 140, 160, 180, 200, 220, 300, 500,
                                           1000, 2000, 3000, 4000, 6000, 8000, 10000, 13000};
            double qs[20], gs[20]; const double *Fs = nullptr;
            if (eqMode == 10) {
                eqN = 10; Fs = F10;
                for (int i = 0; i < 10; i++) qs[i] = 1.0;                                        // soft, wide
            } else if (eqMode == 20) {
                eqN = 20; Fs = F20;
                for (int i = 0; i < 20; i++) {                                                   // width set by the neighbours
                    double lo = i > 0 ? F20[i - 1] : F20[0] * 0.67, hi = i < 19 ? F20[i + 1] : F20[19] * 1.4;
                    qs[i] = std::max(1.4, std::min(4.5, F20[i] / ((hi - lo) / 2)));   // at most Q 4.5: narrower bass bands rang (boomy, boxy)
                }
            } else eqN = 0;
            if (eqN) {
                // neighbouring bands overlap: set together they would add up (all +12 gave up to +22 dB).
                // The band gains are corrected so the sound at each band's frequency matches its slider.
                bool any = false;
                for (int i = 0; i < eqN; i++) { gs[i] = S[35 + i]; any = any || std::fabs(gs[i]) > 0.01; }
                for (int it = 0; any && it < 8; it++) {
                    for (int i = 0; i < eqN; i++) eqx[i].peaking(sr, Fs[i], qs[i], gs[i]);
                    for (int i = 0; i < eqN; i++) {
                        double w = 2 * M_PI * std::min(Fs[i], sr * 0.45) / sr, tot = 0;
                        for (int k2 = 0; k2 < eqN; k2++) tot += 10 * std::log10(eqx[k2].mag2(w) + 1e-30);
                        gs[i] = std::max(-24.0, std::min(24.0, gs[i] + 0.6 * (S[35 + i] - tot)));
                    }
                }
                for (int i = 0; i < eqN; i++) eqx[i].peaking(sr, Fs[i], qs[i], gs[i]);
            }
        }
        clarity.peaking(sr, 8000, 1, S[9]);
        hiss.highshelf(sr, 8000, -0.15 * S[11]);
        double w = (S[16] - 50) / 50.0, dr = S[15];
        tLo.lowshelf(sr, 180, w * 4 + dr / 100 * 1.5);
        tHi.highshelf(sr, 6500, -w * 3 - dr / 100 * 2);
        double t = S[17] / 100.0;
        wBass.lowshelf(sr, 90, S[26] / 100.0 * 4.0);
        bbLow.lowshelf(sr, 120, S[25] / 100.0 * 1.5);
        ms0.peaking(sr, 300, 0.9, -t * 3); ms1.peaking(sr, 2600, 0.8, t * 7); ms2.peaking(sr, 5200, 1.1, t * 3);
        double k = std::round((1 + dr / 100 * 4) * 20) / 20;
        if (k != tK || dr != tDrive) {
            tK = k; tDrive = dr;
            double b = 0.18;
            tOff = std::tanh(b); tNorm = std::tanh(k + b) - tOff;
            double slope = k * (1 - tOff * tOff);
            tGain = tNorm / slope * dbToGain(dr / 100 * 2.4);
        }
        std::memcpy(C, S, sizeof(S));
    }

    inline float tubeShape(float x) const {
        x = clampf(x, -1.f, 1.f);
        return (float)((std::tanh(tK * x + 0.18) - tOff) / tNorm);
    }
    static inline float bassShape(float x) {
        x = clampf(x, -1.f, 1.f);
        return std::tanh(3 * x) * 0.6f + std::fabs(x) * 0.5f;
    }

    static inline size_t mi(int64_t i) { return (size_t)((uint64_t)i & 4095u); }
    void declickRepair(DC &d, int64_t start, int64_t limit) {
        int64_t e = start;
        while (e < limit - 1 && d.bad[mi(e)] && e - start < 64) e++;
        if (d.bad[mi(e)]) { for (int64_t j = start; j <= e; j++) d.bad[mi(j)] = 0; return; }
        float a = d.buf[mi(start - 1)], b = d.buf[mi(e)];
        int64_t len = e - start + 1;
        for (int64_t j = start; j < e; j++) { d.buf[mi(j)] = a + (b - a) * ((float)(j - start + 1) / len); d.bad[mi(j)] = 0; }
    }

    // ---- analysis for the auto enhancer (same measurements the web version made)
    void fft() {
        int n = FFTN;
        for (int i = 1, j = 0; i < n; i++) {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
        }
        for (int len = 2; len <= n; len <<= 1) {
            double ang = -2 * M_PI / len;
            float wr = (float)std::cos(ang), wi = (float)std::sin(ang);
            for (int i = 0; i < n; i += len) {
                float cr = 1, ci = 0;
                for (int j = 0; j < len / 2; j++) {
                    int a = i + j, b = i + j + len / 2;
                    float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
                    float t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
                }
            }
        }
    }
    std::vector<float> *blkLog = nullptr;   // set only in the whole-file analyser: level of every block
    void analyseBlock() {
        double r = 0;
        for (int i = 0; i < FFTN; i++) r += (double)an[i] * an[i];
        r = std::sqrt(r / FFTN);
        if (blkLog) blkLog->push_back((float)r);
        if (r <= 2e-4) { anLL = anRR = anLR = anPk = 0; return; }
        for (int i = 0; i < FFTN; i++) { re[i] = an[i] * win[i]; im[i] = 0; }
        fft();
        const int bins = FFTN / 2;
        struct Z { double *a[4]; ~Z() { for (auto p : a) *p = 0; } } zz{{&anLL, &anRR, &anLR, &anPk}};
        double hz = sr / FFTN, nn = (double)FFTN * FFTN;
        auto pw = [&](int i) { i = std::max(1, std::min(bins - 1, i)); return ((double)re[i] * re[i] + (double)im[i] * im[i]) / nn; };
        static const double E[8][2] = {{45, 105}, {105, 250}, {250, 650}, {650, 1600}, {1600, 3600}, {3600, 6000}, {6000, 8500}, {8500, 13000}};
        double acc[8];
        for (int b = 0; b < 8; b++) {
            double s = 0;
            int i0 = std::max(1, (int)std::floor(E[b][0] / hz)), i1 = std::min(bins - 1, (int)std::ceil(E[b][1] / hz));
            for (int k = i0; k <= i1; k++) s += pw(k);
            acc[b] = s;
        }
        double humOn = pw((int)std::lround(50 / hz)) + pw((int)std::lround(100 / hz));
        double humOff = (pw((int)std::lround(38 / hz)) + pw((int)std::lround(70 / hz)) + pw((int)std::lround(85 / hz)) + pw((int)std::lround(125 / hz))) / 2;
        double sub = 0;
        for (int q = 1; q <= (int)std::lround(30 / hz); q++) sub += pw(q);
        double b32[32];
        for (int b = 0; b < 32; b++) {
            double f0 = 30.0 * std::pow(16000.0 / 30.0, b / 32.0), f1 = 30.0 * std::pow(16000.0 / 30.0, (b + 1) / 32.0), s = 0;
            int i0 = std::max(1, (int)std::floor(f0 / hz)), i1 = std::min(bins - 1, std::max(i0, (int)std::ceil(f1 / hz) - 1));
            for (int k = i0; k <= i1; k++) s += pw(k);
            b32[b] = s;
        }
        if (resM.try_lock()) {
            res[0] += 1; res[1] += (float)r; res[2] += (float)humOn; res[3] += (float)humOff; res[4] += (float)sub;
            for (int b = 0; b < 8; b++) res[5 + b] += (float)acc[b];
            for (int b = 0; b < 32; b++) res[13 + b] += (float)b32[b];
            res[45] += (float)anLL; res[46] += (float)anRR; res[47] += (float)anLR;
            res[48] = std::max(res[48], (float)anPk);
            res[49] = res[49] == 0 ? (float)r : std::min(res[49], (float)r);
            res[50] = std::max(res[50], (float)r);
            res[51] += (float)(r * r);
            resM.unlock();
        }
    }

    // whole-file analysis: the same measurements as while playing, fed straight from the decoder
    void anaFeed(const uint8_t *in, int frames, bool isFloat) {
        const int16_t *i16 = reinterpret_cast<const int16_t *>(in);
        const float *f32 = reinterpret_cast<const float *>(in);
        for (int fi = 0; fi < frames; fi++) {
            auto smp = [&](int c) -> float { int idx = fi * inCh + c; return isFloat ? f32[idx] : i16[idx] * (1.f / 32768.f); };
            float l, r;
            if (inCh == 1) { l = r = smp(0); } else { l = smp(0); r = smp(1); }
            an[anPos++] = (l + r) * 0.5f; anLL += l * l; anRR += r * r; anLR += l * r; anPk = std::max(anPk, (double)std::max(std::fabs(l), std::fabs(r)));
            if (anPos >= FFTN) { analyseBlock(); anPos = 0; }
        }
    }

    void process(const uint8_t *in, int frames, bool isFloat, int16_t *out) {
        float P[NPARAM];
        for (int i = 0; i < NPARAM; i++) P[i] = gParam[i].load(std::memory_order_relaxed);
        const bool neutral = P[22] > 0.5f, limOn = P[21] > 0.5f;
        const bool analysing = gAnalyse.load(std::memory_order_relaxed) != 0;
        const int16_t *i16 = reinterpret_cast<const int16_t *>(in);
        const float *f32 = reinterpret_cast<const float *>(in);

        if (neutral) gHrDb.store(0.f);
        if (neutral && inCh == 2 && !isFloat) {
            std::memcpy(out, in, (size_t)frames * 4);   // untouched
            { int pk = 0; for (int f = 0; f < frames * 2; f++) pk = std::max(pk, std::abs((int)i16[f]));
              float pf = pk / 32768.f; if (pf > gPkPre.load(std::memory_order_relaxed)) gPkPre.store(pf, std::memory_order_relaxed); }
            if (analysing) {
                for (int f = 0; f < frames; f++) {
                    const float l = i16[2 * f] * (1.f / 32768.f), r = i16[2 * f + 1] * (1.f / 32768.f);
                    an[anPos++] = (l + r) * 0.5f; anLL += l * l; anRR += r * r; anLR += l * r; anPk = std::max(anPk, (double)std::max(std::fabs(l), std::fabs(r)));
                    if (anPos >= FFTN) { analyseBlock(); anPos = 0; }
                }
            }
            return;
        }
        if (fresh) { std::memcpy(S, P, sizeof(S)); P55 = P[55]; design(); fresh = false; }
        const float smoothK = (float)(1 - std::exp(-64.0 / (0.025 * sr)));
        float Lb[64], Rb[64];
        for (int f0 = 0; f0 < frames; f0 += 64) {
            const int n = std::min(64, frames - f0);
            // read input as stereo float
            for (int j = 0; j < n; j++) {
                const int fi = f0 + j;
                auto smp = [&](int c) -> float { int idx = fi * inCh + c; return isFloat ? f32[idx] : i16[idx] * (1.f / 32768.f); };
                float l, r;
                if (inCh == 1) { l = r = smp(0); }
                else if (inCh == 2) { l = smp(0); r = smp(1); }
                else if (inCh >= 6) {
                    float c = smp(2) * 0.7071f;
                    l = (smp(0) + c + smp(4) * 0.7071f) * 0.6f; r = (smp(1) + c + smp(5) * 0.7071f) * 0.6f;
                } else { float c = smp(2) * 0.7071f; l = (smp(0) + c) * 0.75f; r = (smp(1) + c) * 0.75f; }
                Lb[j] = l; Rb[j] = r;
                if (analysing) { an[anPos++] = (l + r) * 0.5f; anLL += l * l; anRR += r * r; anLR += l * r; anPk = std::max(anPk, (double)std::max(std::fabs(l), std::fabs(r))); if (anPos >= FFTN) { analyseBlock(); anPos = 0; } }
            }
            if (!neutral) {
                bool changed = false;
                if (S[33] != P[33]) { S[33] = P[33]; changed = true; }
                if (P55 != P[55]) { P55 = P[55]; if (P55 < 0.5f) hrTarget = 1; }
                for (int i = 0; i < NPARAM; i++) {
                    if (i == 21 || i == 22 || i == 33 || i == 55) continue;
                    if ((i >= 59 && i <= 62) || i >= 70) { S[i] = P[i]; continue; }   // on/off switches, bass shape settings
                    S[i] += (P[i] - S[i]) * smoothK;
                    if (std::fabs(S[i] - P[i]) < 1e-3f) S[i] = P[i];
                    if (std::fabs(S[i] - C[i]) > 1e-3f) changed = true;
                }
                if (changed) design();
                processBlock(Lb, Rb, n, limOn);
            }
            for (int j = 0; j < n; j++) {
                out[2 * (f0 + j)] = (int16_t)std::lrint(clampf(Lb[j], -1.f, 1.f) * 32767.f);
                out[2 * (f0 + j) + 1] = (int16_t)std::lrint(clampf(Rb[j], -1.f, 1.f) * 32767.f);
            }
        }
    }

    // band-pass (constant 0 dB peak gain) at 90 Hz, Q 1, used by the classic bass boost
    void cbBpDesign() {
        double w = 2 * M_PI * 90 / sr, cs = std::cos(w), al = std::sin(w) / (2 * 1.4);
        cbBp.norm(al, 0, -al, 1 + al, -2 * cs, 1 - al);
        cbG = std::pow(10.0, 15.0 * S[64] / 100.0 / 20.0) - 1;   // strength 100 % = +15 dB, like Android's 1000
    }
    void hfFft() {
        int n = HFN;
        for (int i = 1, j = 0; i < n; i++) {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { std::swap(hfRe[i], hfRe[j]); std::swap(hfIm[i], hfIm[j]); }
        }
        for (int len = 2; len <= n; len <<= 1) {
            double ang = -2 * M_PI / len;
            float wr = (float)std::cos(ang), wi = (float)std::sin(ang);
            for (int i = 0; i < n; i += len) {
                float cr = 1, ci = 0;
                for (int j = 0; j < len / 2; j++) {
                    int a = i + j, b = i + j + len / 2;
                    float xr = hfRe[b] * cr - hfIm[b] * ci, xi = hfRe[b] * ci + hfIm[b] * cr;
                    hfRe[b] = hfRe[a] - xr; hfIm[b] = hfIm[a] - xi; hfRe[a] += xr; hfIm[a] += xi;
                    float t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
                }
            }
        }
    }
    void hfDesign(double fc) {
        hfFc = fc;
        hfSrcHp1.highpass(sr, fc * 0.5, -3.01); hfSrcHp2 = hfSrcHp1;
        hfSrcLp1.lowpass(sr, fc * 0.97, -3.01); hfSrcLp2 = hfSrcLp1;
        hfGenHp1.highpass(sr, fc, -3.01); hfGenHp2 = hfGenHp1;
        hfGenLp.lowpass(sr, std::min(fc * 1.9, sr * 0.45), -3.01);
        for (int c = 0; c < 2; c++) hfK[c] = 0;
    }
    void hfDetect(const float *Lb, const float *Rb, int n) {
        for (int j = 0; j < n; j++) {
            hfBuf[hfPos++] = 0.5f * (Lb[j] + Rb[j]);
            if (hfPos < HFN) continue;
            hfPos = 0;
            double r = 0;
            for (int i = 0; i < HFN; i++) r += (double)hfBuf[i] * hfBuf[i];
            if (std::sqrt(r / HFN) < 2e-3) continue;          // too quiet to judge
            for (int i = 0; i < HFN; i++) { hfRe[i] = hfBuf[i] * hfWin[i]; hfIm[i] = 0; }
            hfFft();
            for (int k = 0; k < HFN / 2; k++) hfAvg[k] = 0.85 * hfAvg[k] + 0.15 * ((double)hfRe[k] * hfRe[k] + (double)hfIm[k] * hfIm[k]);
            if (++hfBlocks < 8 || (hfBlocks % 4) != 0) continue;
            const double hz = sr / HFN;
            int k4 = (int)(4000 / hz), k8 = (int)(8000 / hz), top = std::min(HFN / 2 - 2, (int)(std::min(20000.0, sr * 0.47) / hz));
            double ref = 0; for (int k = k4; k < k8; k++) ref += hfAvg[k]; ref /= std::max(1, k8 - k4);
            if (ref <= 0) continue;
            int kc = 0;
            for (int k = top; k > k8; k--) {                   // highest point that still carries sound
                if (hfAvg[k] > ref * 1e-5 && hfAvg[k - 1] > ref * 1e-5 && hfAvg[k - 2] > ref * 1e-5) { kc = k; break; }
            }
            double fc = kc * hz;
            double want = (kc == 0) ? 8500 : (fc >= 18500 || fc >= sr * 0.44) ? 0 : std::max(7000.0, fc);
            if (want == 0) { hfFc = 0; continue; }             // full range: nothing to rebuild
            if (hfFc == 0 || std::fabs(want - hfFc) > 600) hfDesign(want);
        }
    }

    void processBlock(float *Lb, float *Rb, int n, bool limOn) {
        // wow & flutter fix comes first: it steadies the speed before anything else listens to the sound
        if (S[67] > 0.01f) { if (!wowOn) { wow.reset(); wowOn = true; } wow.process(Lb, Rb, n, S[67] / 100.f); }
        else wowOn = false;
        // de-swirl next, before MP3 enhance rebuilds the top treble on the calmer sound
        if (S[68] > 0.01f) { if (!dswOn) { dsw.reset(); dswOn = true; } dsw.process(Lb, Rb, n, S[68] / 100.f); }
        else dswOn = false;
        float *ch[2] = {Lb, Rb};
        double pkIn = 0;
        for (int j = 0; j < n; j++) pkIn = std::max(pkIn, (double)std::max(std::fabs(Lb[j]), std::fabs(Rb[j])));
        {   // where the preamp x headroom gain goes in this block: ~0.3 s glide to the new value
            const double want = (std::fabs(S[32]) > 0.01f ? dbToGain(S[32]) : 1.0) * (P55 > 0.5f ? hrTarget : 1.0);
            preLast = preNext; preNext = preLast + (want - preLast) * (1 - std::exp(-(double)n / (0.3 * sr)));
        }
        const double gainIn = preNext;
        // tone filters
        for (int c = 0; c < 2; c++) {
            float *x = ch[c];
            // preamp x auto headroom, glided across the block (a change is never a step / click)
            const float g0 = (float)preLast, g1 = (float)preNext, gd = (g1 - g0) / (float)std::max(1, n);
            const bool pre = std::fabs(g0 - 1.f) > 1e-5f || std::fabs(g1 - 1.f) > 1e-5f;
            for (int j = 0; j < n; j++) {
                float v = pre ? x[j] * (g0 + gd * (float)(j + 1)) : x[j];
                v = rumble.run(v, c);
                v = hum.run(v, c); if (bassCutOn) { for (auto &q : bassR) v = q.run(v, c); } else v = bass.run(v, c);
                if (eqN == 0) { for (auto &b : bands) v = b.run(v, c); }
                else { for (int b = 0; b < eqN; b++) v = eqx[b].run(v, c); }
                v = clarity.run(v, c); v = hiss.run(v, c);
                if (loudOn) v = loudHi.run(loudLo.run(v, c), c);
                x[j] = v;
            }
        }
        // click & pop repair
        const float click = S[12];
        if (P12on(click)) {
            const float k = 14 - 0.09f * click;
            const float a = (float)std::exp(-1.0 / (0.01 * sr));
            const int64_t D = 128, w0 = dcW;
            for (int c = 0; c < 2; c++) {
                DC &d = dc[c];
                int64_t w = w0;
                float *x = ch[c];
                for (int j = 0; j < n; j++) {
                    float v = x[j];
                    d.buf[mi(w)] = v; d.bad[mi(w)] = 0;
                    float e = std::fabs(v - 2 * d.x1 + d.x2), T = k * d.m + 1e-4f;
                    if (e > T) { d.bad[mi(w - 2)] = 1; d.bad[mi(w - 1)] = 1; d.bad[mi(w)] = 1; d.hold = 6; }
                    else if (d.hold > 0) { d.bad[mi(w)] = 1; d.hold--; }
                    d.m = a * d.m + (1 - a) * std::min(e, T);
                    d.x2 = d.x1; d.x1 = v;
                    size_t r = mi(w - D);
                    if (d.bad[r]) declickRepair(d, w - D, w);
                    x[j] = d.buf[r];
                    w++;
                }
            }
            dcW = w0 + n;
        }
        // tape NR (single-ended, DNR-style): the treble above ~3.5 kHz is turned down only while it is
        // close to the hiss level learned from the quietest moments; louder treble passes untouched.
        if (S[23] > 0.01f) {
            const double a = S[23] / 100.0;
            const double gmin = dbToGain(-20.0 * a), margin = dbToGain(6.0 + 6.0 * a), ratio = 1.0 + a;
            for (int j = 0; j < n; j++) {
                float hl = nrHp2.run(nrHp.run(Lb[j], 0), 0), hr = nrHp2.run(nrHp.run(Rb[j], 1), 1);
                float ll = nrLp2.run(nrLp.run(Lb[j], 0), 0), lr = nrLp2.run(nrLp.run(Rb[j], 1), 1);
                double e = std::max(std::fabs(hl), std::fabs(hr));
                nrEnv += (e - nrEnv) * (e > nrEnv ? nrAtt : nrRel);
                nrBlk += nrEnv;
                if (++nrN >= 64) {   // learn the hiss floor: follows the quietest level, creeps up slowly
                    double m = nrBlk / nrN; nrBlk = 0; nrN = 0;
                    if (m < nrFloor) nrFloor = nrFloor * 0.8 + m * 0.2; else nrFloor *= nrRise;
                    nrFloor = std::min(0.05, std::max(3e-5, nrFloor));
                }
                double r = nrEnv / (nrFloor * margin);
                double tg = r >= 1 ? 1.0 : std::max(gmin, std::pow(r, ratio));
                nrG += (tg - nrG) * (tg > nrG ? nrOpen : nrClose);
                Lb[j] = ll + (float)nrG * hl; Rb[j] = lr + (float)nrG * hr;
            }
        }
        // B-decode (Dolby-B-style playback): quiet treble is cut by up to 10 dB, loud treble is not cut
        if (S[24] > 0.01f) {
            const double maxCut = 10.0 * S[24] / 100.0;
            for (int j = 0; j < n; j++) {
                float hl = bdHp2.run(bdHp.run(Lb[j], 0), 0), hr = bdHp2.run(bdHp.run(Rb[j], 1), 1);
                float ll = bdLp2.run(bdLp.run(Lb[j], 0), 0), lr = bdLp2.run(bdLp.run(Rb[j], 1), 1);
                double e = std::max(std::fabs(hl), std::fabs(hr));
                bdEnv += (e - bdEnv) * (e > bdEnv ? bdAtt : bdRel);
                double ld = 20.0 * std::log10(bdEnv + 1e-9);
                double cut = maxCut * clampf((float)((-15.0 - ld) / 30.0), 0.f, 1.f);
                bdG += (dbToGain(-cut) - bdG) * bdSm;
                Lb[j] = ll + (float)bdG * hl; Rb[j] = lr + (float)bdG * hr;
            }
        }
        // tube amplifier (2x oversampled shaping)
        if (S[15] > 0.01f) {
            for (int c = 0; c < 2; c++) {
                float *x = ch[c];
                for (int j = 0; j < n; j++) {
                    float v = x[j], mid = 0.5f * (v + tPrev[c]);
                    tPrev[c] = v;
                    float y = 0.5f * (tubeShape(mid) + tubeShape(v));
                    y = tDc.run(y, c); y = tLo.run(y, c); y = tHi.run(y, c);
                    x[j] = (float)(y * tGain);
                }
            }
        }
        // bass enhancer
        const bool spk = S[59] > 0.5f;
        if (S[19] > 0.01f) {
            const float g = S[19] / 100.f * 0.19f;
            for (int c = 0; c < 2; c++) {
                float *x = ch[c];
                for (int j = 0; j < n; j++) {
                    // a clean octave overtone of the bass (level-matched), instead of distortion
                    float lo = bxLp2.run(bxLp.run(x[j], c), c);
                    double a = std::fabs(lo); bxEnv[c] += (a - bxEnv[c]) * (a > bxEnv[c] ? bxEA : bxER);
                    double e = std::max(bxEnv[c], 1e-5), xn = std::max(-1.0, std::min(1.0, lo / e));
                    float h = (float)(e * (2 * xn * xn - 1)); h = bxHp.run(h, c); h = bxTop.run(h, c);
                    x[j] += h * g;
                }
            }
        }
        // bass shape settings (centre frequency, overtones, width) of True bass and Mach3 bass
        auto qOf = [](float w, double narrow, double mid, double wide) { int k = (int)std::lround(w); return k == 1 ? narrow : k == 3 ? wide : mid; };
        const double tbF = S[70] >= 35 ? std::min(160.0, (double)S[70]) : 80.0, tbH = S[71] >= 1 ? (S[71] - 1) / 100.0 : 1.0, tbQ = qOf(S[72], 1.5, 0.8, 0.45);
        const double m3F = S[73] >= 35 ? std::min(160.0, (double)S[73]) : 60.0, m3H = S[74] >= 1 ? (S[74] - 1) / 100.0 : 0.0, m3Q = qOf(S[75], 1.2, 0.6, 0.35);
        // Mach3 bass: the band below 120 Hz (Linkwitz-Riley split, so the rest is untouched) is lifted up to
        // +12 dB (BBE's chip: 15 dB), sub-sonic rumble removed, and gently compressed so the bass stays deep and tight, never boomy.
        if (S[28] > 0.01f) {
            // BBE Mach 3 Bass: the chosen bass frequency ("Freq Set" 60 Hz) is accentuated over a wide "Response"
            // (about 1.5 octaves) by up to +12 dB, as a smooth minimum-phase boost (no crossover, no phase dips).
            // A slow protect lowers the boost only when the 30-120 Hz band would get loud, so it never overloads.
            // True bass comes first: with it on, Mach3 adds less (both full on would make the bass boomy)
            const double full = 12.0 * S[28] / 100.0 * (S[69] > 0.01f ? 1.0 - 0.5 * S[69] / 100.0 : 1.0), T = 0.22;
            double pk = 0;
            for (int j = 0; j < n; j++) {
                float bl = m3Sub.run(m3Lp2.run(m3Lp1.run(Lb[j], 0), 0), 0), br = m3Sub.run(m3Lp2.run(m3Lp1.run(Rb[j], 1), 1), 1);
                pk = std::max(pk, (double)std::max(std::fabs(bl), std::fabs(br)));
            }
            double e = pk * dbToGain(full);
            m3Env += (e - m3Env) * (e > m3Env ? 1 - std::pow(1 - m3A, n) : 1 - std::pow(1 - m3R, n));
            double tg = m3Env > T ? std::pow(T / m3Env, 0.5) : 1.0;          // 2:1 above the threshold
            double gdb = std::max(0.0, full + 20 * std::log10(std::max(tg, 1e-3)));
            if (m3G >= 0) gdb = std::max(m3G - 0.3, std::min(m3G + 0.3, gdb));   // smooth: no coefficient jumps
            const double shape = m3F * 10 + m3Q;
            if (std::fabs(gdb - m3G) > 0.02 || std::fabs(shape - m3Shape) > 1e-6) { m3G = gdb; m3Shape = shape; m3Pk.peaking(sr, m3F, m3Q, gdb); }
            if (m3H > 0.001 && std::fabs(m3F - m3hDesigned) > 0.5) {
                m3hLp.lowpass(sr, m3F, -3.01); m3hLp2 = m3hLp; m3hHp.highpass(sr, m3F * 0.875, -3.01); m3hHp2 = m3hHp; m3hTop.lowpass(sr, m3F * 3, -3.01); m3hTop2 = m3hTop; m3hDesigned = m3F;
            }
            const float hg = (float)(3.0 * (S[28] / 100.0) * m3H);
            for (int j = 0; j < n; j++) {
                float h = 0;
                if (hg > 0) {   // overtones of the bass note, made the same way as True bass
                    float lo = m3hLp2.run(m3hLp.run(0.5f * (Lb[j] + Rb[j]), 0), 0);
                    double a = std::fabs(lo); m3hEnv += (a - m3hEnv) * (a > m3hEnv ? tbEA : tbER);
                    double e = std::max(m3hEnv, 1e-5), v = lo / e * 4.4668;
                    double c = v <= 0.6 ? v : 0.6 + 0.4 * std::tanh((v - 0.6) / 0.4);
                    double r = (c - v) / 4.4668 * e;
                    m3hDc += (r - m3hDc) * tbDcA;
                    h = hg * m3hTop2.run(m3hTop.run(m3hHp2.run(m3hHp.run((float)(r - m3hDc), 0), 0), 0), 0);
                }
                Lb[j] = m3Pk.run(Lb[j], 0) + h; Rb[j] = m3Pk.run(Rb[j], 1) + h;
            }
        }
        // MP3 enhance: finds where a low-bit-rate encoder cut the treble off (about 11 kHz at 64 kbps,
        // 16 kHz at 128 kbps) and rebuilds the missing octave from the band just below it.
        // Full-range recordings are detected and left alone.
        if (S[27] > 0.01f) {
            hfDetect(Lb, Rb, n);
            if (hfFc > 0) {
                const double amt = S[27] / 100.0 * 0.55;
                for (int c = 0; c < 2; c++) {
                    float *x = ch[c];
                    for (int j = 0; j < n; j++) {
                        float sb = hfSrcLp2.run(hfSrcLp1.run(hfSrcHp2.run(hfSrcHp1.run(x[j], c), c), c), c);
                        float g = std::fabs(sb);                                   // one octave up
                        float h = hfGenLp.run(hfGenHp2.run(hfGenHp1.run(g, c), c), c);
                        hfEnvS[c] += (std::fabs(sb) - hfEnvS[c]) * hfEa;
                        hfEnvG[c] += (std::fabs(h) - hfEnvG[c]) * hfEa;
                        double tk = hfEnvG[c] > 1e-7 ? std::min(6.0, amt * hfEnvS[c] / hfEnvG[c]) : 0.0;
                        hfK[c] += (tk - hfK[c]) * hfKs;
                        x[j] += (float)(hfK[c] * h);
                    }
                }
            }
        } else if (hfFc != 0) { hfFc = 0; hfBlocks = 0; std::fill(hfAvg.begin(), hfAvg.end(), 0.0); }
        // clarity HD (BBE-style, reworked): a smooth treble shelf from ~5 kHz, +4 dB at full and up to +2 dB
        // more on note attacks; a slight bass contour. Mid frequencies are not touched; no band splitting.
        if (S[25] > 0.01f) {
            const double a = S[25] / 100.0, base = a * 4.0, extra = a * 2.0;
            for (int j0 = 0; j0 < n; j0 += 16) {
                const int m = std::min(16, n - j0);
                for (int j = j0; j < j0 + m; j++) {
                    double e = std::max(std::fabs(bbDet.run(Lb[j], 0)), std::fabs(bbDet.run(Rb[j], 1)));
                    bbEnv += (e - bbEnv) * (e > bbEnv ? bbA : bbR);
                    bbSlow += (e - bbSlow) * (e > bbSlow ? bbSa : bbSr);
                }
                double tr = std::min(1.0, std::max(0.0, bbEnv / (bbSlow + 1e-6) - 1.0));
                bbG += ((base + extra * tr) - bbG) * (1 - std::pow(1 - bbGs, m));
                if (std::fabs(bbG - bbDesigned) > 0.02) { bbShelf.highshelf(sr, 5000, bbG); bbDesigned = bbG; }
                for (int j = j0; j < j0 + m; j++) {
                    Lb[j] = bbShelf.run(bbLow.run(Lb[j], 0), 0);
                    Rb[j] = bbShelf.run(bbLow.run(Rb[j], 1), 1);
                }
            }
        }
        // exciter (classic aural exciter): overtones one octave above the 2.5-7 kHz presence band are made
        // in proportion to the music (no squashing of the original notes) and mixed in quietly above 5 kHz
        if (S[31] > 0.01f) {
            const float mix = S[31] / 100.f * 0.25f;
            for (int c = 0; c < 2; c++) {
                float *x = ch[c];
                for (int j = 0; j < n; j++) {
                    float b = exLp.run(exHp2.run(exHp.run(x[j], c), c), c);
                    float h = exOut2.run(exOut.run(std::fabs(b), c), c);            // overtones only
                    x[j] += h * mix;
                }
            }
        }
        // de-esser: when the band above 5 kHz dominates (s, sh), it is turned down by up to 8 dB for that moment
        if (S[60] > 0.5f) {
            for (int j = 0; j < n; j++) {
                float hl = dsHp.run(Lb[j], 0), hr = dsHp.run(Rb[j], 1);
                double eh = std::max(std::fabs(hl), std::fabs(hr)), ea = std::max(std::fabs(Lb[j]), std::fabs(Rb[j]));
                dsHi += (eh - dsHi) * dsEnvK; dsAll += (ea - dsAll) * dsEnvK;
                double over = dsHi / (0.45 * dsAll + 1e-4), tg = over > 1 ? std::max(0.4, 1 / over) : 1.0;
                dsG += (tg - dsG) * (tg < dsG ? dsAtt : dsRel);
                Lb[j] -= (float)(1 - dsG) * hl; Rb[j] -= (float)(1 - dsG) * hr;
            }
        }
        // mono -> gentle stereo: only while both channels are the same; a delayed mid band is added to one side and
        // taken from the other, so the sum (mono) is unchanged and bass stays in the centre
        if (S[61] > 0.5f) {
            for (int j = 0; j < n; j++) {
                float l = Lb[j], r = Rb[j], m = (l + r) * 0.5f;
                p2sLL += (l * l - p2sLL) * p2sK; p2sRR += (r * r - p2sRR) * p2sK; p2sLR += (l * r - p2sLR) * p2sK;
                if (++p2sN >= 64) { p2sN = 0; double c = p2sLR / (std::sqrt(p2sLL * p2sRR) + 1e-12), t = std::max(0.0, std::min(1.0, (c - 0.90) / 0.08)); p2sAmt += (t - p2sAmt) * 0.02; }
                float d = p2sD.tap((int)(0.012 * sr)); p2sD.push(p2sLp.run(p2sHp.run(m, 0), 0));
                float sd = d * 0.4f * (float)p2sAmt;
                Lb[j] = l + sd; Rb[j] = r - sd;
            }
        }
        // Tone (Warm / Detailed): gentle shelves, used on their own when the tube stage is off
        if (S[15] <= 0.01f && std::fabs(S[16] - 50) > 0.01f) {
            for (int j = 0; j < n; j++) { Lb[j] = tHi.run(tLo.run(Lb[j], 0), 0); Rb[j] = tHi.run(tLo.run(Rb[j], 1), 1); }
        }
        // dialogue enhancer and stereo width (mid/side)
        if (S[17] > 0.01f || std::fabs(S[18] - 100) > 0.01f) {
            const float t = S[17] / 100.f, sg = (S[18] / 100.f) * (1 - t * 0.35f);
            for (int j = 0; j < n; j++) {
                float m = 0.5f * (Lb[j] + Rb[j]), s = 0.5f * (Lb[j] - Rb[j]);
                m = ms0.run(m, 0); m = ms1.run(m, 0); m = ms2.run(m, 0);
                s *= sg;
                Lb[j] = m + s; Rb[j] = m - s;
            }
        }
        // wide 3D (ViVA-style): wider stereo above the bass, a little space (also spreads mono tapes), bass lift
        if (S[26] > 0.01f) {
            const float w = S[26] / 100.f, trim = (float)dbToGain(-1.0 * w);
            for (int j = 0; j < n; j++) {
                float m = 0.5f * (Lb[j] + Rb[j]), sd = 0.5f * (Lb[j] - Rb[j]);
                wDel.push(m);
                float amb = wAmbLp.run(wAmbHp.run(wDel.tap(wAmbD), 0), 0);
                float sw = sd + wHpS.run(sd, 0) * 1.6f * w + amb * 0.35f * w;
                float mb = wBass.run(m, 0);
                Lb[j] = (mb + sw) * trim; Rb[j] = (mb - sw) * trim;
            }
        }
        // headphone crossfeed: like listening to speakers - each ear also hears the other side's bass and
        // mids a fraction of a millisecond later; centred (mono) sound stays as it was
        if (S[30] > 0.01f) {
            const float g = S[30] / 100.f * 0.45f;
            for (int j = 0; j < n; j++) {
                float ll = xfLp.run(Lb[j], 0), lr = xfLp.run(Rb[j], 1);
                xfD[0].push(ll); xfD[1].push(lr);
                float l = Lb[j] - g * ll + g * xfD[1].tap(xfDelay);
                float r = Rb[j] - g * lr + g * xfD[0].tap(xfDelay);
                Lb[j] = l; Rb[j] = r;
            }
        }
        // virtualizer: speakers at the front, delayed sides behind, a small room
        if (S[10] > 0.01f) {
            const float w = S[10] / 100.f, dry = 1 - w, wet = w * 0.7f;
            for (int j = 0; j < n; j++) {
                float l = Lb[j], r = Rb[j];
                vxL.push(l); vxR.push(r);
                float fl = l + 0.6f * vxShadow.run(vxR.tap(itd), 0);
                float fr = r + 0.6f * vxShadow.run(vxL.tap(itd), 1);
                float side = 0.5f * (l - r);
                vxSide.push(side);
                float rs = vxRear.run(vxSide.tap(sideD), 0) * 0.7f * 0.46f;
                float send = (l + r) * 0.5f * 0.25f * 0.6f, ol = 0, orr = 0;
                for (int i = 0; i < 4; i++) { ol += cbL[i].run(send, 0.78f, 0.3f); orr += cbR[i].run(send, 0.78f, 0.3f); }
                for (int i = 0; i < 2; i++) { ol = apL[i].run(ol); orr = apR[i].run(orr); }
                float wl = fl * 1.05f + rs * 1.5f, wr = fr * 1.05f - rs * 1.5f;
                // centre (voice) stays exactly as it was; only the side sound is moved around you, plus a light room
                float m0 = 0.5f * (l + r), sOut = side * dry + 0.5f * (wl - wr) * wet;
                float room = vxRoomHp.run(0.5f * (ol + orr), 0) * 0.55f * wet;
                Lb[j] = m0 + sOut + room + 0.25f * (ol - orr) * wet; Rb[j] = m0 - sOut + room - 0.25f * (ol - orr) * wet;
            }
        }
        // Mega bass
        if (S[66] > 0.01f) {
            if (std::fabs(S[66] - mbDesigned) > 0.02f) { mbPk.peaking(sr, 60, 0.8, 9.0 * S[66]); mbHp.highpass(sr, 25, -3.01); mbDesigned = S[66]; }
            for (int j = 0; j < n; j++) { Lb[j] = mbPk.run(mbHp.run(Lb[j], 0), 0); Rb[j] = mbPk.run(mbHp.run(Rb[j], 1), 1); }
        }
        // ViVA 3D
        if (S[65] > 0.01f) {
            const float k = S[65] / 100.f, lift = 1.6f * k, xt = 0.5f * k, comp = (float)dbToGain(-1.5 * k);
            for (int j = 0; j < n; j++) {
                float m = 0.5f * (Lb[j] + Rb[j]), sd = 0.5f * (Lb[j] - Rb[j]);
                sd += vvLp.run(vvHp.run(sd, 0), 0) * lift;
                vvD.push(sd);
                sd += xt * vvXlp.run(vvD.tap(vvT), 0);
                Lb[j] = m + sd * comp; Rb[j] = m - sd * comp;
            }
        }
        // True bass
        if (S[69] > 0.01f) {
            // the upper half of the slider rises gently, so 60-100 % stays musical
            const float k = S[69] / 100.f, amt = (float)((1 - std::exp(-2.0 * k)) / (1 - std::exp(-2.0)));
            // As DTS TruBass HD (US 9,712,916), speaker size 80 Hz:
            //  - equaliser path: a band boost centred on the speaker size (up to +6 dB)
            //  - harmonics path: the bass below the speaker size is driven 13 dB above its own peak level and only
            //    its positive peaks are rounded off (even + odd overtones, as TruBass), the overtones are lifted by
            //    an inverted equal-loudness curve and kept below 3x the speaker size, then mixed in
            const double key = S[69] + tbF * 1000 + tbQ * 1e7;
            if (std::fabs(key - tbDesigned) > 0.5) {
                tbLift.peaking(sr, tbF, tbQ, 6.0 * amt);
                if (std::fabs(tbF - tbFDesigned) > 0.5) {   // bass taken up to the centre, overtones up to 3x the centre
                    tbLp.lowpass(sr, tbF, -3.01); tbLp2 = tbLp; tbHHp.highpass(sr, tbF * 0.875, -3.01); tbHHp2 = tbHHp; tbHLp.lowpass(sr, tbF * 3, -3.01); tbHLp2 = tbHLp;
                    tbHp.highpass(sr, std::min(30.0, tbF * 0.5), -3.01); tbHp2 = tbHp; tbFDesigned = tbF;
                }
                tbDesigned = key;
            }
            const double G = 4.4668;   // +13 dB over the measured headroom
            const float g = (float)(4.4 * amt * tbH);   // overtones slider (100 % = octave overtone about 10 dB under the bass note, as TruBass)
            for (int j = 0; j < n; j++) {
                float lo = tbLp2.run(tbLp.run(tbHp2.run(tbHp.run(0.5f * (Lb[j] + Rb[j]), 0), 0), 0), 0);
                double a = std::fabs(lo); tbEnv += (a - tbEnv) * (a > tbEnv ? tbEA : tbER);
                double e = std::max(tbEnv, 1e-5), v = lo / e * G;
                // positive peaks rounded (smooth knee from 0.6 to 1), negative half left as it is
                double c = v <= 0.6 ? v : 0.6 + 0.4 * std::tanh((v - 0.6) / 0.4);
                double r = (c - v) / G * e;                 // only what the rounding added: the overtones
                tbDc += (r - tbDc) * tbDcA;
                float h = tbHLp2.run(tbHLp.run(tbHHp2.run(tbHHp.run((float)(r - tbDc), 0), 0), 0), 0);
                Lb[j] = tbLift.run(Lb[j], 0) + g * h; Rb[j] = tbLift.run(Rb[j], 1) + g * h;
            }
        }
        // classic bass boost (Android style)
        if (S[64] > 0.01f) {
            for (int j = 0; j < n; j++) {
                float l = cbHp.run(Lb[j], 0), r = cbHp.run(Rb[j], 1);
                float bl = cbBp.run(l, 0), br = cbBp.run(r, 1);
                double g = cbG * cbAgc;
                float ol = l + (float)(g * bl), orr = r + (float)(g * br);
                // AGC: when the boosted bass would pass 0.9 the boost is turned down quickly, then let back slowly
                double pk = std::max(std::fabs(ol), std::fabs(orr));
                if (pk > 0.9 && cbG > 0) {
                    double bpk = std::max(std::fabs(bl), std::fabs(br)) + 1e-9;
                    double want = std::max(0.0, std::min(1.0, (0.9 - std::max(std::fabs(l), std::fabs(r))) / (cbG * bpk)));
                    if (want < cbAgc) cbAgc += (want - cbAgc) * cbAgcA * 20;
                } else cbAgc += (1 - cbAgc) * cbAgcR;
                cbAgc = std::max(0.0, std::min(1.0, cbAgc));
                Lb[j] = ol; Rb[j] = orr;
            }
        }
        // classic virtualizer (Android "concert sound" style): wider stereo, a small room around the head
        if (S[63] > 0.01f) {
            const float k = S[63] / 100.f, sideG = 1.8f * k, rev = 0.32f * k, comp = (float)dbToGain(-2.5 * k);
            for (int j = 0; j < n; j++) {
                float l = Lb[j], r = Rb[j];
                float m = 0.5f * (l + r), sd = 0.5f * (l - r);
                sd += cvSideHp.run(sd, 0) * sideG;
                cvDL.push(l); cvDR.push(r);
                // early reflections: own side and the other side at different small delays, diffused and darkened
                float el = 0.55f * cvDR.tap(cvT1) + 0.40f * cvDL.tap(cvT3) - 0.30f * cvDR.tap(cvT4);
                float er = 0.55f * cvDL.tap(cvT2) + 0.40f * cvDR.tap(cvT4) - 0.30f * cvDL.tap(cvT3);
                el = cvRevLp.run(cvApL.run(el), 0); er = cvRevLp.run(cvApR.run(er), 1);
                float ol = (m + sd) + rev * el, orr = (m - sd) + rev * er;
                Lb[j] = cvTreb.run(ol, 0) * comp; Rb[j] = cvTreb.run(orr, 1) * comp;
            }
        }
        // speaker-safe bass: the deep bass a phone speaker cannot play is turned into its overtones (2x, 4x the note,
        // which the ear hears as the same bass note), then everything below ~110 Hz is removed
        if (spk) for (int c = 0; c < 2; c++) { float *x = ch[c]; for (int j = 0; j < n; j++) {
            float lo = svLp2.run(svLp1.run(x[j], c), c);
            float h = svTop.run(svHp2.run(svHp1.run(std::fabs(lo), c), c), c);
            x[j] = spHp2.run(spHp1.run(x[j], c), c) + h * 1.6f; } }
        // auto headroom: how much the settings raised the peaks (preamp and headroom itself excluded)
        if (P55 > 0.5f) {
            double pkOut = 0;
            for (int j = 0; j < n; j++) pkOut = std::max(pkOut, (double)std::max(std::fabs(Lb[j]), std::fabs(Rb[j])));
            pkOut /= gainIn;
            const double rel = std::exp(-hrRel * n);
            hrPre = std::max(pkIn, hrPre * rel); hrPost = std::max(pkOut, hrPost * rel);
            if (hrPre > 3e-4) {   // ignore silence
                // 1.5 dB of the rise is left to the limiter (it catches short peaks unheard), the rest is taken off
                double want = std::min(1.0, std::max(dbToGain(-18), 1.1885 * hrPre / (hrPost + 1e-12)));
                hrTarget += (want - hrTarget) * (1 - std::exp(-(want < hrTarget ? hrDn : hrUp) * n));
            }
        }
        // equal volume: each song's measured loudness brought to the same level (the limiter catches peaks)
        // (the gain glides over about 2.5 s when it changes, so a new value never jumps)
        {   const double tg = dbToGain(std::min(6.f, S[29]));
            if (std::fabs(tg - 1) > 1e-4 || std::fabs(evG - 1) > 1e-4)
                for (int j = 0; j < n; j++) { evG += (tg - evG) * evK; Lb[j] *= (float)evG; Rb[j] *= (float)evG; }
        }
        // volume leveler (Audio compressor): evens out loud and soft parts without pumping.
        // It decides from the sound above 150 Hz (bass drums do not push the song down), follows the
        // average loudness over 40 ms instead of single peaks, recovers in two speeds (quick after a short
        // burst, slow over 2.5 s after a long loud part) and lifts soft parts gently but never near-silence.
        if (S[20] > 0.01f) {
            // leveling: a little stronger than before 11.1 (100 = 6:1 from -24 dB) but with the calm old timing and
            // little make-up, so it does not pump or drive the limiter all the time (11.1 was too hard)
            const double k = S[20] / 100.0, T = -20.0 - 4.0 * k, R = 1 + 5.0 * k, maxUp = 12 * k, makeup = 3 * k;   // soft parts lifted less: breaths and "s" sounds stay down
            for (int j = 0; j < n; j++) {
                double sc = lvSc.run(0.5f * (Lb[j] + Rb[j]), 0);
                lvMs += (sc * sc - lvMs) * lvMsA;
                double L = 10 * std::log10(lvMs + 1e-12) + 3;                 // average level, dBFS (sine-equivalent)
                double over = L - T;
                // soft knee 8 dB around the target
                double want = over <= -4 ? 0 : over >= 4 ? over * (1 - 1 / R) : (1 - 1 / R) * (over + 4) * (over + 4) / 16;
                lvFast += (want - lvFast) * (want > lvFast ? lvFA : lvFR);
                lvSlow += (want - lvSlow) * (want > lvSlow ? lvSA : lvSR);
                double red = std::max(lvSlow, 0.35 * lvFast + 0.65 * lvSlow);   // mostly the calm slow part
                // lift for soft parts: only between -55 and -20 dB, faded in above -55 so hiss and silence stay down
                double up = 0;
                if (L < T && L > -55) { up = std::min(maxUp, (T - L) * (1 - 1 / R) * 0.85); if (L < -45) up *= (L + 55) / 10; }
                lvUp += (up - lvUp) * (up < lvUp ? lvFA : lvUA);   // lift comes slowly, goes at once when it gets loud
                double g = -red + lvUp + makeup;
                lvGain += (g - lvGain) * lvGS;
                float gl = (float)dbToGain(lvGain);
                Lb[j] *= gl; Rb[j] *= gl;
            }
        }
        gHrDb.store(P55 > 0.5f ? (float)(20 * std::log10(hrTarget + 1e-9)) : 0.f, std::memory_order_relaxed);
        { float pk = 0; for (int j = 0; j < n; j++) pk = std::max(pk, std::max(std::fabs(Lb[j]), std::fabs(Rb[j])));
          if (pk > gPkPre.load(std::memory_order_relaxed)) gPkPre.store(pk, std::memory_order_relaxed); }
        // look-ahead limiter at -1 dB; switched "off" it still guards at -0.1 dB, so sound is never clipped
        {
            const uint64_t mask = LN - 1;
            const double ceil = std::pow(10.0, (limOn ? -1.0 : -0.1) / 20);
            // release 80 ms when the limiter acts now and then, up to 600 ms when it is busy all the time
            const double relK = std::exp(-1.0 / ((0.15 + 0.6 * lAct) * sr));
            double grMin = 1; const bool tp = S[62] > 0.5f;
            for (int j = 0; j < n; j++) {
                uint64_t w = lw;
                double pk = std::max(std::fabs(Lb[j]), std::fabs(Rb[j]));
                if (tp) {   // peaks between the samples (6-point interpolation at the half-sample points)
                    for (int c = 0; c < 2; c++) { float x5 = c ? Rb[j] : Lb[j], *h = tpH[c];
                        float mid = (3 * (h[0] + x5) - 25 * (h[1] + h[4]) + 150 * (h[2] + h[3])) * (1.f / 256);
                        pk = std::max(pk, (double)std::fabs(mid) * 1.04); h[0] = h[1]; h[1] = h[2]; h[2] = h[3]; h[3] = h[4]; h[4] = x5; }
                }
                double need = pk > ceil ? ceil / pk : 1;
                lb0[w & mask] = Lb[j]; lb1[w & mask] = Rb[j]; req[w & mask] = (float)need;
                while (lt > lh && req[((uint64_t)dq[(lt - 1) & mask]) & mask] >= need) lt--;
                dq[lt & mask] = (double)w; lt++;
                while ((uint64_t)dq[lh & mask] + L < w) lh++;
                double target = req[((uint64_t)dq[lh & mask]) & mask];
                if (target < lg) { lg = target + (lg - target) * lAtt; lHold = lHoldN; }
                else if (lHold > 0) lHold--;
                else { double rt = std::min(target, lgS); lg = rt + (lg - rt) * relK; }
                // slow floor: on music that keeps hitting the ceiling (kick drums, boosted bass) the gain rests at the
                // average reduction instead of jumping back up after every beat, so the sound does not pump
                lgS += (lg - lgS) * (lg < lgS ? lsAtt : lsRel);
                lAct = lAct * lActK + (1 - lActK) * (lg < 0.995 ? 1.0 : 0.0);
                if (lg < grMin) grMin = lg;
                uint64_t ro = (w - L) & mask;
                double yl = lb0[ro] * lg, yr = lb1[ro] * lg;
                Lb[j] = (float)std::max(-ceil, std::min(ceil, yl));
                Rb[j] = (float)std::max(-ceil, std::min(ceil, yr));
                lw++;
            }
            float g0 = gGrMin.load(std::memory_order_relaxed);
            if (grMin < g0) gGrMin.store((float)grMin, std::memory_order_relaxed);
        }
    }
    static inline bool P12on(float click) { return click > 0.01f; }
};

Engine *gE = nullptr;
std::mutex gM;

struct Init {
    Init() {
        for (auto &p : gParam) p.store(0.f);
        gParam[16].store(50.f); gParam[18].store(100.f); gParam[21].store(1.f); gParam[22].store(1.f);
    }
} gInit;

}  // namespace

extern "C" {

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_configure(JNIEnv *, jclass, jint sr, jint ch) {
    std::lock_guard<std::mutex> lk(gM);
    if (!gE) gE = new Engine();
    gE->configure(sr, ch);
}

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_reset(JNIEnv *, jclass) {
    std::lock_guard<std::mutex> lk(gM);
    if (gE) gE->resetState();
}

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_setParams(JNIEnv *env, jclass, jfloatArray arr) {
    jsize n = env->GetArrayLength(arr);
    float tmp[NPARAM];
    env->GetFloatArrayRegion(arr, 0, std::min<jsize>(n, NPARAM), tmp);
    for (int i = 0; i < std::min<int>(n, NPARAM); i++) gParam[i].store(tmp[i], std::memory_order_relaxed);
}

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_process(JNIEnv *env, jclass, jobject in, jint offset, jint frames,
                                                                jboolean isFloat, jobject out) {
    auto *ip = static_cast<uint8_t *>(env->GetDirectBufferAddress(in));
    auto *op = static_cast<int16_t *>(env->GetDirectBufferAddress(out));
    if (!ip || !op || frames <= 0) return;
    static thread_local bool ftz = false;
    if (!ftz) { enableFlushToZero(); ftz = true; }
    std::lock_guard<std::mutex> lk(gM);
    if (!gE) { gE = new Engine(); gE->configure(48000, 2); }
    gE->process(ip + offset, frames, isFloat == JNI_TRUE, op);
}

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_analyse(JNIEnv *, jclass, jboolean on) {
    if (on) {
        std::lock_guard<std::mutex> lk(gM);
        if (gE) { std::lock_guard<std::mutex> r(gE->resM); std::fill(gE->res, gE->res + 52, 0.f); gE->anPos = 0; gE->anLL = gE->anRR = gE->anLR = gE->anPk = 0; }
    }
    gAnalyse.store(on ? 1 : 0);
}

JNIEXPORT jfloatArray JNICALL Java_com_mymusic_cutter_FxNative_analysisResult(JNIEnv *env, jclass) {
    float out[52] = {0};
    if (gE) { std::lock_guard<std::mutex> r(gE->resM); std::memcpy(out, gE->res, sizeof(out)); }
    jfloatArray a = env->NewFloatArray(52);
    env->SetFloatArrayRegion(a, 0, 52, out);
    return a;
}

struct FileAna { Engine e; std::vector<float> blk; };

JNIEXPORT jlong JNICALL Java_com_mymusic_cutter_FxNative_fileAnaBegin(JNIEnv *, jclass, jint sr, jint ch) {
    auto *a = new FileAna();
    a->e.configure(sr, std::max(1, (int)ch));
    a->e.blkLog = &a->blk;
    std::fill(a->e.res, a->e.res + 52, 0.f);
    return (jlong)(intptr_t)a;
}

JNIEXPORT void JNICALL Java_com_mymusic_cutter_FxNative_fileAnaFeed(JNIEnv *env, jclass, jlong h, jobject in, jint offset, jint frames, jboolean isFloat) {
    auto *a = (FileAna *)(intptr_t)h;
    auto *ip = static_cast<uint8_t *>(env->GetDirectBufferAddress(in));
    if (!a || !ip || frames <= 0) return;
    a->e.anaFeed(ip + offset, frames, isFloat == JNI_TRUE);
}

/** 52 values as analysisResult, then: 52 pauses (share of blocks far below the typical level),
 *  53 level jumps (share of neighbouring blocks differing by more than 6 dB: syllables), 54 seconds measured. */
JNIEXPORT jfloatArray JNICALL Java_com_mymusic_cutter_FxNative_fileAnaEnd(JNIEnv *env, jclass, jlong h) {
    auto *a = (FileAna *)(intptr_t)h;
    float out[56] = {0};
    if (a) {
        std::memcpy(out, a->e.res, 52 * sizeof(float));
        auto &b = a->blk;
        if (b.size() > 20) {
            std::vector<float> loud;
            for (float x : b) if (x > 2e-4f) loud.push_back(x);
            if (loud.size() > 10) {
                std::vector<float> srt = loud; std::nth_element(srt.begin(), srt.begin() + srt.size() / 2, srt.end());
                float med = srt[srt.size() / 2];
                int pauses = 0, jumps = 0;
                for (size_t i = 0; i < b.size(); i++) {
                    if (b[i] < med * 0.18f) pauses++;
                    if (i > 0) { float x = std::max(b[i], 1e-5f), y = std::max(b[i - 1], 1e-5f); if (std::fabs(20 * std::log10(x / y)) > 6) jumps++; }
                }
                out[52] = (float)pauses / b.size();
                out[53] = (float)jumps / (b.size() - 1);
            }
        }
        out[54] = (float)(b.size() * (double)FFTN / a->e.sr);
        delete a;
    }
    jfloatArray r = env->NewFloatArray(56);
    env->SetFloatArrayRegion(r, 0, 56, out);
    return r;
}

JNIEXPORT jfloatArray JNICALL Java_com_mymusic_cutter_FxNative_meter(JNIEnv *env, jclass) {
    float out[3] = {(float)(20 * std::log10(gGrMin.exchange(1.f) + 1e-9)), gHrDb.load(), (float)(20 * std::log10(gPkPre.exchange(0.f) + 1e-9))};
    jfloatArray a = env->NewFloatArray(3);
    env->SetFloatArrayRegion(a, 0, 3, out);
    return a;
}

}  // extern "C"
