#include "VocoderEngine.h"
#include <cstdio>

/* 离线渲染小工具：不进插件，只用来证明 DSP 真的在工作。
     A 全 0 dB       → 输出有能量
     B 全 −60 dB     → 几乎静音
     C 调制静音       → 几乎静音（没有包络可套）
     D 低 10 带 −60   → 低频能量掉下去
     E Tilt +6       → 低频相对变强，高频变弱
     F LFO 4 Hz      → 输出能量随时间起伏
     G Attack/Release → 慢时值让能量曲线更平滑
     H Freeze        → 调制停止后输出仍在（包络被冻住） */

static float rmsOf (const juce::AudioBuffer<float>& b, int start = 0, int len = -1)
{
    if (len < 0) len = b.getNumSamples() - start;
    double sum = 0.0;
    for (int i = 0; i < len; ++i)
    {
        const double v = b.getSample (0, start + i);
        sum += v * v;
    }
    return (float) std::sqrt (sum / juce::jmax (1, len));
}

/* 单频点的能量（Goertzel），用来分辨带内谱形 —— 20 带的分辨率看不到这个。 */
static float goertzelDb (const juce::AudioBuffer<float>& b, double sr, double f, int start, int len)
{
    const double w  = 2.0 * juce::MathConstants<double>::pi * f / sr;
    const double cw = std::cos (w);
    double s1 = 0.0, s2 = 0.0;
    for (int i = 0; i < len; ++i)
    {
        const double win = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi
                                                 * (double) i / (double) juce::jmax (1, len - 1));
        const double s0 = (double) b.getSample (0, start + i) * win + 2.0 * cw * s1 - s2;
        s2 = s1; s1 = s0;
    }
    const double p = s1 * s1 + s2 * s2 - 2.0 * cw * s1 * s2;
    return (float) (10.0 * std::log10 (p / ((double) len * (double) len) + 1e-14));
}

static void bandEnergyDb (const juce::AudioBuffer<float>& b, double sr, float out[20])
{
    constexpr int order = 12;
    constexpr int N = 1 << order;
    juce::dsp::FFT fft (order);

    std::vector<float> data (2 * N, 0.0f);
    const int start = juce::jmax (0, b.getNumSamples() / 2 - N / 2);
    for (int i = 0; i < N; ++i)
    {
        const float w = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) N);
        data[(size_t) i] = b.getSample (0, start + i) * w;
    }
    fft.performRealOnlyForwardTransform (data.data());

    for (int band = 0; band < 20; ++band)
    {
        const double lo = 80.0 * std::pow (12000.0 / 80.0, band / 20.0);
        const double hi = 80.0 * std::pow (12000.0 / 80.0, (band + 1) / 20.0);
        double sum = 0.0;
        for (int k = 1; k < N / 2; ++k)
        {
            const double f = k * sr / N;
            if (f < lo || f >= hi)
                continue;
            const double re = data[(size_t) (2 * k)];
            const double im = data[(size_t) (2 * k + 1)];
            sum += re * re + im * im;
        }
        out[band] = (float) (10.0 * std::log10 (sum + 1e-12));
    }
}

struct Scene
{
    float gainDb = 0.0f;
    bool  silentMod = false;
    int   lowCutoff = -1;
    float tilt = 0.0f;
    bool  lfo = false;
    float lfoRate = 4.0f, lfoDep = 0.6f, lfoSpread = 1.0f;
    float atk = 6.0f, rel = 180.0f;
    bool  gatedMod = false;        /* 调制做 100ms 通断 */
};

static juce::AudioBuffer<float> render (const Scene& sc, double sr, float bandsOut[20])
{
    const int n = (int) (sr * 2.0);
    juce::AudioBuffer<float> buf (1, n);

    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        if (sc.silentMod)
        {
            buf.setSample (0, i, 0.0f);
            continue;
        }
        if (sc.gatedMod && std::fmod (t, 0.2) > 0.1)
        {
            buf.setSample (0, i, 0.0f);
            continue;
        }
        const double saw = 2.0 * (t * 220.0 - std::floor (t * 220.0));
        buf.setSample (0, i, (float) (0.35 * (saw - 0.5) + 0.25 * std::sin (2.0 * M_PI * 620.0 * t)));
    }

    VocoderEngine engine;
    engine.prepare (sr, 512);
    engine.setFftSize (1024);
    engine.setBandCount (20);
    engine.setMix (1.0f);
    engine.setTiltDb (sc.tilt);
    engine.setEnvelopeMs (sc.atk, sc.rel);
    engine.setLfoOn (sc.lfo);
    engine.setLfoShape (VocoderEngine::Sin);
    engine.setLfoRate (sc.lfoRate);
    engine.setLfoDepth (sc.lfoDep);
    engine.setLfoSpread (sc.lfoSpread);

    for (int b = 0; b < 20; ++b)
        engine.setBandGainDb (b, (sc.lowCutoff > 0 && b < sc.lowCutoff) ? -60.0f : sc.gainDb);

    engine.process (buf);
    bandEnergyDb (buf, sr, bandsOut);
    return buf;
}

/* 每 25ms 一段的 rms，用来观察包络起伏 */
static std::vector<float> segments (const juce::AudioBuffer<float>& b, double sr, double sec = 0.025)
{
    const int len = (int) (sr * sec);
    std::vector<float> out;
    for (int s = 0; s + len <= b.getNumSamples(); s += len)
        out.push_back (rmsOf (b, s, len));
    return out;
}

static double meanAbsDiff (const std::vector<float>& v)
{
    double sum = 0.0;
    for (size_t i = 1; i < v.size(); ++i)
        sum += std::abs ((double) v[i] - (double) v[i - 1]);
    return v.size() > 1 ? sum / (double) (v.size() - 1) : 0.0;
}


/* ---------- 载波 / 调制模块的验证架子 ---------- */

/* 按真实宿主的方式分块喂：块长 512。直接用整段 buffer 会掩盖 N/H 换手的时序问题。 */
static void processChunked (VocoderEngine& e, juce::AudioBuffer<float>& buf,
                            const juce::AudioBuffer<float>* sc, int block)
{
    const int n = buf.getNumSamples();
    const int nch = buf.getNumChannels();
    juce::AudioBuffer<float> tmp (nch, block);
    for (int pos = 0; pos < n; pos += block)
    {
        const int len = juce::jmin (block, n - pos);
        tmp.clear();
        for (int ch = 0; ch < nch; ++ch)
            tmp.copyFrom (ch, 0, buf, ch, pos, len);

        juce::AudioBuffer<float> scSub;
        const juce::AudioBuffer<float>* scUse = nullptr;
        if (sc != nullptr)
        {
            scSub.setSize (sc->getNumChannels(), len);
            for (int ch = 0; ch < sc->getNumChannels(); ++ch)
                scSub.copyFrom (ch, 0, *sc, ch, pos, juce::jmin (len, sc->getNumSamples() - pos));
            scUse = &scSub;
        }

        juce::AudioBuffer<float> sub (tmp.getArrayOfWritePointers(), nch, len);
        e.process (sub, scUse);

        for (int ch = 0; ch < nch; ++ch)
            buf.copyFrom (ch, pos, sub, ch, 0, len);
    }
}

struct Rig
{
    int   carrier = 0;          /* 0 噪声 1 外源 2 重合成 */
    int   resyn = 0;            /* 0 谱交叉 1 正弦组 */
    int   carIn = 1;            /* 0 输入 1 侧链 */
    int   modMode = 0;          /* 0 外源 1 噪声 */
    int   modSrc = 0;           /* 0 输入 1 侧链 */
    float hp = 80.0f, lp = 12000.0f, trim = 0.0f;
    int   solo = 0;
    float gainDb = 0.0f, tilt = 0.0f, atk = 6.0f, rel = 180.0f;

    float rangeLo = 80.0f, rangeHi = 12000.0f, bw = 100.0f;
    bool  vintage = false;
    float gateDb = -60.0f, outDb = 0.0f;
    float unvAmt = 0.0f, unvSpd = 0.45f, unvSens = 0.5f, unvDep = 0.0f;
    int   unvSrc = 0;           /* 清音源：0 Noise（默认）, 1 Mod */
    int   engine = 0;           /* 0 STFT 1 滤波组 */
    int   nBands = 20;
};

static juce::AudioBuffer<float> renderRig (const Rig& r, juce::AudioBuffer<float> mainIn,
                                           const juce::AudioBuffer<float>* sc, double sr,
                                           float bandsOut[20], float* detectOut = nullptr)
{
    VocoderEngine engine;
    engine.prepare (sr, 512);
    engine.setFftSize (1024);
    engine.setBandCount (r.nBands);
    engine.setEngine (r.engine);
    engine.setMix (1.0f);
    engine.setCarrierType (r.carrier);
    engine.setResynthMode (r.resyn);
    engine.setCarrierInput (r.carIn);
    engine.setModMode (r.modMode);
    engine.setModSource (r.modSrc);
    engine.setModFilter (r.hp, r.lp);
    engine.setModTrimDb (r.trim);
    engine.setSolo (r.solo);
    engine.setTiltDb (r.tilt);
    engine.setEnvelopeMs (r.atk, r.rel);
    engine.setBandRange (r.rangeLo, r.rangeHi);
    engine.setBandWidth (r.bw);
    engine.setVintage (r.vintage);
    engine.setGateDb (r.gateDb);
    engine.setOutputDb (r.outDb);
    engine.setUnvoicedAmount (r.unvAmt);
    engine.setUnvoicedSpeed (r.unvSpd);
    engine.setUnvoicedSens (r.unvSens);
    engine.setUnvoicedDepth (r.unvDep);
    engine.setUnvoicedSource (r.unvSrc);

    for (int b = 0; b < 20; ++b)
        engine.setBandGainDb (b, r.gainDb);

    engine.process (mainIn, sc);
    bandEnergyDb (mainIn, sr, bandsOut);
    if (detectOut != nullptr) *detectOut = engine.getUnvoicedDetect();
    return mainIn;
}

static juce::AudioBuffer<float> makeTone (double sr, double sec, double freq, double amp,
                                          bool gate = false)
{
    const int n = (int) (sr * sec);
    juce::AudioBuffer<float> b (1, n);
    for (int i = 0; i < n; ++i)
    {
        const double t = i / sr;
        const double saw = 2.0 * (t * freq - std::floor (t * freq));
        double v = amp * (saw - 0.5);
        if (gate && std::fmod (t, 0.2) > 0.1) v = 0.0;
        b.setSample (0, i, (float) v);
    }
    return b;
}

static double peakiness (const float b[20])
{
    double sum = 0.0, mx = -1e9;
    for (int i = 0; i < 20; ++i) { sum += b[i]; mx = juce::jmax (mx, (double) b[i]); }
    return mx - sum / 20.0;
}

/* 谐波间距：找出主要谱峰之间的间隔中位数。
   载波谐波保留 → 110 Hz；只留调制波的峰 → 220 Hz。 */
static double peakSpacing (const juce::AudioBuffer<float>& b, double sr)
{
    constexpr int order = 13;
    constexpr int N = 1 << order;
    juce::dsp::FFT fft (order);

    std::vector<float> data (2 * N, 0.0f);
    const int start = juce::jmax (0, b.getNumSamples() / 2 - N / 2);
    for (int i = 0; i < N; ++i)
    {
        const float w = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) N);
        data[(size_t) i] = b.getSample (0, start + i) * w;
    }
    fft.performRealOnlyForwardTransform (data.data());

    std::vector<double> mag ((size_t) (N / 2), 0.0);
    double mx = 0.0;
    for (int k = 1; k < N / 2; ++k)
    {
        const double re = data[(size_t) (2 * k)];
        const double im = data[(size_t) (2 * k + 1)];
        mag[(size_t) k] = std::sqrt (re * re + im * im);
        mx = juce::jmax (mx, mag[(size_t) k]);
    }
    if (mx <= 0.0) return 0.0;

    std::vector<double> pk;
    for (int k = 2; k < N / 2 - 1; ++k)
    {
        const double f = (double) k * sr / (double) N;
        if (f < 60.0 || f > 5000.0) continue;
        if (mag[(size_t) k] > mag[(size_t) (k - 1)] && mag[(size_t) k] >= mag[(size_t) (k + 1)]
            && mag[(size_t) k] > mx * 0.05)
            pk.push_back (f);
    }
    if (pk.size() < 3) return 0.0;

    std::vector<double> d;
    for (size_t i = 1; i < pk.size(); ++i)
        d.push_back (pk[i] - pk[i - 1]);
    std::sort (d.begin(), d.end());

    std::vector<double> keep;
    for (double v : d)
        if (v > 40.0) keep.push_back (v);      /* 丢掉同一个峰的旁瓣 */
    if (keep.empty()) return 0.0;

    std::sort (keep.begin(), keep.end());
    return keep[keep.size() / 2];
}

/* 最强谱峰的频率（用于看正弦组有没有跟着音高滑） */
static double dominantFreq (const juce::AudioBuffer<float>& b, double sr, int start, int len)
{
    constexpr int order = 12;
    constexpr int N = 1 << order;

    std::vector<float> data (2 * N, 0.0f);
    for (int i = 0; i < N && start + i < b.getNumSamples(); ++i)
    {
        const float w = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) N);
        data[(size_t) i] = b.getSample (0, start + i) * w;
    }

    juce::dsp::FFT fft (order);
    fft.performRealOnlyForwardTransform (data.data());

    int best = 0;
    double bestMag = 0.0;
    for (int k = 2; k < N / 2; ++k)
    {
        const double re = data[(size_t) (2 * k)];
        const double im = data[(size_t) (2 * k + 1)];
        const double m = re * re + im * im;
        if (m > bestMag) { bestMag = m; best = k; }
    }
    juce::ignoreUnused (len);
    return (double) best * sr / (double) N;
}

int main()
{
    const double sr = 48000.0;
    float bands[20] {};

    Scene base;
    float bandsBase[20] {};
    const float rmsA = rmsOf (render (base, sr, bandsBase));
    Scene quiet; quiet.gainDb = -60.0f;
                                    const float rmsB = rmsOf (render (quiet, sr, bands));
    Scene silent; silent.silentMod = true;
                                    const float rmsC = rmsOf (render (silent, sr, bands));

    std::printf ("A 0dB        rms=%.6f\n", rmsA);
    std::printf ("B -60dB      rms=%.6f\n", rmsB);
    std::printf ("C 静音调制    rms=%.6f\n", rmsC);

    /* D 分带 */
    Scene lowCut = base; lowCut.lowCutoff = 10;
    float bandsLow[20] {};
    render (lowCut, sr, bandsLow);
    double lo = 0.0, hi = 0.0, aLo = 0.0, aHi = 0.0;
    for (int b = 0; b < 20; ++b)
    {
        (b < 10 ? lo : hi) += std::pow (10.0, bandsLow[b] / 10.0);
        (b < 10 ? aLo : aHi) += std::pow (10.0, bandsBase[b] / 10.0);
    }
    std::printf ("D 低10带-60  低/高=%.1f dB（基线 %.1f dB）\n",
                 10.0 * std::log10 ((lo + 1e-12) / (hi + 1e-12)),
                 10.0 * std::log10 ((aLo + 1e-12) / (aHi + 1e-12)));

    /* E Tilt +6 */
    Scene tilted = base; tilted.tilt = 6.0f;
    float bandsT[20] {};
    render (tilted, sr, bandsT);
    double tLo = 0.0, tHi = 0.0;
    for (int b = 0; b < 20; ++b)
        (b < 10 ? tLo : tHi) += std::pow (10.0, bandsT[b] / 10.0);
    std::printf ("E Tilt +6    低/高=%.1f dB（基线 %.1f dB，应更偏低频）\n",
                 10.0 * std::log10 ((tLo + 1e-12) / (tHi + 1e-12)),
                 10.0 * std::log10 ((aLo + 1e-12) / (aHi + 1e-12)));

    /* F LFO：能量应起伏 */
    float bandsL[20] {};
    Scene lfoScene = base; lfoScene.lfo = true;
    auto lfoBuf = render (lfoScene, sr, bandsL);
    auto segs = segments (lfoBuf, sr);
    float mn = 1e9f, mx = 0.0f;
    for (float v : segs) { mn = juce::jmin (mn, v); mx = juce::jmax (mx, v); }
    std::printf ("F LFO 4Hz    段能量 min=%.4f max=%.4f 起伏=%.1f dB\n",
                 mn, mx, 20.0 * std::log10 ((mx + 1e-9) / (mn + 1e-9)));

    /* G Attack/Release：慢时值应让能量曲线更平滑 */
    Scene fast = base; fast.gatedMod = true; fast.atk = 0.5f; fast.rel = 5.0f;
    Scene slow = base; slow.gatedMod = true; slow.atk = 60.0f; slow.rel = 600.0f;
    auto fastBuf = render (fast, sr, bands);
    auto slowBuf = render (slow, sr, bands);
    const double dFast = meanAbsDiff (segments (fastBuf, sr));
    const double dSlow = meanAbsDiff (segments (slowBuf, sr));
    std::printf ("G 包络平滑    快=%.5f  慢=%.5f（慢应更小）\n", dFast, dSlow);

    /* H Freeze：跑到一半冻住，后半段调制静音但仍应有输出 */
    {
        const int n = (int) (sr * 2.0);
        juce::AudioBuffer<float> buf (1, n);
        for (int i = 0; i < n; ++i)
        {
            const double t = i / sr;
            if (t >= 1.0) { buf.setSample (0, i, 0.0f); continue; }
            const double saw = 2.0 * (t * 220.0 - std::floor (t * 220.0));
            buf.setSample (0, i, (float) (0.35 * (saw - 0.5) + 0.25 * std::sin (2.0 * M_PI * 620.0 * t)));
        }

        VocoderEngine engine;
        engine.prepare (sr, 512);
        engine.setFftSize (1024);
        engine.setBandCount (20);
        engine.setMix (1.0f);

        const int half = n / 2;
        juce::AudioBuffer<float> first (1, half);
        first.copyFrom (0, 0, buf, 0, 0, half);
        engine.process (first);
        engine.setFreeze (true);

        juce::AudioBuffer<float> second (1, half);
        second.copyFrom (0, 0, buf, 0, half, half);
        engine.process (second);

        std::printf ("H Freeze     前半=%.5f 后半(调制静音)=%.5f（应仍有声）\n",
                     rmsOf (first), rmsOf (second));
    }


    /* ---------- 载波：噪声 / 外源 / 重合成（谱交叉、正弦组） ---------- */
    {
        float bn[20] {}, be[20] {}, bc[20] {}, bs[20] {};
        auto modTone = makeTone (sr, 2.0, 220.0, 0.7);   /* 调制：220 Hz 锯齿（本轨） */
        auto carTone = makeTone (sr, 2.0, 110.0, 0.5);   /* 载波：110 Hz 锯齿（侧链） */

        Rig rn;                                              /* 内部噪声 */
        Rig re; re.carrier = VocoderEngine::CarExternal;     /* 外源＝侧链 */
        re.carIn = VocoderEngine::SrcSidechain;
        Rig rc = re; rc.carrier = VocoderEngine::CarResynth; /* 谱交叉 */
        Rig rs = rc; rs.resyn = VocoderEngine::RsSine;       /* 正弦组 */

        auto outN = renderRig (rn, modTone, &carTone, sr, bn);
        auto outE = renderRig (re, modTone, &carTone, sr, be);
        auto outC = renderRig (rc, modTone, &carTone, sr, bc);
        auto outS = renderRig (rs, modTone, &carTone, sr, bs);

        std::printf ("I 载波  噪声 rms=%.4f 峰度=%.1f 间距=%.0fHz\n",
                     rmsOf (outN), peakiness (bn), peakSpacing (outN, sr));
        std::printf ("        外源 rms=%.4f 峰度=%.1f 间距=%.0fHz（应 110）\n",
                     rmsOf (outE), peakiness (be), peakSpacing (outE, sr));
        std::printf ("        谱交叉 rms=%.4f 峰度=%.1f 间距=%.0fHz（应 110＝载波细部）\n",
                     rmsOf (outC), peakiness (bc), peakSpacing (outC, sr));
        std::printf ("        正弦组 rms=%.4f 峰度=%.1f 间距=%.0fHz（应 220＝调制峰）\n",
                     rmsOf (outS), peakiness (bs), peakSpacing (outS, sr));
    }

    /* ---------- 外源路由：调制来自侧链，载波来自本轨 ---------- */
    {
        const int n = (int) (sr * 2.0);
        juce::AudioBuffer<float> main = makeTone (sr, 2.0, 110.0, 0.5);   /* 本轨当载波 */
        auto scTone = makeTone (sr, 2.0, 220.0, 0.7);                     /* 侧链当调制 */

        float b1[20] {}, b2[20] {};
        Rig r; r.carrier = VocoderEngine::CarExternal; r.carIn = VocoderEngine::SrcInput;
        r.modSrc = VocoderEngine::SrcSidechain;

        auto withSC = renderRig (r, main, &scTone, sr, b1);

        juce::AudioBuffer<float> scSilent (1, n);
        scSilent.clear();
        auto noSC = renderRig (r, main, &scSilent, sr, b2);

        std::printf ("J 外源路由    有侧链 rms=%.4f | 侧链静音 rms=%.6f（应几乎为 0）\n",
                     rmsOf (withSC), rmsOf (noSC));
    }

    /* ---------- 调制噪声：内部噪声当调制源 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        Rig r; r.carrier = VocoderEngine::CarExternal; r.carIn = VocoderEngine::SrcInput;
        r.modMode = VocoderEngine::ModNoise;
        r.hp = 400.0f; r.lp = 3000.0f;          /* 把噪声夹成一条带 → 输出应被同样夹住 */

        float b[20] {};
        auto out = renderRig (r, src, nullptr, sr, b);

        double lo = 0.0, mid = 0.0, hi = 0.0;
        for (int i = 0; i < 20; ++i)
        {
            const double p = std::pow (10.0, b[i] / 10.0);
            if (i < 6) lo += p; else if (i < 14) mid += p; else hi += p;
        }
        std::printf ("K 调制噪声    rms=%.4f 低/中=%.1f dB（应很低）\n",
                     rmsOf (out), 10.0 * std::log10 ((lo + 1e-12) / (mid + 1e-12)));
    }

    /* ---------- 调制低切：把调制信号的高频之上留下 ---------- */
    {
        float bLo[20] {}, bHi[20] {};
        auto src = makeTone (sr, 2.0, 220.0, 0.7);

        Rig lo;
        Rig hi = lo; hi.hp = 2000.0f;

        auto outLo = renderRig (lo, src, nullptr, sr, bLo);
        auto outHi = renderRig (hi, src, nullptr, sr, bHi);

        std::printf ("L 调制低切    截止 80Hz rms=%.4f | 截止 2kHz rms=%.4f（应大幅下降）\n",
                     rmsOf (outLo), rmsOf (outHi));
    }

    /* ---------- 监听 ---------- */
    {
        auto src = makeTone (sr, 2.0, 110.0, 0.7);
        float b[20] {};
        Rig soloCar;
        soloCar.carrier = VocoderEngine::CarExternal;
        soloCar.carIn = VocoderEngine::SrcInput;
        soloCar.solo = VocoderEngine::SoloCarrier;

        auto outCar = renderRig (soloCar, src, nullptr, sr, b);
        std::printf ("M 监听载波    rms=%.4f（应等于输入 %.4f）\n", rmsOf (outCar), rmsOf (src));
    }

    /* ---------- 正弦组跟音高：调制 200 → 300 Hz 滑音 ---------- */
    {
        const int n = (int) (sr * 2.0);
        juce::AudioBuffer<float> glide (1, n);
        double ph = 0.0;
        for (int i = 0; i < n; ++i)
        {
            const double t = (double) i / sr;
            const double f = 200.0 + 100.0 * (t / 2.0);
            ph += f / sr;
            glide.setSample (0, i, (float) (0.4 * (2.0 * (ph - std::floor (ph)) - 1.0)));
        }

        Rig r; r.carrier = VocoderEngine::CarResynth; r.resyn = VocoderEngine::RsSine;
        float b[20] {};
        auto out = renderRig (r, glide, nullptr, sr, b);

        const int seg = (int) (sr * 0.2);
        std::printf ("N 正弦组滑音  起点=%.0fHz 终点=%.0fHz（调制 200 → 300）\n",
                     dominantFreq (out, sr, (int) (sr * 0.2), seg),
                     dominantFreq (out, sr, (int) (sr * 1.6), seg));
    }

    /* ---------- 分析范围：把上限收到 3k，高频应被削掉 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};
        Rig wide; wide.rangeLo = 80.0f; wide.rangeHi = 12000.0f;
        Rig narrow = wide; narrow.rangeHi = 1200.0f;

        auto outW = renderRig (wide,   src, nullptr, sr, b1);
        auto outN = renderRig (narrow, src, nullptr, sr, b2);

        std::printf ("O 分析范围    上限 12k rms=%.4f | 上限 1.2k rms=%.4f（应明显更小）\n",
                     rmsOf (outW), rmsOf (outN));
    }

    /* ---------- 带间过渡：偶数带抬 6dB、奇数带压 12dB，看梳齿深度 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};

        auto makeRig = [&] (float bw)
        {
            Rig r; r.bw = bw;
            return r;
        };

        Rig hard = makeRig (100.0f);
        Rig soft = makeRig (200.0f);

        /* 手工设置梳状增益，所以不能走 renderRig 的 gainDb */
        auto runComb = [&] (const Rig& base, float bandsOut[20])
        {
            VocoderEngine engine;
            engine.prepare (sr, 512);
            engine.setFftSize (1024);
            engine.setBandCount (20);
            engine.setMix (1.0f);
            engine.setCarrierType (base.carrier);
            engine.setBandRange (base.rangeLo, base.rangeHi);
            engine.setBandWidth (base.bw);

            for (int b = 0; b < 20; ++b)
                engine.setBandGainDb (b, (b % 2 == 0) ? 6.0f : -12.0f);

            auto in = src;
            engine.process (in, nullptr);
            bandEnergyDb (in, sr, bandsOut);
            return in;
        };

        runComb (hard, b1);
        runComb (soft, b2);

        std::printf ("P 带间过渡    100%% 梳齿=%.1f dB | 200%% 梳齿=%.1f dB（应更浅）\n",
                     peakiness (b1), peakiness (b2));
    }

    /* ---------- 带间留缝：0% 时每根柱的边界被压出凹陷，总能量应下降 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};

        Rig step; step.bw = 100.0f;
        Rig gap;  gap.bw  = 0.0f;

        auto outStep = renderRig (step, src, nullptr, sr, b1);
        auto outGap  = renderRig (gap,  src, nullptr, sr, b2);

        std::printf ("U 带间留缝    100%% rms=%.4f | 0%% rms=%.4f（应更小）\n",
                     rmsOf (outStep), rmsOf (outGap));
    }

    /* ---------- 复古：饱和压缩 + 高频柔化 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};

        Rig modern;
        Rig vintage = modern; vintage.vintage = true;

        auto outM = renderRig (modern,  src, nullptr, sr, b1);
        auto outV = renderRig (vintage, src, nullptr, sr, b2);

        double hiM = 0.0, hiV = 0.0;
        for (int i = 16; i < 20; ++i) { hiM += b1[i]; hiV += b2[i]; }

        std::printf ("V 复古       现代 rms=%.4f 高频=%.1f | 复古 rms=%.4f 高频=%.1f（应略降）\n",
                     rmsOf (outM), hiM / 4.0, rmsOf (outV), hiV / 4.0);
    }

    /* ---------- 门限：低电平输入，开 / 关对比 ---------- */
    {
        auto quiet = makeTone (sr, 2.0, 220.0, 0.005);   /* 约 −46 dB */
        float b1[20] {}, b2[20] {};

        Rig off; off.gateDb = -90.0f;
        Rig on;  on.gateDb  = -40.0f;

        auto outOff = renderRig (off, quiet, nullptr, sr, b1);
        auto outOn  = renderRig (on,  quiet, nullptr, sr, b2);

        std::printf ("Q 门限        −90dB(关) rms=%.5f | −40dB rms=%.5f（应明显更小）\n",
                     rmsOf (outOff), rmsOf (outOn));
    }

    /* ---------- 输出增益 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};

        Rig a; a.outDb = 0.0f;
        Rig bRig = a; bRig.outDb = 6.0f;

        auto outA = renderRig (a,    src, nullptr, sr, b1);
        auto outB = renderRig (bRig, src, nullptr, sr, b2);

        std::printf ("R 输出       0dB rms=%.4f | +6dB rms=%.4f（应约为 2 倍）\n",
                     rmsOf (outA), rmsOf (outB));
    }

    /* ---------- 清音检测：噪声 vs 浊音 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);

        const int n = (int) (sr * 2.0);
        juce::AudioBuffer<float> noiseIn (1, n);
        juce::Random rnd (1234);
        for (int i = 0; i < n; ++i)
            noiseIn.setSample (0, i, rnd.nextFloat() * 1.2f - 0.6f);

        float dNoise = 0.0f, dTone = 0.0f, b[20] {};
        Rig r; r.unvDep = 1.0f;

        renderRig (r, noiseIn, nullptr, sr, b, &dNoise);
        renderRig (r, src,     nullptr, sr, b, &dTone);

        std::printf ("S 清音检测    白噪声 detect=%.2f | 220Hz 锯齿 detect=%.2f（应高 / 应低）\n",
                     dNoise, dTone);
    }

    /* ---------- 清音直通：基础量直接混入 ---------- */
    {
        auto src = makeTone (sr, 2.0, 220.0, 0.7);
        float b1[20] {}, b2[20] {};

        Rig none; none.unvAmt = 0.0f;
        Rig full; full.unvAmt = 1.0f;

        auto outN = renderRig (none, src, nullptr, sr, b1);
        auto outF = renderRig (full, src, nullptr, sr, b2);

        std::printf ("T 清音直通    0%% rms=%.4f | 100%% rms=%.4f（应被匹配到湿声同级 %.4f）\n",
                     rmsOf (outN), rmsOf (outF), rmsOf (outN));
    }

    /* ---------- 曲线通路：逐点控制 ---------- */
    {
        /* 单频点的幅度：Goertzel 太省事，直接算 DFT 的那一项 */
        auto magAt = [] (const juce::AudioBuffer<float>& b, double srate, double f)
        {
            const int n = juce::jmin (b.getNumSamples(), 48000);
            const float* d = b.getReadPointer (0);
            const double w = juce::MathConstants<double>::twoPi * f / srate;
            double re = 0.0, im = 0.0;
            for (int i = 0; i < n; ++i) { re += d[i] * std::cos (w * i); im -= d[i] * std::sin (w * i); }
            return std::sqrt (re * re + im * im) / (double) n;
        };

        auto runCurve = [&] (const std::vector<float>& db, juce::AudioBuffer<float> in)
        {
            VocoderEngine engine;
            engine.prepare (sr, 512);
            engine.setFftSize (1024);
            engine.setBandCount (40);
            engine.setMix (1.0f);
            engine.setCarrierType (VocoderEngine::CarExternal);
            engine.setCarrierInput (VocoderEngine::SrcInput);
            engine.setBandRange (20.0f, 20000.0f);
            engine.setCurveDb (db.data(), (int) db.size());
            engine.process (in, nullptr);
            return in;
        };

        /* 双音调制：两处频率各自可测，比值不受整体增益影响 */
        auto twoTone = [&] (double f1, double f2)
        {
            constexpr double tp = juce::MathConstants<double>::twoPi;
            const int n = (int) (sr * 3.0);
            juce::AudioBuffer<float> b (1, n);
            for (int i = 0; i < n; ++i)
            {
                const double t = (double) i / sr;
                b.setSample (0, i, (float) (0.5 * std::sin (tp * f1 * t)
                                          + 0.35 * std::sin (tp * f2 * t)));
            }
            return b;
        };

        /* ---- W 半切：500 Hz 该被砍掉，4 kHz 该原样 ---- */
        {
            std::vector<float> flat (512, 0.0f);
            std::vector<float> half (512, 0.0f);
            for (int i = 0; i < 256; ++i) half[(size_t) i] = -60.0f;

            auto mod = twoTone (500.0, 4000.0);
            auto outF = runCurve (flat, mod);
            auto outH = runCurve (half, mod);

            const double fLo = magAt (outF, sr, 500.0),  hLo = magAt (outH, sr, 500.0);
            const double fHi = magAt (outF, sr, 4000.0), hHi = magAt (outH, sr, 4000.0);

            std::printf ("W 曲线半切    500Hz %.1f→%.1f dB（应大降） | 4kHz %.1f→%.1f dB（应基本不动）\n",
                         20.0 * std::log10 (fLo + 1e-12), 20.0 * std::log10 (hLo + 1e-12),
                         20.0 * std::log10 (fHi + 1e-12), 20.0 * std::log10 (hHi + 1e-12));
        }

        /* ---- X 同一个缺口，20 点 vs 512 点：8k 处挖坑，9k 该活下来 ---- */
        {
            auto idxOf = [] (int points, double f)
            {
                const double u = std::log (f / 20.0) / std::log (20000.0 / 20.0);
                return juce::jlimit (0, points - 1, (int) std::lround (u * (double) (points - 1)));
            };

            auto drop = [&] (int points, bool notched)
            {
                std::vector<float> c ((size_t) points, 0.0f);
                if (notched)
                {
                    const int i = idxOf (points, 8000.0);
                    c[(size_t) i] = -60.0f;
                    if (i + 1 < points) c[(size_t) (i + 1)] = -60.0f;
                }

                auto out = runCurve (c, twoTone (8000.0, 9000.0));
                return std::pair<double, double> { magAt (out, sr, 8000.0), magAt (out, sr, 9000.0) };
            };

            auto base20  = drop (20, false);
            auto cut20   = drop (20, true);
            auto base512 = drop (512, false);
            auto cut512  = drop (512, true);

            auto db = [] (double a, double b) { return 20.0 * std::log10 ((b + 1e-12) / (a + 1e-12)); };

            std::printf ("X 缺口分辨率  挖掉 8k 一格：20 点 → 8k 降 %.1f dB, 9k 降 %.1f dB"
                         " | 512 点 → 8k 降 %.1f dB, 9k 降 %.1f dB（512 点的 9k 应几乎不动）\n",
                         db (base20.first,  cut20.first),  db (base20.second,  cut20.second),
                         db (base512.first, cut512.first), db (base512.second, cut512.second));
        }

        /* ---------- Y 两套引擎：同一个调制，输出该接近但不等 ---------- */
        {
            Rig amp, band;
            amp.engine  = VocoderEngine::EngFft;
            band.engine = VocoderEngine::EngBand;
            band.carrier = amp.carrier = VocoderEngine::CarNoise;

            auto src = makeTone (sr, 3.0, 220.0, 0.7);
            float b1[20] {}, b2[20] {};

            auto outA = renderRig (amp,  src, nullptr, sr, b1);
            auto outB = renderRig (band, src, nullptr, sr, b2);

            std::printf ("Y 引擎对比    STFT rms=%.4f | 滤波组 rms=%.4f（同量级，允许 ±6 dB）\n",
                         rmsOf (outA), rmsOf (outB));
        }

        /* ---------- Z 滤波组：带通真的在分带 ----------
           调制给 220 Hz 与 3 kHz，输出在这两个频点的能量比应该反过来 */
        {
            Rig band;
            band.engine  = VocoderEngine::EngBand;
            band.carrier = VocoderEngine::CarNoise;
            band.nBands  = 20;

            auto low  = renderRig (band, makeTone (sr, 3.0, 220.0,  0.7), nullptr, sr, (float[20]){});
            auto high = renderRig (band, makeTone (sr, 3.0, 3000.0, 0.7), nullptr, sr, (float[20]){});

            auto dB = [] (double a, double b) { return 20.0 * std::log10 (a / (b + 1e-12)); };

            const double loAt220 = magAt (low, sr, 220.0),  loAt3k = magAt (low, sr, 3000.0);
            const double hiAt220 = magAt (high, sr, 220.0), hiAt3k = magAt (high, sr, 3000.0);

            std::printf ("Z 分带定位    调制 220Hz：220→3k 相差 %.1f dB（应大于 0）"
                         " | 调制 3kHz：220→3k 相差 %.1f dB（应小于 0）\n",
                         dB (loAt220, loAt3k), dB (hiAt220, hiAt3k));
        }

        /* ---------- AA 滤波组：Band Width 变宽 → 频带交叠，输出更连贯 ---------- */
        {
            Rig narrow, wide;
            narrow.engine = wide.engine = VocoderEngine::EngBand;
            narrow.carrier = wide.carrier = VocoderEngine::CarNoise;
            narrow.bw = 30.0f;
            wide.bw   = 190.0f;

            auto src = makeTone (sr, 3.0, 440.0, 0.7);
            float b1[20] {}, b2[20] {};
            auto outN = renderRig (narrow, src, nullptr, sr, b1);
            auto outW = renderRig (wide,   src, nullptr, sr, b2);

            std::printf ("AA 带宽      BW30%% rms=%.4f 峰度=%.1f dB | BW190%% rms=%.4f 峰度=%.1f dB\n",
                         rmsOf (outN), peakiness (b1), rmsOf (outW), peakiness (b2));
        }
        /* ---------- AB 滤波组：冻结冻住的是包络 ----------
           冻住后把调制换成静音，输出仍有声音（载波还在动），但频谱形态不变 */
        {
            Rig band;
            band.engine  = VocoderEngine::EngBand;
            band.carrier = VocoderEngine::CarNoise;
            band.nBands  = 20;

            VocoderEngine e;
            e.prepare (sr, 512);
            e.setBandCount (20);
            e.setEngine (VocoderEngine::EngBand);
            e.setMix (1.0f);
            e.setCarrierType (VocoderEngine::CarNoise);
            e.setEnvelopeMs (6.0f, 180.0f);

            auto mod1 = makeTone (sr, 1.5, 440.0, 0.7);
            e.process (mod1, nullptr);
            const double firstHalf = rmsOf (mod1);

            e.setFreeze (true);
            juce::AudioBuffer<float> silent (1, (int) (sr * 1.5));
            silent.clear();
            e.process (silent, nullptr);
            const double frozenTail = rmsOf (silent);

            std::printf ("AB 滤波组冻结  解冻前 rms=%.4f | 冻结后调制静音 rms=%.4f（应仍有声）\n",
                         firstHalf, frozenTail);
        }

        /* ---------- AC 滤波组：40 带 + 极窄 BW 不发散 ---------- */
        {
            Rig band;
            band.engine  = VocoderEngine::EngBand;
            band.carrier = VocoderEngine::CarNoise;
            band.nBands  = 40;
            band.bw      = 0.0f;
            band.rangeLo = 20.0f;
            band.rangeHi = 20000.0f;
            band.atk     = 0.5f;
            band.rel     = 5.0f;

            auto out = renderRig (band, makeTone (sr, 3.0, 1000.0, 1.0), nullptr, sr, (float[20]){});
            float peak = 0.0f;
            for (int ch = 0; ch < out.getNumChannels(); ++ch)
                peak = juce::jmax (peak, out.getMagnitude (ch, 0, out.getNumSamples()));

            std::printf ("AC 滤波组极限  40带/BW0%%/20-20k 峰值=%.4f（不该爆到 1 以上）%s\n",
                         peak, peak > 4.0f ? "  ← 发散！" : "");
        }

        /* ---------- AD 滤波组：门限也管用 ---------- */
        {
            Rig open, gated;
            open.engine = gated.engine = VocoderEngine::EngBand;
            open.carrier = gated.carrier = VocoderEngine::CarNoise;
            open.nBands = gated.nBands = 20;
            open.gateDb  = -90.0f;
            gated.gateDb = -30.0f;

            auto src = makeTone (sr, 2.0, 440.0, 0.12);   /* 小信号 */
            auto outO = renderRig (open,  src, nullptr, sr, (float[20]){});
            auto outG = renderRig (gated, src, nullptr, sr, (float[20]){});

            std::printf ("AD 滤波组门限  关 rms=%.4f | 阈值-30dB rms=%.4f（应更小）\n",
                         rmsOf (outO), rmsOf (outG));
        }

        /* ---------- AE 响度：湿声相对调制信号多少 dB ---------- */
        {
            /* 无直流、覆盖中高频的调制：粉噪近似 */
            auto pink = [&] (double sec, double amp)
            {
                const int n = (int) (sr * sec);
                juce::AudioBuffer<float> b (1, n);
                juce::Random rnd (20241210);
                float lp = 0.0f;
                for (int i = 0; i < n; ++i)
                {
                    const float w = rnd.nextFloat() * 2.0f - 1.0f;
                    lp += 0.35f * (w - lp);
                    b.setSample (0, i, (float) (amp * (0.5 * w + 0.9 * lp)));
                }
                return b;
            };

            auto db = [] (double a, double b) { return 20.0 * std::log10 ((b + 1e-12) / (a + 1e-12)); };

            auto levelTest = [&] (int eng, int fftN, int bands, float mix, double* dryOut)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (fftN);
                e.setBandCount (bands);
                e.setEngine (eng);
                e.setMix (mix);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());

                auto buf = pink (3.0, 0.30);
                const float dry = rmsOf (buf);
                processChunked (e, buf, nullptr, 512);
                if (dryOut) *dryOut = dry;
                return (double) rmsOf (buf, (int) (sr * 1.2), (int) (sr * 1.2));
            };

            double dry = 0.0;
            levelTest (VocoderEngine::EngFft, 1024, 20, 1.0f, &dry);
            std::printf ("AE 响度      干 rms=%.4f（全分辨率 0 dB 曲线，湿应接近它）\n", dry);
            std::printf ("   STFT 窗长:");
            for (int N : { 512, 1024, 2048, 4096 })
                std::printf (" %5d→%+.1f", N, db (dry, levelTest (VocoderEngine::EngFft, N, 20, 1.0f, nullptr)));
            std::printf (" dB\n");
            std::printf ("   STFT 带数:");
            for (int b : { 8, 20, 40 })
                std::printf (" %5d→%+.1f", b, db (dry, levelTest (VocoderEngine::EngFft, 1024, b, 1.0f, nullptr)));
            std::printf (" dB\n");
            std::printf ("   滤波组  :");
            for (int b : { 8, 20, 40 })
                std::printf (" %5d→%+.1f", b, db (dry, levelTest (VocoderEngine::EngBand, 1024, b, 1.0f, nullptr)));
            std::printf (" dB\n");
            std::printf ("   混合     : 100%%→%+.1f | 50%%→%+.1f | 0%%→%+.1f dB\n",
                         db (dry, levelTest (VocoderEngine::EngFft, 1024, 20, 1.0f, nullptr)),
                         db (dry, levelTest (VocoderEngine::EngFft, 1024, 20, 0.5f, nullptr)),
                         db (dry, levelTest (VocoderEngine::EngFft, 1024, 20, 0.0f, nullptr)));

            /* 逐频段差：哪个区域掉了 */
            auto profile = [&] (int fftN)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (fftN);
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                auto buf = pink (3.0, 0.30);
                float d[20] {}, w[20] {};
                bandEnergyDb (buf, sr, d);
                processChunked (e, buf, nullptr, 512);
                bandEnergyDb (buf, sr, w);
                std::printf ("   %d 点逐段差:", fftN);
                for (int i = 0; i < 20; i += 4)
                    std::printf (" %5.0f", w[i] - d[i]);
                std::printf ("\n");
            };
            profile (1024);
            profile (2048);
            profile (4096);

            /* 恒等测试：载波=调制=输入，全 0 dB 曲线 → 输出应等于输入 */
            auto identity = [&] (int eng, float hp = 80.0f, float lp = 12000.0f)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (hp, lp);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                auto buf = pink (3.0, 0.30);
                const float dry = rmsOf (buf);
                processChunked (e, buf, nullptr, 512);
                return db (dry, rmsOf (buf, (int) (sr * 1.2), (int) (sr * 1.2)));
            };
            std::printf ("   恒等      : STFT→%+.1f | FB→%+.1f dB（应为 0）\n",
                         identity (0), identity (1));
            std::printf ("   恒等·调制滤波全开 : STFT→%+.1f | FB→%+.1f dB（验证 +2 dB 是滤波丢的还是变换丢的）\n",
                         identity (0, 20.0f, 20000.0f), identity (1, 20.0f, 20000.0f));

            /* 同一套恒等设置，换成单频正弦：分辨「结构损失」与「统计偏置」 */
            auto identitySine = [&] (int eng)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (80.0f, 12000.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                juce::AudioBuffer<float> b (1, (int) (sr * 3.0));
                for (int i = 0; i < b.getNumSamples(); ++i)
                    b.setSample (0, i, 0.30f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                                  * 1000.0 * (double) i / sr));
                const float dry = rmsOf (b);
                processChunked (e, b, nullptr, 512);
                return db (dry, rmsOf (b, (int) (sr * 1.2), (int) (sr * 1.2)));
            };
            std::printf ("   恒等·1k 正弦 : STFT→%+.1f | FB→%+.1f dB（应 0；若为 0 则损失来自统计而非结构）\n",
                         identitySine (0), identitySine (1));

            /* Enhance 校准：调制只有 1 kHz 正弦，载波是白噪声（谱本来就平）。
               校准生效的话，载波在 1 kHz 附近会被塑成调制谱的形状，
               1 kHz 相对 2/4/8 kHz 的能量应该明显抬高。 */
            auto enhanceProfile = [&] (bool on, int eng, float outDb[5]) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (2048);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcSidechain);
                e.setCarrierEnhance (on);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());

                juce::AudioBuffer<float> b (1, (int) (sr * 5.0));
                juce::AudioBuffer<float> sc (1, (int) (sr * 5.0));
                juce::Random rnd (12345);
                /* 双音调制：1 kHz 强、4 kHz 弱 10 dB。
                   单音的谱是没有「形状」的，滤波组那版校准在单音上本来就无事可做。 */
                for (int i = 0; i < b.getNumSamples(); ++i)
                {
                    const double t = (double) i / sr;
                    b.setSample (0, i, 0.05f  * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 1000.0 * t)
                                      + 0.016f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 4000.0 * t));
                }
                for (int i = 0; i < sc.getNumSamples(); ++i)
                    sc.setSample (0, i, (rnd.nextFloat() * 2.0f - 1.0f) * 0.05f);
                processChunked (e, b, &sc, 512);

                const int start = (int) (sr * 3.0), len = (int) (sr * 1.5);
                const float fr[5] = { 1000.0f, 1250.0f, 2000.0f, 4000.0f, 8000.0f };
                for (int q = 0; q < 5; ++q)
                    outDb[q] = goertzelDb (b, sr, (double) fr[q], start, len);
                return rmsOf (b, start, len);
            };
            {
                const float fr[5] = { 1000.0f, 1250.0f, 2000.0f, 4000.0f, 8000.0f };
                for (int eng = 0; eng < 2; ++eng)
                {
                    float off[5] {}, on[5] {};
                    const float rOff = enhanceProfile (false, eng, off);
                    const float rOn  = enhanceProfile (true,  eng, on);
                    std::printf ("   Enhance 校准 · %s (1k 调制 / 白噪载波):\n",
                                 eng == 0 ? "STFT" : "FB  ");
                    std::printf ("     频率   :");
                    for (int q = 0; q < 5; ++q) std::printf (" %6.0f", fr[q]);
                    std::printf (" Hz\n     关闭   :");
                    for (int q = 0; q < 5; ++q) std::printf (" %+6.1f", off[q]);
                    std::printf (" dB\n     开启   :");
                    for (int q = 0; q < 5; ++q) std::printf (" %+6.1f", on[q]);
                    std::printf (" dB\n     差值   :");
                    for (int q = 0; q < 5; ++q) std::printf (" %+6.1f", on[q] - off[q]);
                    std::printf (" dB\n");
                    std::printf ("     总量   : %.5f → %.5f（%+.1f dB，开关不该改响度）\n",
                                 rOff, rOn, db (rOff, rOn));
                }
            }

            /* 【立体声】左右调制谱形不同 + 左右独立载波，量 Enhance 开关的总电平。
               上一轮 mid 检测把功率守恒的 e 改成 (L+R)/2 的乘积，
               立体声下这不等于左右功率和，可能漏守恒 → 电平漂移。 */
            auto enhanceStereoRms = [&] (bool on, int eng) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (2048);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcSidechain);
                e.setCarrierEnhance (on);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> cv (1024, 0.0f);
                e.setCurveDb (cv.data(), (int) cv.size());

                const int N = (int) (sr * 5.0);
                juce::AudioBuffer<float> b (2, N), sc (2, N);
                juce::Random rL (111), rR (222);
                for (int i = 0; i < N; ++i)
                {
                    const double t = (double) i / sr;
                    const double P = 2.0 * juce::MathConstants<double>::pi;
                    b.setSample (0, i, 0.05f * (float) std::sin (P * 1000.0 * t)
                                      + 0.016f * (float) std::sin (P * 4000.0 * t));
                    b.setSample (1, i, 0.05f * (float) std::sin (P * 1500.0 * t)
                                      + 0.016f * (float) std::sin (P * 3000.0 * t));
                    sc.setSample (0, i, (rL.nextFloat() * 2.0f - 1.0f) * 0.05f);
                    sc.setSample (1, i, (rR.nextFloat() * 2.0f - 1.0f) * 0.035f);
                }
                processChunked (e, b, &sc, 512);
                const int st = (int) (sr * 3.0), ln = (int) (sr * 1.5);
                double sum = 0.0;
                for (int ch = 0; ch < 2; ++ch)
                    for (int i = st; i < st + ln; ++i)
                    { const double v = b.getSample (ch, i); sum += v * v; }
                return (float) std::sqrt (sum / (2.0 * ln));
            };
            {
                for (int eng = 0; eng < 2; ++eng)
                {
                    const float rOff = enhanceStereoRms (false, eng);
                    const float rOn  = enhanceStereoRms (true,  eng);
                    std::printf ("   Enhance 立体声 · %s: %.5f → %.5f（%+.1f dB，开关不该改响度）\n",
                                 eng == 0 ? "STFT" : "FB  ", rOff, rOn, db (rOff, rOn));
                }
            }

            /* 载波 Trim：归一系统会把载波电平除回去，所以这旋钮最容易变成摆设。
               测 0 dB 与 −6 dB 的湿声 RMS，差值应该就是 −6 dB */
            auto carTrimRms = [&] (float trimDb, int eng) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setCarrierTrimDb (trimDb);

                juce::AudioBuffer<float> b  (1, (int) (sr * 2.0));
                juce::AudioBuffer<float> sc (1, (int) (sr * 2.0));
                juce::Random rnd (4242);
                for (int i = 0; i < b.getNumSamples(); ++i)
                    b.setSample (0, i, 0.05f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                                  * 500.0 * (double) i / sr));
                sc.clear();
                processChunked (e, b, &sc, 512);
                return rmsOf (b, (int) (sr * 1.0), (int) (sr * 0.8));
            };
            {
                for (int eng = 0; eng < 2; ++eng)
                {
                    const float r0 = carTrimRms (0.0f, eng);
                    const float r6 = carTrimRms (-6.0f, eng);
                    std::printf ("   载波 Trim  %s  0dB→%.5f | −6dB→%.5f（差 %+.1f dB，应 −6）\n",
                                 eng == 0 ? "STFT" : "FB  ", r0, r6, db (r6, r0));
                }
            }

            /* Formant：噪声载波 + 1 kHz 调制。搬移 +12 st 后，1 kHz 那点能量
               应该整体挪到 2 kHz —— 测两点就能看出有没有真的搬 */
            auto formantProfile = [&] (float st, int eng, float outDb[2])
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (2048);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setFormantSt (st);

                juce::AudioBuffer<float> b  (1, (int) (sr * 2.4));
                juce::AudioBuffer<float> sc (1, (int) (sr * 2.4));
                for (int i = 0; i < b.getNumSamples(); ++i)
                    b.setSample (0, i, 0.05f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                                  * 1000.0 * (double) i / sr));
                sc.clear();
                processChunked (e, b, &sc, 512);

                outDb[0] = goertzelDb (b, sr, 1000.0, (int) (sr * 1.4), (int) (sr * 0.8));
                outDb[1] = goertzelDb (b, sr, 2000.0, (int) (sr * 1.4), (int) (sr * 0.8));
            };
            {
                for (int eng = 0; eng < 2; ++eng)
                {
                    float a[2] {}, c[2] {}, d[2] {};
                    formantProfile (  0.0f, eng, a);
                    formantProfile ( 12.0f, eng, c);
                    formantProfile (-12.0f, eng, d);
                    std::printf ("   共振峰 %s  0st: 1k %+6.1f / 2k %+6.1f dB\n",
                                 eng == 0 ? "STFT" : "FB  ", a[0], a[1]);
                    std::printf ("             +12st: 1k %+6.1f / 2k %+6.1f dB（2k 应升）\n", c[0], c[1]);
                    std::printf ("             -12st: 1k %+6.1f / 2k %+6.1f dB（2k 应降）\n", d[0], d[1]);
                }
            }

            /* Cross 深度：载波是一根 1 kHz 正弦，调制是白噪。
               100 % 时输出应该还守着那根 1 kHz；0 % 时带内被拉平，
               能量摊到邻 bin，1 kHz 相对邻点就不再突出 */
            auto crossDetail = [&] (float xm, float outDb[2]) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (2048);
                e.setBandCount (20);
                e.setEngine (0);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarResynth);
                e.setResynthMode (VocoderEngine::RsCross);
                e.setCarrierInput (VocoderEngine::SrcSidechain);
                e.setCrossMix (xm);

                juce::AudioBuffer<float> b  (1, (int) (sr * 2.4));
                juce::AudioBuffer<float> sc (1, (int) (sr * 2.4));
                /* 调制 = 白噪（每个 bin 都有内容，比值才不会把载波打死），
                   载波 = 300 Hz + 1500 Hz 两根正弦。
                   深度 100 % 时输出该守着这两根线；0 % 时线消失、
                   带内被调制包络填平 —— 拿 300 Hz（有线）和 1 kHz（没线）比 */
                juce::Random rnd (99);
                for (int i = 0; i < b.getNumSamples(); ++i)
                {
                    const double t = (double) i / sr;
                    b.setSample (0, i, 0.05f * (rnd.nextFloat() * 2.0f - 1.0f));
                    sc.setSample (0, i, 0.30f * (float) (std::sin (2.0 * juce::MathConstants<double>::pi * 777.0 * t)
                                                        + std::sin (2.0 * juce::MathConstants<double>::pi * 1500.0 * t)));
                }
                processChunked (e, b, &sc, 512);

                outDb[0] = goertzelDb (b, sr, 777.0,  (int) (sr * 1.4), (int) (sr * 0.8));
                outDb[1] = goertzelDb (b, sr, 700.0,  (int) (sr * 1.4), (int) (sr * 0.8));
                return rmsOf (b, (int) (sr * 1.4), (int) (sr * 0.8));
            };
            {
                float h[2] {}, l[2] {};
                const float rh = crossDetail (1.0f, h);
                const float rl = crossDetail (0.0f, l);
                std::printf ("     [rms] xm=1 → %.6f | xm=0 → %.6f\n", rh, rl);
                std::printf ("   Cross 深度   100%%: 777Hz %+6.1f / 700Hz %+6.1f（差 %+5.1f dB，载波线应突出）\n",
                             h[0], h[1], h[0] - h[1]);
                std::printf ("                 0%%: 777Hz %+6.1f / 700Hz %+6.1f（载波线应掉 40 dB 以上）\n",
                             l[0], l[1], l[0] - l[1]);
            }

            /* AL 色噪响度：六种颜色必须同量级，否则 Solo 里一换就一大一小。
               Water 带慢速起伏，测的是 0.3–0.8 s 这半秒的 rms，会略低一点。 */
            {
                const char* nm[6] = { "White", "Pink", "Brown", "Blue", "Wind", "Gritty" };
                std::printf ("   色噪 RMS   ");
                for (int c = 0; c < 6; ++c)
                {
                    VocoderEngine e;
                    e.prepare (sr, 512);
                    e.setFftSize (1024);
                    e.setBandCount (20);
                    e.setMix (1.0f);
                    e.setSolo (VocoderEngine::SoloCarrier);
                    e.setCarrierType (VocoderEngine::CarNoise);
                    e.setCarrierFilter (20.0f, 20000.0f);
                    e.setNoiseColor (c);
                    juce::AudioBuffer<float> b (1, (int) (sr * 0.9));
                    b.clear();
                    processChunked (e, b, nullptr, 512);
                    std::printf (" %s=%.3f", nm[c], rmsOf (b, (int) (sr * 0.3), (int) (sr * 0.5)));
                }
                std::printf ("\n");
            }

            /* AM Cross 深度（噪声载波）：100 % 保留载波谱在带内的随机起伏，
               0 % 把带内拉平 —— 起伏该明显变小。正弦载波测不出这件事：
               正弦只有两根线，把幅度拉平也变不出别的 bin 的能量。 */
            auto crossRipple = [&] (float xm) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (2048);
                e.setBandCount (20);
                e.setEngine (0);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarResynth);
                e.setResynthMode (VocoderEngine::RsCross);
                e.setCarrierInput (VocoderEngine::SrcSidechain);
                e.setCrossMix (xm);

                juce::AudioBuffer<float> b  (1, (int) (sr * 1.6));
                juce::AudioBuffer<float> sc (1, (int) (sr * 1.6));
                juce::Random rnd (7);
                for (int i = 0; i < b.getNumSamples(); ++i)
                {
                    b.setSample  (0, i, 0.10f * (rnd.nextFloat() * 2.0f - 1.0f));
                    sc.setSample (0, i, 0.30f * (rnd.nextFloat() * 2.0f - 1.0f));
                }
                processChunked (e, b, &sc, 512);

                const int st = (int) (sr * 0.9), ln = (int) (sr * 0.5);
                float mx = -200.0f, mn = 200.0f;
                for (int j = 0; j < 12; ++j)
                {
                    const float d = goertzelDb (b, sr, 620.0 + 20.0 * (double) j, st, ln);
                    mx = juce::jmax (mx, d);
                    mn = juce::jmin (mn, d);
                }
                return mx - mn;
            };
            std::printf ("   Cross 带内起伏 100%%=%+.1f dB | 0%%=%+.1f dB（后者应明显更小）\n",
                         crossRipple (1.0f), crossRipple (0.0f));

            /* Depth 扫描：0 / 25 / 50 / 75 / 100 %，看总电平是不是单调、
               中间值是不是真的在中间（线性插值是「幅度中点」，dB 上并不居中） */
            auto depthSweep = [&] (float d, int eng, float outDb[3]) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setDepth (d);

                juce::AudioBuffer<float> b  (1, (int) (sr * 2.0));
                juce::AudioBuffer<float> sc (1, (int) (sr * 2.0));
                for (int i = 0; i < b.getNumSamples(); ++i)
                    b.setSample (0, i, 0.05f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                                  * 1000.0 * (double) i / sr));
                sc.clear();
                processChunked (e, b, &sc, 512);

                const int st = (int) (sr * 1.0), ln = (int) (sr * 0.8);
                outDb[0] = goertzelDb (b, sr, 1000.0, st, ln);
                outDb[1] = goertzelDb (b, sr, 6000.0, st, ln);
                outDb[2] = goertzelDb (b, sr, 200.0,  st, ln);
                return rmsOf (b, st, ln);
            };
            {
                for (int eng = 0; eng < 2; ++eng)
                {
                    std::printf ("   Depth 扫描 %s\n", eng == 0 ? "STFT" : "FB  ");
                    for (int q = 0; q < 5; ++q)
                    {
                        const float d = 0.25f * (float) q;
                        float o[3] {};
                        const float r = depthSweep (d, eng, o);
                        std::printf ("     %3.0f%%  rms %.5f (%+6.1f dB)  1k %+6.1f  6k %+6.1f  200 %+6.1f\n",
                                     d * 100.0f, r, db (r, 1.0f), o[0], o[1], o[2]);
                    }
                }
            }

            /* 载波低切：Solo 载波直接听噪声本身，把低切从 80 推到 2 kHz，
               低频那几个点应该整排塌下去 */
            auto carLowCutProfile = [&] (float hpHz) -> float
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (0);
                e.setMix (1.0f);
                e.setModFilter (20.0f, 20000.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setCarrierFilter (hpHz, 16000.0f);
                e.setSolo (VocoderEngine::SoloCarrier);

                juce::AudioBuffer<float> b  (1, (int) (sr * 2.0));
                juce::AudioBuffer<float> sc (1, (int) (sr * 2.0));
                b.clear(); sc.clear();
                processChunked (e, b, &sc, 512);

                const double fr[6] = { 120.0, 160.0, 200.0, 250.0, 300.0, 350.0 };
                float acc = 0.0f;
                for (int q = 0; q < 6; ++q)
                    acc += goertzelDb (b, sr, fr[q], (int) (sr * 0.8), (int) (sr * 1.0));
                return acc / 6.0f;
            };
            {
                const float a = carLowCutProfile (80.0f);
                const float c = carLowCutProfile (2000.0f);
                std::printf ("   载波低切   80Hz→%.1f | 2kHz→%.1f dB（低频应大幅下降，差 %.1f）\n",
                             a, c, a - c);
            }

            /* Tilt EQ：直接对比「同一引擎 tilt 0 vs +12」，把引擎本身的电平偏置抵掉 */
            auto tiltEqBands = [&] (float tiltDb, float outBand[20])
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (0);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setBandRange (20.0f, 16000.0f);
                e.setModFilter (80.0f, 12000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                e.setTiltDb (tiltDb);
                auto buf = pink (3.0, 0.30);
                processChunked (e, buf, nullptr, 512);
                bandEnergyDb (buf, sr, outBand);
            };
            auto tiltEq = [&] (float tiltDb)
            {
                float flat[20] {}, tilted[20] {};
                tiltEqBands (0.0f, flat);
                tiltEqBands (tiltDb, tilted);
                return std::vector<float> { tilted[1] - flat[1], tilted[5] - flat[5],
                                            tilted[10] - flat[10], tilted[15] - flat[15],
                                            tilted[18] - flat[18] };
            };
            auto t12 = tiltEq (12.0f);
            std::printf ("   Tilt EQ +12 : 100Hz%+.1f  400Hz%+.1f  1.5k%+.1f  6k%+.1f  13k%+.1f dB（应 +6…−6）\n",
                         t12[0], t12[1], t12[2], t12[3], t12[4]);

            /* 包络时值对整体响度的影响：两侧检测方式不一致的话，这里会飘 */
            auto levelWith = [&] (float atk, float rel, int eng = 0)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                e.setEnvelopeMs (atk, rel);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                auto buf = pink (3.0, 0.30);
                const float dry = rmsOf (buf);
                processChunked (e, buf, nullptr, 512);
                return db (dry, rmsOf (buf, (int) (sr * 1.2), (int) (sr * 1.2)));
            };
            std::printf ("   包络时值: 6/180→%+.1f | 1/20→%+.1f | 50/500→%+.1f dB（应基本一致）\n",
                         levelWith (6.0f, 180.0f), levelWith (1.0f, 20.0f), levelWith (50.0f, 500.0f));

            /* 带宽 / 引擎对响度的影响 */
            auto levelBW = [&] (float bw)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                e.setBandWidth (bw);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                auto buf = pink (3.0, 0.30);
                const float dry = rmsOf (buf);
                processChunked (e, buf, nullptr, 512);
                return db (dry, rmsOf (buf, (int) (sr * 1.2), (int) (sr * 1.2)));
            };
            std::printf ("   带宽      : 0%%→%+.1f | 100%%→%+.1f | 200%%→%+.1f dB\n",
                         levelBW (0.0f), levelBW (100.0f), levelBW (200.0f));
        }

        /* ---------- AG 首块：换窗长后紧接着的那一块 ---------- */
        {
            auto fresh = [&] (int fftN)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (fftN);           /* 参数先给，第一块才 rebuild */
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());

                /* 前半静音，后半给声音 */
                const int n = (int) (sr * 0.5);
                juce::AudioBuffer<float> buf (1, n * 2);
                buf.clear();
                for (int i = n; i < 2 * n; ++i)
                    buf.setSample (0, i, (float) (0.3 * std::sin (2.0 * M_PI * 440.0 * i / sr)));

                processChunked (e, buf, nullptr, 512);

                float peakSilent = 0.0f, peakOnset = 0.0f;
                for (int i = 0; i < n; ++i)
                    peakSilent = juce::jmax (peakSilent, std::abs (buf.getSample (0, i)));
                for (int i = n; i < n + (int) (sr * 0.1); ++i)
                    peakOnset = juce::jmax (peakOnset, std::abs (buf.getSample (0, i)));
                return std::pair<float, float> { peakSilent, peakOnset };
            };
            for (int N : { 1024, 2048, 4096 })
            {
                auto r = fresh (N);
                std::printf ("   %d 点：静音段峰值=%.5f%s | 起音段峰值=%.3f\n",
                             N, r.first, r.first > 0.01f ? "  ← 静音里冒东西" : "", r.second);
            }
        }

        /* ---------- AH 带矩阵：门限之后的带电平 ---------- */
        {
            auto meters = [&] (int eng, float gateDb)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                e.setGateDb (gateDb);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                auto buf = makeTone (sr, 2.0, 220.0, 0.6);
                processChunked (e, buf, nullptr, 512);
                float db[64] {};
                const int n = e.readBandMeter (db, 64);
                std::vector<float> v (db, db + n);
                return v;
            };

            auto show = [&] (const char* tag, const std::vector<float>& v)
            {
                std::printf ("   %s n=%d  200Hz=%.1f  500Hz=%.1f  1k=%.1f  4k=%.1f  maxOfAll=%.1f\n",
                             tag, (int) v.size(), v[1], v[3], v[5], v[8],
                             *std::max_element (v.begin(), v.end()));
            };

            /* 220Hz 纯音：低带亮、高带暗；门限一开，空带整排沉下去 */
            show ("STFT 门限关", meters (VocoderEngine::EngFft, -90.0f));
            show ("STFT 门限-30", meters (VocoderEngine::EngFft, -30.0f));
            show ("FB   门限关", meters (VocoderEngine::EngBand, -90.0f));
            show ("FB   门限-30", meters (VocoderEngine::EngBand, -30.0f));
        }

        /* ---------- AF 延迟与起音 ---------- */
        {
            auto run = [&] (int eng, int solo)
            {
                const int n = (int) (sr * 1.0);
                juce::AudioBuffer<float> buf (1, n);
                buf.clear();
                const int t0 = (int) (sr * 0.15);
                for (int i = t0; i < t0 + (int) (sr * 0.2); ++i)
                {
                    const double t = (i - t0) / sr;
                    const double e = juce::jmin (1.0, t / 0.002);
                    buf.setSample (0, i, (float) (0.5 * e * std::sin (2.0 * M_PI * 1000.0 * t)));
                }

                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setSolo (solo);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                processChunked (e, buf, nullptr, 512);
                return buf;
            };

            auto latencyOf = [&] (const juce::AudioBuffer<float>& out, const juce::AudioBuffer<float>& in)
            {
                int bestLag = 0; double best = -1e30;
                const int from = (int) (sr * 0.10), len = (int) (sr * 0.25);
                for (int lag = 0; lag < 3000; ++lag)
                {
                    double s = 0.0;
                    for (int i = 0; i < len && from + i + lag < out.getNumSamples(); ++i)
                        s += (double) in.getSample (0, from + i) * (double) out.getSample (0, from + i + lag);
                    if (s > best) { best = s; bestLag = lag; }
                }
                return bestLag;
            };

            /* 包络互相关测延迟：单边衰减的 1kHz 短音，包络只有一个峰，不会周期歧义 */
            {
                const int n = (int) (sr * 1.0);
                juce::AudioBuffer<float> in (1, n);
                in.clear();
                const int t0 = (int) (sr * 0.2);
                for (int i = t0; i < t0 + (int) (sr * 0.3); ++i)
                {
                    const double t = (i - t0) / sr;
                    const double env = std::exp (-t * 14.0);
                    in.setSample (0, i, (float) (0.5 * env * std::sin (2.0 * M_PI * 1000.0 * t)));
                }
                juce::AudioBuffer<float> out = in;

                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);   /* 载波=本轨输入 */
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                processChunked (e, out, nullptr, 512);

                /* 5ms 平滑的 |x| 包络 */
                const float sm = 1.0f - std::exp (-1.0f / (float) (sr * 0.005));
                std::vector<double> ea (n, 0.0), eb (n, 0.0);
                double pa = 0.0, pb = 0.0;
                for (int i = 0; i < n; ++i)
                {
                    pa += sm * (std::abs ((double) in.getSample (0, i))  - pa);
                    pb += sm * (std::abs ((double) out.getSample (0, i)) - pb);
                    ea[(size_t) i] = pa; eb[(size_t) i] = pb;
                }
                int bestLag = 0; double best = -1e30;
                for (int lag = 0; lag < 2200; ++lag)
                {
                    double s2 = 0.0;
                    for (int i = t0 - 200; i < t0 + (int) (sr * 0.25); ++i)
                        s2 += ea[(size_t) i] * eb[(size_t) (i + lag)];
                    if (s2 > best) { best = s2; bestLag = lag; }
                }
                std::printf ("   AG 延迟：包络互相关 %d 样本（%.1f ms），报告 %d\n",
                             bestLag, 1000.0 * bestLag / sr, e.getLatencySamples());
            }

            juce::AudioBuffer<float> dry (1, (int) (sr * 1.0));
            {
                const int t0 = (int) (sr * 0.15);
                dry.clear();
                for (int i = t0; i < t0 + (int) (sr * 0.2); ++i)
                {
                    const double t = (i - t0) / sr;
                    const double e = juce::jmin (1.0, t / 0.002);
                    dry.setSample (0, i, (float) (0.5 * e * std::sin (2.0 * M_PI * 1000.0 * t)));
                }
            }

            auto soloMod = run (VocoderEngine::EngFft, VocoderEngine::SoloMod);
            auto wet     = run (VocoderEngine::EngFft, VocoderEngine::SoloOff);
            std::printf ("AF 延迟      STFT 报告=%d 实测=%d 样本（%.1f ms）| 滤波组报告=0\n",
                         VocoderEngine::EngFft == 0 ? 1024 : 0, latencyOf (soloMod, dry),
                         1000.0 * latencyOf (soloMod, dry) / sr);

            const int t0 = (int) (sr * 0.15);
            std::printf ("   干声峰值=%.3f 湿声峰值=%.3f（应接近）\n",
                         dry.getMagnitude (0, t0, (int) (sr * 0.2)),
                         wet.getMagnitude (0, t0, (int) (sr * 0.3)));
            std::printf ("   湿声包络 2ms 一格:");
            for (int s = 0; s < 14; ++s)
                std::printf (" %.3f", rmsOf (wet, t0 + (int) (sr * 0.002 * s), (int) (sr * 0.002)));
            std::printf ("\n   干声同段:");
            for (int s = 0; s < 14; ++s)
                std::printf (" %.3f", rmsOf (dry, t0 + (int) (sr * 0.002 * s), (int) (sr * 0.002)));
            std::printf ("\n");

            /* 监听载波：载波取本轨输入时，输出应该就是被延后的干声本身 */
            {
                juce::AudioBuffer<float> carOut = dry;
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setSolo (VocoderEngine::SoloCarrier);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setBandRange (20.0f, 16000.0f);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());
                processChunked (e, carOut, nullptr, 512);
                std::printf ("   监听载波延迟 = %d 样本（应与湿声一致）\n",
                             latencyOf (carOut, dry));
            }
        }
    }

    /* ---------- AI 三根取向：换档真的换算法，而且方向对 ---------- */
    {
        auto runAxis = [&] (int eng, int sep, int flw, int aln, float carTrim,
                            juce::AudioBuffer<float> in, float bandsOut[20])
        {
            VocoderEngine e;
            e.prepare (sr, 512);
            e.setFftSize (1024);
            e.setBandCount (20);
            e.setEngine (eng);
            e.setMix (1.0f);
            e.setCarrierType (VocoderEngine::CarNoise);
            e.setCarrierTrimDb (carTrim);
            e.setBandRange (20.0f, 16000.0f);
            e.setGateDb (-90.0f);          /* 和插件默认一致：门限关着 */
            e.setSeparation (sep);
            e.setFollow (flw);
            e.setAlign (aln);
            std::vector<float> c (1024, 0.0f);
            e.setCurveDb (c.data(), (int) c.size());
            processChunked (e, in, nullptr, 512);
            bandEnergyDb (in, sr, bandsOut);
            return in;
        };

        auto dbv = [] (double a, double b2) { return 20.0 * std::log10 ((b2 + 1e-12) / (a + 1e-12)); };
        auto tone = makeTone (sr, 2.0, 220.0, 0.7);
        float bx[20] {};

        std::printf ("AI 三根取向\n");

        /* 分离度（滤波组）：级联只该加陡度，不该改响度。
           220 Hz 是带内，1760 Hz 离三个倍频程 —— 越精细，那里应该越暗。
           同时用白噪调制复测一遍：如果窄带那一栏掉电平、宽带这一栏不掉，
           说明掉的是「窄带调制被更陡的裙边削掉」，不是归一坏了。 */
        for (int sep = 0; sep < 3; ++sep)
        {
            auto o = runAxis (VocoderEngine::EngBand, sep, 0, 2, 0.0f, tone, bx);
            const float r = rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8));
            const float a220  = goertzelDb (o, sr,  220.0, (int) (sr * 1.0), (int) (sr * 0.8));
            const float a1760 = goertzelDb (o, sr, 1760.0, (int) (sr * 1.0), (int) (sr * 0.8));
            std::printf ("   分离度 FB %d  rms=%.4f  220=%+.1f  1760=%+.1f  裙边=%+.1f dB\n",
                         sep, r, a220, a1760, a1760 - a220);
        }

        {
            juce::AudioBuffer<float> nmod (1, (int) (sr * 2.0));
            juce::Random rnd (77);
            for (int i = 0; i < nmod.getNumSamples(); ++i)
                nmod.setSample (0, i, 0.30f * (rnd.nextFloat() * 2.0f - 1.0f));

            for (int sep = 0; sep < 3; ++sep)
            {
                auto o = runAxis (VocoderEngine::EngBand, sep, 0, 2, 0.0f, nmod, bx);
                std::printf ("   分离度 FB %d (白噪调制)  rms=%.4f\n",
                             sep, rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)));
            }
        }

        /* 分离度（STFT）：交叠变窄、平滑收窄，带间过渡变硬 */
        for (int sep = 0; sep < 3; ++sep)
        {
            auto o = runAxis (VocoderEngine::EngFft, sep, 0, 2, 0.0f, tone, bx);
            std::printf ("   分离度 STFT %d  rms=%.4f  峰度=%.1f\n",
                         sep, rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)), peakiness (bx));
        }

        /* 跟随感：调制 100 ms 通断。跳过前 0.5 s 的预热与起始静音，
           只看稳态起伏 —— 越「利」，段能量越贴边、diff 越大。 */
        auto gated = makeTone (sr, 2.0, 220.0, 0.7, true);
        for (int flw = 0; flw < 3; ++flw)
        {
            auto o = runAxis (VocoderEngine::EngBand, 0, flw, 2, 0.0f, gated, bx);
            auto sg = segments (o, sr);
            std::vector<float> st (sg.begin() + juce::jmin (20, (int) sg.size()), sg.end());
            float mn = 1e9f, mx = 0.0f;
            for (float v : st) { mn = juce::jmin (mn, v); mx = juce::jmax (mx, v); }
            std::printf ("   跟随感 FB %d  稳态起伏=%.1f dB  diff=%.5f\n",
                         flw, 20.0f * std::log10 ((mx + 1e-9f) / (mn + 1e-9f)), meanAbsDiff (st));
        }

        /* 对齐：载波 = 1 kHz 正弦（本轨），调制 = 白噪（侧链）。
           匹配档输出谱 = 调制谱（平）→ 1k 与 4k 不该差太多；
           原样 / 斜坡两档输出 = 正弦 × 包络 → 只剩 1k，4k 塌下去。 */
        auto alignProfile = [&] (int aln, float out[2]) -> float
        {
            VocoderEngine e;
            e.prepare (sr, 512);
            e.setFftSize (1024);
            e.setBandCount (20);
            e.setEngine (0);
            e.setMix (1.0f);
            e.setCarrierType (VocoderEngine::CarExternal);
            e.setCarrierInput (VocoderEngine::SrcInput);
            e.setBandRange (20.0f, 16000.0f);
            e.setAlign (aln);
            std::vector<float> c (1024, 0.0f);
            e.setCurveDb (c.data(), (int) c.size());

            juce::AudioBuffer<float> b  (1, (int) (sr * 2.0));
            juce::AudioBuffer<float> sc (1, (int) (sr * 2.0));
            juce::Random rnd (321);
            for (int i = 0; i < b.getNumSamples(); ++i)
            {
                b.setSample (0, i, 0.30f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                              * 1000.0 * (double) i / sr));
                sc.setSample (0, i, 0.30f * (rnd.nextFloat() * 2.0f - 1.0f));
            }
            e.setModMode (VocoderEngine::ModExternal);
            e.setModSource (VocoderEngine::SrcSidechain);
            processChunked (e, b, &sc, 512);

            out[0] = goertzelDb (b, sr, 1000.0, (int) (sr * 1.2), (int) (sr * 0.6));
            out[1] = goertzelDb (b, sr, 4000.0, (int) (sr * 1.2), (int) (sr * 0.6));
            return rmsOf (b, (int) (sr * 1.2), (int) (sr * 0.6));
        };
        for (int aln = 0; aln < 3; ++aln)
        {
            float p[2] {};
            const float r = alignProfile (aln, p);
            std::printf ("   对齐 STFT %d  rms=%.4f  1k=%+.1f  4k=%+.1f  差=%+.1f dB\n",
                         aln, r, p[0], p[1], p[1] - p[0]);
        }

        /* 对齐（滤波组）：三档谱形本来就该不同（Silky 逐带匹配 / Original 原样），
           但整体电平必须齐 —— 切 Character 时音量不该跳。
           用低电平调制测：0.7 的锯齿已经顶到 1.0，削顶会把大信号压回去，
           读出来的「平」是假的。 */
        auto toneLow = makeTone (sr, 2.0, 220.0, 0.22);
        for (int aln = 0; aln < 3; ++aln)
        {
            auto o = runAxis (VocoderEngine::EngBand, 0, 0, aln, 0.0f, toneLow, bx);
            std::printf ("   对齐 FB %d  rms=%.4f  220=%+.1f  1760=%+.1f\n",
                         aln, rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)),
                         goertzelDb (o, sr, 220.0, (int) (sr * 1.0), (int) (sr * 0.8)),
                         goertzelDb (o, sr, 1760.0, (int) (sr * 1.0), (int) (sr * 0.8)));
        }

        /* 对齐（STFT，普通噪声载波 —— alignProfile 那条外部载波路没跑起来，
           读数不可信，这里用最常规的用法重测一遍电平） */
        for (int aln = 0; aln < 3; ++aln)
        {
            auto o = runAxis (VocoderEngine::EngFft, 0, 0, aln, 0.0f, toneLow, bx);
            std::printf ("   对齐 STFT(噪声载波) %d  rms=%.4f  220=%+.1f  1760=%+.1f\n",
                         aln, rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)),
                         goertzelDb (o, sr, 220.0, (int) (sr * 1.0), (int) (sr * 0.8)),
                         goertzelDb (o, sr, 1760.0, (int) (sr * 1.0), (int) (sr * 0.8)));
        }

        /* 跟随感对电平的影响（Origin 用 Mellow、Nuance 用 Sharp，得单独看这一项） */
        for (int flw = 0; flw < 3; ++flw)
        {
            auto o = runAxis (VocoderEngine::EngBand, 0, flw, 0, 0.0f, toneLow, bx);
            auto p = runAxis (VocoderEngine::EngFft,  0, flw, 2, 0.0f, toneLow, bx);
            std::printf ("   跟随感电平 FB %d=%.4f   STFT %d=%.4f\n", flw,
                         rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)), flw,
                         rmsOf (p, (int) (sr * 1.0), (int) (sr * 0.8)));
        }

        /* 分离度低电平复测（0.7 那次削顶了，读数偏小） */
        for (int sep = 0; sep < 3; ++sep)
        {
            auto o = runAxis (VocoderEngine::EngBand, sep, 0, 2, 0.0f, toneLow, bx);
            auto p = runAxis (VocoderEngine::EngFft,  sep, 0, 2, 0.0f, toneLow, bx);
            std::printf ("   分离度低电平 FB %d=%.4f  STFT %d=%.4f\n", sep,
                         rmsOf (o, (int) (sr * 1.0), (int) (sr * 0.8)), sep,
                         rmsOf (p, (int) (sr * 1.0), (int) (sr * 0.8)));
        }

        /* Character 两端：Origin(0,0,0) 与 Nuance(2,2,2) 的整体电平 */
        {
            auto peakOf = [] (const juce::AudioBuffer<float>& b, int s, int n)
            {
                float m = 0.0f;
                for (int i = s; i < juce::jmin (s + n, b.getNumSamples()); ++i)
                    m = juce::jmax (m, std::abs (b.getSample (0, i)));
                return m;
            };
            auto o1 = runAxis (VocoderEngine::EngBand, 0, 0, 0, 0.0f, toneLow, bx);
            auto o2 = runAxis (VocoderEngine::EngBand, 2, 2, 2, 0.0f, toneLow, bx);
            const int s0 = (int) (sr * 1.0), ln = (int) (sr * 0.8);
            const float r1 = rmsOf (o1, s0, ln),  r2 = rmsOf (o2, s0, ln);
            std::printf ("   Origin(0,0,0)=%.4f 峰=%.3f   Nuance(2,2,2)=%.4f 峰=%.3f"
                         "   Nuance 比 Origin %+.1f dB\n",
                         r1, peakOf (o1, s0, ln), r2, peakOf (o2, s0, ln),
                         20.0f * std::log10 ((r2 + 1e-9f) / (r1 + 1e-9f)));
        }

        /* 切档不该「咔」：连续跑，中途换档，量切点窗口的峰值与最大样本跳变。
           没有淡变时，系数瞬换会让切点冒出一个高过稳态的尖峰。
           判据两条：切点峰值不高于稳态（±1 dB 内算过关），
           且跳变倍数贴近 1 —— 跳变倍数几十倍就是咔嗒。 */
        {
            /* which = 0 切分离度 / 1 切对齐 */
            auto clickTest = [&] (int from, int to, const char* tag, int which = 0,
                                  int eng = VocoderEngine::EngBand)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setBandRange (20.0f, 16000.0f);
                e.setGateDb (-90.0f);
                e.setSeparation (which == 0 ? from : 0);
                e.setAlign (which == 0 ? 2 : from);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());

                /* 载波和调制都用同一条 220 Hz 正弦：输出接近正弦，
                   波形本身很平滑，系数瞬换造成的那一下断裂在 |Δ| 上藏不住。
                   （白噪载波不行 —— 它的 |Δ| 本来就大，把瞬态淹了） */
                const int n = (int) (sr * 2.4);
                juce::AudioBuffer<float> in  (1, n);
                juce::AudioBuffer<float> scIn (1, n);
                for (int i = 0; i < n; ++i)
                {
                    const float v = 0.35f * (float) std::sin (2.0 * juce::MathConstants<double>::pi
                                                              * 220.0 * (double) i / sr);
                    in.setSample (0, i, v);
                    scIn.setSample (0, i, v);
                }
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setModMode (VocoderEngine::ModExternal);
                e.setModSource (VocoderEngine::SrcSidechain);

                juce::AudioBuffer<float> out (1, n);
                const int blk = 512;
                juce::AudioBuffer<float> tmp (1, blk), scTmp (1, blk);
                const int cutAt = (int) (sr * 1.2);
                bool done = false;

                for (int pos = 0; pos < n; pos += blk)
                {
                    const int len = juce::jmin (blk, n - pos);
                    if (! done && pos >= cutAt)
                    {
                        if (which == 0) e.setSeparation (to);
                        else            e.setAlign (to);
                        done = true;
                    }
                    tmp.clear(); scTmp.clear();
                    tmp.copyFrom (0, 0, in,   0, pos, len);
                    scTmp.copyFrom (0, 0, scIn, 0, pos, len);
                    e.process (tmp, &scTmp);
                    out.copyFrom (0, pos, tmp, 0, 0, len);
                }

                auto stats = [&] (int a, int b2, float& pk, float& df, int* at = nullptr)
                {
                    pk = 0.0f; df = 0.0f;
                    for (int i = juce::jmax (1, a); i < juce::jmin (b2, n); ++i)
                    {
                        const float v = std::abs (out.getSample (0, i));
                        if (v > pk) { pk = v; if (at) *at = i - cutAt; }
                        df = juce::jmax (df, std::abs (out.getSample (0, i)
                                                     - out.getSample (0, i - 1)));
                    }
                };

                float pkS = 0.0f, dfS = 0.0f, pkC = 0.0f, dfC = 0.0f, pkA = 0.0f, dfA = 0.0f;
                int atC = 0;
                stats (cutAt - (int) (sr * 0.4), cutAt - 64, pkS, dfS);        /* 切前稳态 */
                stats (cutAt - 64, cutAt + (int) (sr * 0.012), pkC, dfC, &atC); /* 只覆盖淡出+淡入 9.5 ms */
                stats (cutAt + (int) (sr * 0.5), cutAt + (int) (sr * 0.9), pkA, dfA);  /* 切后稳态 */
                std::printf ("   切档 %-6s %d→%d  峰值 前=%.3f 切点=%.3f 后=%.3f"
                             "（切点比新档 %+.1f dB，峰在 %+.1f ms）  跳变 前=%.4f 切点=%.4f 后=%.4f（%.1fx 于新档）\n",
                             tag, from, to, pkS, pkC, pkA,
                             20.0f * std::log10 ((pkC + 1e-9f) / (pkA + 1e-9f)),
                             (float) atC * 1000.0f / (float) sr,
                             dfS, dfC, dfA, dfC / (dfA + 1e-9f));
            };
            clickTest (0, 2, "跳两档");
            clickTest (2, 0, "退回");
            clickTest (0, 1, "一档");
            clickTest (2, 0, "对齐退回", 1);
            clickTest (0, 2, "对齐跳满", 1);
            clickTest (2, 0, "对齐STFT", 1, VocoderEngine::EngFft);
            clickTest (2, 0, "分离STFT", 0, VocoderEngine::EngFft);
        }

        /* ===== 0 dBFS 输入下的输出电平 =====
           用户问：现在大部分电平，0 dB 输入的输出是多少。
           输入取峰值 1.0 的锯齿（rms ≈ −8.3 dBFS，模拟一条贴满刻度的轨），
           噪声载波，量稳态 rms / 峰值，全部转 dBFS。
           引擎里有电平锚定（湿声收敛到调制电平 −0.75 dB，限幅 −12…+12 dB），
           所以正常情况下输出应该跟着输入走、只差 0.75 dB —— 这里验证它是否
           真的做到了，以及软膝（0.85 起）会不会把峰值折回来。 */
        {
            auto dbOf = [] (double v)
            {
                return 20.0 * std::log10 (juce::jmax (1.0e-9, v));
            };

            std::printf ("0 dBFS 输入的电平\n");

            auto levelTest = [&] (int eng, int sep, int flw, int aln,
                                  const char* tag, double amp)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setEngine (eng);
                e.setMix (1.0f);
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setBandRange (20.0f, 16000.0f);
                e.setGateDb (-90.0f);
                e.setSeparation (sep);
                e.setFollow (flw);
                e.setAlign (aln);
                std::vector<float> c (1024, 0.0f);
                e.setCurveDb (c.data(), (int) c.size());

                const int n  = (int) (sr * 3.0);
                const int st = (int) (sr * 1.0), len = (int) (sr * 1.6);
                const auto raw = makeTone (sr, 3.0, 220.0, amp);

                double pkIn = 0.0;
                for (int i = st; i < st + len; ++i)
                    pkIn = juce::jmax (pkIn, (double) std::abs (raw.getSample (0, i)));

                auto in = raw;
                processChunked (e, in, nullptr, 512);

                const float r = rmsOf (in, st, len);
                float pk = 0.0f;
                for (int i = st; i < st + len; ++i)
                    pk = juce::jmax (pk, std::abs (in.getSample (0, i)));

                std::printf ("   %-12s in rms=%+6.1f 峰=%+6.1f  →  out rms=%+6.1f  峰=%+6.1f dBFS%s\n",
                             tag, dbOf (rmsOf (raw, st, len)), dbOf (pkIn),
                             dbOf (r), dbOf (pk), (pk > 0.985f ? "  [软膝]" : ""));
            };

            /* amp 0.667 ⇒ 峰值正好 1.0（0 dBFS），rms −5.9 dBFS */
            levelTest (VocoderEngine::EngFft,  0, 0, 2, "STFT Silky",  0.667);
            levelTest (VocoderEngine::EngBand, 0, 0, 2, "FB Cohesive", 0.667);
            levelTest (VocoderEngine::EngFft,  0, 0, 0, "STFT Origin", 0.667);
            levelTest (VocoderEngine::EngFft,  2, 2, 2, "STFT Nuance", 0.667);
            levelTest (VocoderEngine::EngBand, 0, 0, 0, "FB Origin",   0.667);
            levelTest (VocoderEngine::EngBand, 2, 2, 2, "FB Nuance",   0.667);

            /* 线性区对照：同样的波形降到 1/3，看输出是不是也等比降 9.5 dB。
               如果是，说明上面那一组没被软膝或锚定限幅吃掉；
               如果低电平掉得更少，说明 0 dB 那组被压了。 */
            std::printf ("   -- 低电平对照（同样波形 ×1/3）--\n");
            levelTest (VocoderEngine::EngFft,  0, 0, 2, "STFT Silky",  0.222);
            levelTest (VocoderEngine::EngBand, 0, 0, 2, "FB Cohesive", 0.222);
            levelTest (VocoderEngine::EngFft,  0, 0, 0, "STFT Origin", 0.222);
            levelTest (VocoderEngine::EngBand, 0, 0, 0, "FB Origin",   0.222);
        }
    }

    /* =====================================================================
       AH 同源精简（lean）—— 电平与生效条件
       双边 Internal 时载波=调制=本轨输入；开精简后只淡出全局电平锚定
       （Enhance 校准 / 共振峰搬移是全局效果层，lean 一律不碰），
       输出应更贴近输入（恒等），电平不掉不飘。
       另外验两件事：非同源时开关不该生效；反复切换不能吐咔哒。
       ===================================================================== */
    {
        auto runLean = [&](bool lean, bool bothInternal, bool fft,
                           float* outPtr = nullptr, juce::AudioBuffer<float>* outBuf = nullptr)
        {
            VocoderEngine e;
            e.prepare (sr, 512);
            e.setEngine (fft ? VocoderEngine::EngFft : VocoderEngine::EngBand);
            e.setFftSize (1024);
            e.setBandCount (20);
            e.setMix (1.0f);
            e.setBandRange (80.0f, 12000.0f);
            e.setLean (lean);

            if (bothInternal)
            {
                /* 载波 Internal = External 档 + 本轨输入；调制 Internal = 外源 + 本轨 */
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setModMode (VocoderEngine::ModExternal);
                e.setModSource (VocoderEngine::SrcInput);
            }
            else
            {
                /* 载波 Noise —— 非同源，开关应当完全不生效 */
                e.setCarrierType (VocoderEngine::CarNoise);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setModMode (VocoderEngine::ModExternal);
                e.setModSource (VocoderEngine::SrcInput);
            }

            auto buf = makeTone (sr, 2.0, 220.0, 0.25);
            processChunked (e, buf, nullptr, 512);
            const int st = (int) (sr * 0.5);
            const int len = (int) (sr * 1.0);
            if (outPtr) *outPtr = rmsOf (buf, st, len);
            if (outBuf) *outBuf = buf;
            return rmsOf (buf, st, len);
        };

        float inRms = 0.0f;
        {
            auto raw = makeTone (sr, 2.0, 220.0, 0.25);
            inRms = rmsOf (raw, (int) (sr * 0.5), (int) (sr * 1.0));
        }
        const float fbOff  = runLean (false, true, false);
        const float fbOn   = runLean (true,  true, false);
        const float noiseOff = runLean (false, false, false);
        const float noiseOn  = runLean (true,  false, false);
        const float fftOff = runLean (false, true, true);
        const float fftOn  = runLean (true,  true, true);

        std::printf ("AH 同源精简   输入 rms=%.5f\n", inRms);
        std::printf ("   FB  正常=%.5f 精简=%.5f （差 %+5.2f dB，应≈0 或略升）\n",
                     fbOff, fbOn, 20.0 * std::log10 (fbOn / juce::jmax (1.0e-9f, fbOff)));
        std::printf ("   噪声关/开=%.5f/%.5f（非同源，开关应无作用，差 %+5.2f dB）\n",
                     noiseOff, noiseOn,
                     20.0 * std::log10 (noiseOn / juce::jmax (1.0e-9f, noiseOff)));
        std::printf ("   STFT 关/开=%.5f/%.5f（spectrum 不提供精简，应无作用，差 %+5.2f dB）\n",
                     fftOff, fftOn, 20.0 * std::log10 (fftOn / juce::jmax (1.0e-9f, fftOff)));

        /* 切换连续性：同一引擎中途把 lean 打开，检查切换点附近有没有突变。
           用分段 rms 的相邻最大跳变衡量 —— 平滑时应该远小于稳态电平。 */
        {
            VocoderEngine e;
            e.prepare (sr, 512);
            e.setEngine (VocoderEngine::EngBand);
            e.setFftSize (1024);
            e.setBandCount (20);
            e.setMix (1.0f);
            e.setBandRange (80.0f, 12000.0f);
            e.setCarrierType (VocoderEngine::CarExternal);
            e.setCarrierInput (VocoderEngine::SrcInput);
            e.setModMode (VocoderEngine::ModExternal);
            e.setModSource (VocoderEngine::SrcInput);
            e.setLean (false);

            auto buf = makeTone (sr, 2.0, 220.0, 0.25);
            const int sw = (int) (sr * 1.0);
            bool toggled = false;
            const int chunk = 512;
            for (int i = 0; i < buf.getNumSamples(); i += chunk)
            {
                const int n = juce::jmin (chunk, buf.getNumSamples() - i);
                juce::AudioBuffer<float> slice (1, n);
                for (int j = 0; j < n; ++j)
                    slice.setSample (0, j, buf.getSample (0, i + j));
                e.process (slice, nullptr);
                for (int j = 0; j < n; ++j)
                    buf.setSample (0, i + j, slice.getSample (0, j));
                if (!toggled && i + chunk >= sw) { e.setLean (true); toggled = true; }
            }

            const auto jumpOf = [&](const juce::AudioBuffer<float>& b)
            {
                const auto segs = segments (b, sr, 0.010);
                double mx = 0.0;
                for (size_t k = 1; k < segs.size(); ++k)
                    mx = juce::jmax (mx, (double) std::abs (segs[k] - segs[k - 1]));
                return mx;
            };
            /* 基线：一路完全不切换的同源渲染，波形本身的段间起伏有多大 */
            juce::AudioBuffer<float> steady;
            runLean (false, true, false, nullptr, &steady);
            const double baseJump = jumpOf (steady);
            const double swJump = jumpOf (buf);
            std::printf ("   切换跳变 相邻10ms段最大差=%.5f | 不切换基线=%.5f（两者接近即无咔哒）\n",
                         swJump, baseJump);
        }

        /* 关键回归：lean 只淡出电平锚定，不能再抹掉 Enhance 校准 / 共振峰搬移。
           开这两层后，lean 开/关的「带能量形状」（减去整体均值也就是去掉增益差）
           应当基本一致；若形状差很大，说明佐料又被 lean 淡出了。 */
        {
            auto renderFx = [&](bool lean, bool withFx)
            {
                VocoderEngine e;
                e.prepare (sr, 512);
                e.setEngine (VocoderEngine::EngBand);
                e.setFftSize (1024);
                e.setBandCount (20);
                e.setMix (1.0f);
                e.setBandRange (80.0f, 12000.0f);
                e.setCarrierType (VocoderEngine::CarExternal);
                e.setCarrierInput (VocoderEngine::SrcInput);
                e.setModMode (VocoderEngine::ModExternal);
                e.setModSource (VocoderEngine::SrcInput);
                e.setCarrierEnhance (withFx);
                e.setFormantSt (withFx ? 5.0f : 0.0f);
                e.setLean (lean);

                auto buf = makeTone (sr, 2.0, 220.0, 0.25);
                processChunked (e, buf, nullptr, 512);
                float bands[20];
                bandEnergyDb (buf, sr, bands);
                return std::vector<float> (bands, bands + 20);
            };

            const auto shapeDiff = [](const std::vector<float>& a, const std::vector<float>& b)
            {
                double ma = 0.0, mb = 0.0;
                for (int i = 0; i < 20; ++i) { ma += a[i]; mb += b[i]; }
                ma /= 20.0; mb /= 20.0;
                double err = 0.0;
                for (int i = 0; i < 20; ++i)
                    err += std::abs ((a[i] - ma) - (b[i] - mb));
                return err / 20.0;
            };
            /* 对照：不开佐料时 lean 开/关的形状差（只有电平锚定，理论最小） */
            const double base = shapeDiff (renderFx (false, false), renderFx (true, false));
            /* 开佐料后：若 lean 仍抹佐料，形状差会明显大于 baseline */
            const double withFx = shapeDiff (renderFx (false, true), renderFx (true, true));
            std::printf ("   FX 保留 lean开/关形状差：无佐料=%.3f dB | 开Enhance+formant+5=%.3f dB（差全来自电平锚定；lean 全关时两者→0，佐料未被抹）\n",
                         base, withFx);
        }
    }

    /* ───────────── 清音源 Noise / Mod 电平验证 ───────────── */
    {
        std::printf ("\n=== 清音源 Noise/Mod 电平验证 ===\n");
        const double sr = 48000.0;
        /* 摩擦音素材：高频噪声门控，能稳定触发清音检测；载波用低频锯齿 */
        Rig rig;
        rig.engine = 1; rig.nBands = 20;
        rig.carrier = 1; rig.carIn = 0;          /* 外源载波 = 本轨 */
        rig.modMode = 0; rig.modSrc = 0;
        rig.unvAmt = 100.0f; rig.unvDep = 100.0f; rig.unvSens = 50.0f; rig.unvSpd = 10.0f;

        auto src = makeTone (sr, 3.0, 180.0, 0.7);
        /* 加一点高频毛刺让平坦度检测判定为清音（近似摩擦音） */
        for (int i = 0; i < src.getNumSamples(); ++i)
        {
            const float s = src.getSample (0, i);
            src.setSample (0, i, s * 0.5f + 0.35f * std::sin (i * 2.399963));
        }

        float bandsBuf[20] { 0.0f };
        rig.unvSrc = 1;  /* Mod（原行为）*/
        auto outMod  = renderRig (rig, juce::AudioBuffer<float> (src), nullptr, sr, bandsBuf);
        rig.unvSrc = 0;  /* Noise（新默认）*/
        auto outNoise = renderRig (rig, juce::AudioBuffer<float> (src), nullptr, sr, bandsBuf);

        rig.unvAmt = 0.0f;  /* 清音关闭，纯声码基准 */
        auto outOff  = renderRig (rig, juce::AudioBuffer<float> (src), nullptr, sr, bandsBuf);

        const float inRms     = rmsOf (src, (int) (sr * 0.5), (int) (sr * 2.0));
        const float rmsMod    = rmsOf (outMod,  (int) (sr * 0.5), (int) (sr * 2.0));
        const float rmsNoise  = rmsOf (outNoise,(int) (sr * 0.5), (int) (sr * 2.0));
        const float rmsOff    = rmsOf (outOff,  (int) (sr * 0.5), (int) (sr * 2.0));
        const auto  db = [](float a, float b){ return 20.0 * std::log10 ((double) a / (double) b); };

        std::printf ("   输入 RMS=%.5f | 声码基准=%.5f | Mod 源=%.5f | Noise 源=%.5f\n",
                     inRms, rmsOff, rmsMod, rmsNoise);
        std::printf ("   Noise vs Mod 差=%+.2f dB（目标 |差|<1.5 dB）\n", db (rmsNoise, rmsMod));
        std::printf ("   Noise vs 声码基准 差=%+.2f dB | 峰值 %s 1.0（不爆响）\n",
                     db (rmsNoise, rmsOff),
                     outNoise.getMagnitude (0, 0, outNoise.getNumSamples()) <= 1.0f ? "≤" : ">");

        /* 切换咔哒：渲染中途从 Mod 切到 Noise，比较段间跳变与不切换基线 */
        {
            VocoderEngine e; e.prepare (sr, 512);
            e.setEngine (1); e.setBandCount (20);
            e.setCarrierType (1); e.setCarrierInput (0);
            e.setModMode (0); e.setModSource (0);
            e.setMix (1.0f);
            e.setUnvoicedAmount (1.0f); e.setUnvoicedDepth (1.0f);
            e.setUnvoicedSens (0.5f); e.setUnvoicedSpeed (0.1f);
            juce::AudioBuffer<float> buf (src);
            const int sw = (int) (sr * 1.5);
            bool toggled = false;
            e.setUnvoicedSource (1);
            for (int i = 0; i < buf.getNumSamples(); i += 512)
            {
                const int n = juce::jmin (512, buf.getNumSamples() - i);
                juce::AudioBuffer<float> slice (1, n);
                for (int j = 0; j < n; ++j) slice.setSample (0, j, buf.getSample (0, i + j));
                e.process (slice, nullptr);
                for (int j = 0; j < n; ++j) buf.setSample (0, i + j, slice.getSample (0, j));
                if (!toggled && i + 512 >= sw) { e.setUnvoicedSource (0); toggled = true; }
            }
            const auto jumpOf = [&](const juce::AudioBuffer<float>& b)
            {
                const auto segs = segments (b, sr, 0.010);
                double mx = 0.0;
                for (size_t k = 1; k < segs.size(); ++k)
                    mx = juce::jmax (mx, (double) std::abs (segs[k] - segs[k - 1]));
                return mx;
            };
            juce::AudioBuffer<float> steady (src);
            VocoderEngine e2; e2.prepare (sr, 512);
            e2.setEngine (1); e2.setBandCount (20);
            e2.setCarrierType (1); e2.setCarrierInput (0);
            e2.setModMode (0); e2.setModSource (0); e2.setMix (1.0f);
            e2.setUnvoicedAmount (1.0f); e2.setUnvoicedDepth (1.0f);
            e2.setUnvoicedSens (0.5f); e2.setUnvoicedSpeed (0.1f);
            e2.setUnvoicedSource (0);
            processChunked (e2, steady, nullptr, 512);
            std::printf ("   切源跳变=%.5f | 不切换基线=%.5f（接近即无咔哒）\n",
                         jumpOf (buf), jumpOf (steady));
        }
    }

    return 0;
}
