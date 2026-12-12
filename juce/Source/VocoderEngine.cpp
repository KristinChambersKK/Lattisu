#include "VocoderEngine.h"

namespace
{
    /* Hann 分析 + Hann 合成 + 75% 重叠，理论上稳态 OLA 增益是 Σw² = 1.5，
       归一该是 2/3。但实测（AE 恒等场景，512…4096 全一样）湿声比干声低 2.0 dB ——
       JUCE 的 real-only 正逆变换往返并不等于 1。这里把那个 0.794 补回来：
       2/3 × 10^(2/20) = 0.8393。改了它必须重跑 AE，恒等应为 0 dB。 */
    constexpr float  kOverlapNorm = 0.8393f;
    /* 白噪载波的电平基准：rng 出来是 ±1 均匀分布，RMS ≈ 0.577 (–4.8 dBFS)，
       比正常素材（干声 RMS 0.15 左右）高 11 dB 多。以前直接拿它当载波，
       Solo 监听时必然爆炸，正常通路也被这个虚高的载波电平推着走。
       乘 0.25 之后 RMS ≈ 0.144，和干声对齐。 */
    constexpr float  kNoiseTrim   = 0.25f;
    /* 输出软膝：|x| 低于 kSoftKnee 完全线性；之上用 tanh 平滑压到 < 1.0。
       1.0 处增益约 0.75，渐进不硬切，听不出「限幅器」的存在感。 */
    constexpr float  kSoftKnee    = 0.85f;
    constexpr float  kHannSumNorm = 0.5f;          /* 加法合成：75% overlap 下 Σhann = 2 */
    constexpr int    kLutSize     = 4096;
    constexpr double kTwoPi       = 6.283185307179586476925286766559;

    /* 频段分布：归一化位置 u∈[0,1] ↔ 频率 f∈[lo,hi]。
       mode 0=Log(等比) 1=Linear(等 Hz) 2=Mel(听觉刻度)
             3=Offset(log 带频率偏移) 4=Power(u²，低频松高频密)。
       0/1 两条和旧代码逐位同式，默认档声音不动。 */
    inline double spacingFreq (int mode, double u, double lo, double hi)
    {
        u = juce::jlimit (0.0, 1.0, u);
        if (mode == 1) return lo + (hi - lo) * u;
        if (mode == 2)
        {
            constexpr double A = 2595.0, f0 = 700.0;
            const double m0 = A * std::log10 (1.0 + lo / f0);
            const double m1 = A * std::log10 (1.0 + hi / f0);
            return f0 * (std::pow (10.0, (m0 + (m1 - m0) * u) / A) - 1.0);
        }
        if (mode == 3)
        {
            constexpr double C = 120.0;
            return (lo + C) * std::pow ((hi + C) / (lo + C), u) - C;
        }
        if (mode == 4)
            return lo + (hi - lo) * u * u;
        return lo * std::pow (hi / lo, u);   // 0 = Log
    }

    inline double spacingUnit (int mode, double f, double lo, double hi)
    {
        if (mode == 1) return (f - lo) / (hi - lo);
        if (mode == 2)
        {
            constexpr double A = 2595.0, f0 = 700.0;
            const double m0 = A * std::log10 (1.0 + lo / f0);
            const double m1 = A * std::log10 (1.0 + hi / f0);
            return (A * std::log10 (1.0 + juce::jmax (0.0, f) / f0) - m0) / (m1 - m0);
        }
        if (mode == 3)
        {
            constexpr double C = 120.0;
            return std::log ((f + C) / (lo + C)) / std::log ((hi + C) / (lo + C));
        }
        if (mode == 4)
            return std::sqrt (juce::jmax (0.0, (f - lo) / (hi - lo)));
        return std::log (juce::jmax (f, lo) / lo) / std::log (hi / lo);  // 0 = Log
    }

    /* 正弦查表 + 线性插值；ph 已归一化到 [0, 2π) */
    inline float lutSin (const std::vector<float>& lut, double ph)
    {
        const double u = ph * (double) kLutSize / kTwoPi;
        const int i = (int) u;
        const float f = (float) (u - (double) i);
        const int i0 = i & (kLutSize - 1);
        return lut[(size_t) i0] + f * (lut[(size_t) (i0 + 1)] - lut[(size_t) i0]);
    }

    inline double wrapTwoPi (double ph)
    {
        ph = std::fmod (ph, kTwoPi);
        return ph < 0.0 ? ph + kTwoPi : ph;
    }

    /* Depth 在对数域插值：full 是该带「完全声码化」时的增益，d 是 0…1。
       d = 0 ⇒ 1（载波原样），d = 1 ⇒ full，两端和线性版完全一致。
       为什么不能用 1 + (full−1)·d：调制侧没内容、载波侧有内容的带，full ≈ 0，
       线性插值到 75 % 还剩 1 + (0−1)·0.75 = 0.25 —— 也就是说那根带一直在漏
       四分之一的载波，嘶声直到 99 % 都还在，最后 1 % 突然干净。
       实测总电平从 0 % 到 100 % 要掉 22 dB，整段旋钮的作用都挤在顶端。
       dB 域插值 + −60 dB 地板：衰减按旋钮均匀分摊，0 % 到 100 % 是一条顺滑的线。 */
    inline float depthGain (float full, float d)
    {
        /* 地板给到 −90 dB：空带在 100 % 时是 3e-5 的残余（听不见），
           而 75 % 时是 −67 dB —— 噪底随旋钮一起浮上来，是「浅一点」的自然表现。
           地板如果只给 −60，满深度时静音段还能测出 0.0018 的泄漏。 */
        const float l = juce::jlimit (-90.0f, 18.0f,
                                      20.0f * std::log10 (juce::jmax (1.0e-9f, full)));
        return juce::Decibels::decibelsToGain (l * d);
    }
}

VocoderEngine::VocoderEngine()
{
    for (auto& g : bandGainDb)
        g.store (0.0f);
}

void VocoderEngine::prepare (double newSampleRate, int maximumBlockSize)
{
    juce::ignoreUnused (maximumBlockSize);
    sr = newSampleRate > 0 ? newSampleRate : 48000.0;

    for (int i = 0; i < 6; ++i)
        if (fftBank[i] == nullptr)
            fftBank[i] = std::make_unique<juce::dsp::FFT> (7 + i);   /* 128 … 4096 */

    const int halfPlus = kMaxFft / 2 + 1;

    modFft.assign (2 * kMaxFft, 0.0f);
    carFft.assign (2 * kMaxFft, 0.0f);
    scale.assign (kMaxFft + 1, 0.0f);
    frozenEnvP.assign (halfPlus, 0.0f);
    magA.assign (halfPlus, 0.0f);
    magB.assign (halfPlus, 0.0f);
    envA.assign (halfPlus, 0.0f);
    envB.assign (halfPlus, 0.0f);
    powEnvA.assign (halfPlus, 0.0f);
    powEnvB.assign (halfPlus, 0.0f);
    envPModA.assign (halfPlus, 0.0f);
    envPModB.assign (halfPlus, 0.0f);
    carMag.assign (halfPlus, 0.0f);
    envC[0].assign (halfPlus, 0.0f);
    envC[1].assign (halfPlus, 0.0f);
    carBandPow.assign (halfPlus, 0.0f);
    monoMag.assign (halfPlus, 0.0f);
    smLo.assign (halfPlus, 0);
    smHi.assign (halfPlus, 0);
    cum.assign (halfPlus + 1, 0.0f);
    window.assign (kMaxFft, 0.0f);
    binBand.assign (halfPlus, 0);
    binFrac.assign (halfPlus, 0.0f);
    binB0.assign (halfPlus, 0);
    binB1.assign (halfPlus, 0);
    binMask.assign (halfPlus, 1.0f);
    binW0.assign (halfPlus, 1.0f);
    binW1.assign (halfPlus, 0.0f);
    binFreqG.assign (halfPlus, 1.0f);
    calModAvg.assign (halfPlus, 0.0f);
    calCarAvg.assign (halfPlus, 0.0f);
    calG.assign (halfPlus, 1.0f);
    calRel.assign (halfPlus, 1.0f);
    binBase.assign (halfPlus, 0.0f);
    formEnv.assign (halfPlus + 1, 0.0f);
    formGain.assign (halfPlus, 1.0f);
    bandWsum.assign (kMaxBands, 1.0f);
    bandCnt.assign (kMaxBands, 1);
    bandGainLin.assign (kMaxBands, 1.0f);
    lfoMul.assign (kMaxBands, 1.0f);
    binMeterP.assign (kMaxMeterCols, 0.0f);
    binMeterDb.assign (kMaxMeterCols, -90.0f);
    binMeterRaw.assign (kMaxMeterCols, 0.0f);
    curveStage.assign (kMaxCurve, 0.0f);
    curveDb.assign (kMaxCurve, 0.0f);
    binCurveDb.assign (halfPlus, 0.0f);
    binTiltW.assign (halfPlus, 0.0f);
    binGainLin.assign (halfPlus, 1.0f);
    curveCount = 0;
    peaks.reserve (2048);

    sinLut.assign (kLutSize + 1, 0.0f);
    for (int i = 0; i <= kLutSize; ++i)
        sinLut[(size_t) i] = (float) std::sin (kTwoPi * (double) i / (double) kLutSize);

    for (auto& c : chan)
    {
        c.modRing.assign (kMaxFft, 0.0f);
        c.carRing.assign (kMaxFft, 0.0f);
        c.ola.assign (kMaxFft, 0.0f);
        c.ringWrite = 0;
        c.olaRead = 0;
    }

    juce::dsp::ProcessSpec spec { sr, 512, 2 };
    for (auto& f : modHP) { f.prepare (spec); f.setType (juce::dsp::StateVariableTPTFilterType::highpass); }
    for (auto& f : modLP) { f.prepare (spec); f.setType (juce::dsp::StateVariableTPTFilterType::lowpass); }
    for (auto& f : carHP) { f.prepare (spec); f.setType (juce::dsp::StateVariableTPTFilterType::highpass); }
    for (auto& f : carLP) { f.prepare (spec); f.setType (juce::dsp::StateVariableTPTFilterType::lowpass); }
    for (auto& f : unvHP)
    {
        f.prepare (spec);
        f.setType (juce::dsp::StateVariableTPTFilterType::highpass);
        f.setCutoffFrequency (unvHpHz);
        f.setResonance (0.707f);
    }
    for (auto& f : unvNzHP)
    {
        f.prepare (spec);
        f.setType (juce::dsp::StateVariableTPTFilterType::highpass);
        f.setCutoffFrequency (unvHpHz);
        f.setResonance (0.707f);
    }
    filterDirty.store (true);

    hopCounter = 0;
    lfoPhase = 0.0f;

    for (int b = 0; b < kMaxBands; ++b)
    {
        bdGain[b] = 1.0f;
        bdCarNorm[b] = 1.0f;
        bdFormG[b] = 1.0f;
    }
    for (int ch = 0; ch < 2; ++ch)
    {
        dryLine[ch].assign (kLineLen, 0.0f);
        modLine[ch].assign (kLineLen, 0.0f);
        carLine[ch].assign (kLineLen, 0.0f);
        for (int b = 0; b < kMaxBands; ++b)
            bdCarMs[ch][b] = 0.0f;
    }
    dryW = 0;
    bdMsC = 1.0f - std::exp (-1.0f / juce::jmax (1.0, sr * 0.05));

    /* 切档淡变：出 2.5 ms / 入 7 ms。
       出得快是为了不让人觉得「断了一拍」，入得稍慢一点，
       好让清过积分器的带通把裙边重新建立起来，不会在复原瞬间又顶一下。 */
    bdXStepOut = 1.0f / (float) juce::jmax (1.0, sr * 0.0025);
    bdXStepIn  = 1.0f / (float) juce::jmax (1.0, sr * 0.0070);
    /* STFT 换比值只能在 hop 边界，淡出得跨过一个 hop（512/48k ≈ 10.7 ms），
       否则淡回时比值才换，又是一下。取 12 ms 留点余量。 */
    bdXStepOutFft = 1.0f / (float) juce::jmax (1.0, sr * 0.0120);


    rebuild();
    rebuildBands();
    updateBandControl (bdBands);
    reset();
}

void VocoderEngine::reset()
{
    for (auto& c : chan)
    {
        std::fill (c.modRing.begin(), c.modRing.end(), 0.0f);
        std::fill (c.carRing.begin(), c.carRing.end(), 0.0f);
        std::fill (c.ola.begin(), c.ola.end(), 0.0f);
        c.ringWrite = 0;
        c.olaRead = 0;
    }

    std::fill (frozenEnvP.begin(), frozenEnvP.end(), 0.0f);
    std::fill (envA.begin(), envA.end(), 0.0f);
    std::fill (envB.begin(), envB.end(), 0.0f);
    std::fill (powEnvA.begin(), powEnvA.end(), 0.0f);
    std::fill (powEnvB.begin(), powEnvB.end(), 0.0f);
    std::fill (envPModA.begin(), envPModA.end(), 0.0f);
    std::fill (envPModB.begin(), envPModB.end(), 0.0f);
    std::fill (calModAvg.begin(), calModAvg.end(), 0.0f);
    std::fill (calCarAvg.begin(), calCarAvg.end(), 0.0f);
    std::fill (calG.begin(), calG.end(), 1.0f);
    std::fill (calRel.begin(), calRel.end(), 1.0f);
    calPrimed = false;

    std::fill (bdCalModMs, bdCalModMs + kMaxBands, 0.0f);
    std::fill (bdCalCarMs, bdCalCarMs + kMaxBands, 0.0f);
    std::fill (bdCalRel, bdCalRel + kMaxBands, 1.0f);
    bdCalPrimed = false;

    for (auto& p : partials)
        p = Partial {};

    for (auto& f : modHP) f.reset();
    for (auto& f : modLP) f.reset();
    for (auto& f : carHP) f.reset();
    for (auto& f : carLP) f.reset();
    for (int ch = 0; ch < 2; ++ch)
    {
        carTiltLp[ch] = 0.0f;
        modTiltLp[ch] = 0.0f;
        for (int q = 0; q < 7; ++q) pinkZ[ch][q] = 0.0f;
        brownZ[ch] = blueZ[ch] = gritZ[ch] = gritLp[ch] = 0.0f;
        waterZ[ch][0] = waterZ[ch][1] = 0.0f;
        waterPh[ch] = (float) ch * 1.9f;
    }
    for (auto& f : unvHP) f.reset();
    for (auto& f : unvNzHP) f.reset();
    tiltLp[0] = tiltLp[1] = 0.0f;

    /* 滤波组的积分器与包络也一并清掉，否则切引擎 / 复位会带出旧尾巴 */
    for (int ch = 0; ch < 2; ++ch)
        for (int b = 0; b < kMaxBands; ++b)
        {
            for (int s = 0; s < kMaxStages; ++s)
            {
                bdMZ1[ch][s][b] = bdMZ2[ch][s][b] = 0.0f;
                bdCZ1[ch][s][b] = bdCZ2[ch][s][b] = 0.0f;
            }
            bdEnv[ch][b] = 0.0f;
            bdEnvRef[ch][b] = 0.0f;
        }

    bdXF = 0;
    bdXFG = 1.0f;
    bdDirty = false;
    bdAlnMk = bdAlnMkNext = 1.0f;
    alnMkFftT = alnMkFftNext = 1.0f;
    bdAlnLast = -1;
    alnActive = alnAxis.load();

    for (int ch = 0; ch < 2; ++ch)
    {
        if (! dryLine[ch].empty())
        {
            std::fill (dryLine[ch].begin(), dryLine[ch].end(), 0.0f);
            std::fill (modLine[ch].begin(), modLine[ch].end(), 0.0f);
            std::fill (carLine[ch].begin(), carLine[ch].end(), 0.0f);
        }
        for (int b = 0; b < kMaxBands; ++b)
            bdCarMs[ch][b] = 0.0f;
    }
    for (int b = 0; b < kMaxBands; ++b)
    {
        bdCarNorm[b] = 1.0f;
        bdFormG[b] = 1.0f;
        bdModMs[b] = 0.0f;
        bdEnvMs[0][b] = bdEnvMs[1][b] = 0.0f;
        bandMeterP[b] = 0.0f;
        bandMeterDb[b] = -90.0f;
        bdEnvRef[0][b] = bdEnvRef[1][b] = 0.0f;
        bdGate[b] = 1.0f;
        bdGateAcc[b] = 0.0f;
    }

    for (int c = 0; c < kMaxMeterCols; ++c)
    {
        binMeterP[(size_t) c] = 0.0f;
        binMeterDb[(size_t) c] = -90.0f;
    }
    binMeterN = 0;
    meterToBin = false;

    hopCounter = 0;
    dryW = 0;
    trFast = trSlow = 0.0f;
    sineTransGain = 1.0f;
    unvDetect = 0.0f;
    unvMatch = 1.0f;
    unvNzMatch = 1.0f;
    levelAnchorG = 1.0f;
    /* 精简量归零：从 1 直接淡出会「咔」，从 0 淡入听不见；切引擎正是这种时机。 */
    leanMix = 0.0f;
    vintLp[0] = vintLp[1] = 0.0f;
}

void VocoderEngine::setEngine (int e) { engine.store (juce::jlimit (0, 1, e)); }

void VocoderEngine::setFftSize (int n)
{
    /* 每块都会推一次：值没变就别挂 rebuild，否则每块重建整张映射表，
       冻结存的包络也会被反复清零 */
    n = juce::jlimit (128, kMaxFft, n);
    if (n != fftSize)
        pendingFft.store (n);
}

void VocoderEngine::setBandCount (int n)
{
    n = juce::jlimit (1, kMaxBands, n);
    if (n != bandCount.load())
    {
        bandCount.store (n);
        pendingBands.store (1);
    }
}

void VocoderEngine::setBandGainDb (int band, float db)
{
    if (juce::isPositiveAndBelow (band, kMaxBands))
        bandGainDb[band].store (juce::jlimit (-60.0f, 6.0f, db));
}

/* 消息线程写：先拷进中转缓冲区，音频线程在块首拿锁换手。
   单次最多 kMaxCurve 点，拷贝量 16 KB 以内，拿不到锁就下一块再换。 */
void VocoderEngine::setCurveDb (const float* db, int n)
{
    n = juce::jlimit (0, kMaxCurve, n);
    if (n <= 1 || db == nullptr)
        return;

    const juce::SpinLock::ScopedLockType lock (curveLock);
    for (int i = 0; i < n; ++i)
        curveStage[(size_t) i] = juce::jlimit (-60.0f, 12.0f, db[i]);
    curveStageN = n;
    curvePending.store (true);
}

void VocoderEngine::setMix (float wet01)      { mix.store (juce::jlimit (0.0f, 1.0f, wet01)); }
void VocoderEngine::setFreeze (bool b)        { freeze.store (b); }
void VocoderEngine::setBypass (bool b)        { bypassed.store (b); }

void VocoderEngine::setCarrierType (int type)   { carrierType.store (juce::jlimit (0, 2, type)); }
void VocoderEngine::setCarrierInput (int src)   { carrierSrc.store (juce::jlimit (0, 1, src)); }
void VocoderEngine::setResynthMode (int mode)   { resynthMode.store (juce::jlimit (0, 1, mode)); }
void VocoderEngine::setCarrierEnhance (bool b)  { carrierEnhance.store (b); }
void VocoderEngine::setLean (bool b)             { lean.store (b); }
void VocoderEngine::setDepth (float d)          { depth.store (juce::jlimit (0.0f, 1.0f, d)); }
void VocoderEngine::setModMode (int mode)       { modMode.store (juce::jlimit (0, 1, mode)); }
void VocoderEngine::setModSource (int src)      { modSource.store (juce::jlimit (0, 1, src)); }
void VocoderEngine::setModTrimDb (float db)     { modTrimDb.store (juce::jlimit (-24.0f, 12.0f, db)); }
void VocoderEngine::setSolo (int mode)          { solo.store (juce::jlimit (0, 2, mode)); }

void VocoderEngine::setModFilter (float hpHz, float lpHz)
{
    modHp.store (juce::jlimit (20.0f, 6000.0f, hpHz));
    modLp.store (juce::jlimit (200.0f, 20000.0f, lpHz));
    filterDirty.store (true);
}

void VocoderEngine::setCarrierFilter (float hpHz, float lpHz)
{
    carHp.store (juce::jlimit (20.0f, 6000.0f, hpHz));
    carLp.store (juce::jlimit (200.0f, 20000.0f, lpHz));
    filterDirty.store (true);
}
void VocoderEngine::setCarrierTrimDb (float db) { carTrimDb.store (juce::jlimit (-24.0f, 12.0f, db)); }
void VocoderEngine::setCarrierTiltDb (float db) { carTiltDb.store (juce::jlimit (-12.0f, 12.0f, db)); }
void VocoderEngine::setNoiseColor (int c)       { noiseColor.store (juce::jlimit (0, 5, c)); }
void VocoderEngine::setModTiltDb (float db)     { modTiltDb.store (juce::jlimit (-6.0f, 6.0f, db)); }
void VocoderEngine::setModNoiseColor (int c)    { modNoiseColor.store (juce::jlimit (0, 5, c)); }
void VocoderEngine::setCrossMix (float v)       { crossMix.store (juce::jlimit (0.0f, 1.0f, v)); }
void VocoderEngine::setPhaseAmt (float v)       { phaseAmt.store (juce::jlimit (0.0f, 1.0f, v)); }
void VocoderEngine::setFormantSt (float st)     { formantSt.store (juce::jlimit (-12.0f, 12.0f, st)); }
void VocoderEngine::setSineTrans (float v)      { sineTrans.store (juce::jlimit (-1.0f, 1.0f, v)); }
void VocoderEngine::setSineSmooth (float v)     { sineSmooth.store (juce::jlimit (0.0f, 1.0f, v)); }

/* 色噪：全都是同一路白噪 wn（−1…1）派生出来的。返回值都按 RMS 对齐到白噪，
   所以在 Solo 里切换色噪不会忽然一大一小 —— 变的只有频谱倾斜和质感。

   White  平直。声码化后最亮、齿音最多。
   Pink   −3 dB/oct。Paul Kellet 近似，最像「自然噪声」，做载波最不容易刺耳。
   Brown  −6 dB/oct。一阶积分加泄漏（不加泄漏会慢慢漂到直流），低端厚、高端糊。
   Blue   +3 dB/oct。粉噪的一阶差分，高频被抬起来，通的时候特别「嘶」。
   Wind   棕噪再过两级低通，加一路极慢的振幅起伏 —— 没有公用的水声标准，这里按气流近似，
          这一档是照着「隔着水听」的质感凑的：低频在、高频被吃掉、音量缓缓晃。
   Gritty 白噪做粗量化，留台阶。量化噪声本身带着一串谐波，声码化后是颗粒和沙沙声。 */
float VocoderEngine::carrierNoise (int color, int ch, float wn)
{
    ch = juce::jlimit (0, 1, ch);

    switch (color)
    {
        case 1:     /* Pink */
        {
            float* z = pinkZ[ch];
            z[0] = 0.99886f * z[0] + wn * 0.0555179f;
            z[1] = 0.99332f * z[1] + wn * 0.0750759f;
            z[2] = 0.96900f * z[2] + wn * 0.1538520f;
            z[3] = 0.86650f * z[3] + wn * 0.3104856f;
            z[4] = 0.55000f * z[4] + wn * 0.5329522f;
            z[5] = -0.7616f * z[5] - wn * 0.0168980f;
            const float p = (z[0] + z[1] + z[2] + z[3] + z[4] + z[5] + z[6]
                             + wn * 0.5362f) * 0.115926f;
            z[6] = wn * 0.115926f;
            return p * 2.9f;
        }

        case 2:     /* Brown */
            brownZ[ch] = 0.999f * brownZ[ch] + 0.02f * wn;
            return brownZ[ch] * 3.9f;

        case 3:     /* Blue */
        {
            const float d = wn - blueZ[ch];
            blueZ[ch] = wn;
            return d * 0.80f;
        }

        case 4:     /* Wind */
        {
            waterZ[ch][0] += 0.020f * (wn - waterZ[ch][0]);
            waterZ[ch][1] += 0.055f * (waterZ[ch][0] - waterZ[ch][1]);
            waterPh[ch] += 0.62f / (float) juce::jmax (8000.0, sr);
            if (waterPh[ch] >= 1.0f) waterPh[ch] -= 1.0f;
            const float lfo = 0.74f + 0.26f * std::sin (waterPh[ch] * 6.2831853f);
            return waterZ[ch][1] * 12.0f * lfo;
        }

        case 5:     /* Gritty */
        {
            const float q = std::floor (wn * 4.0f + 0.5f) * 0.25f;
            gritZ[ch] += 0.30f * (q - gritZ[ch]);
            return (q * 0.78f + gritZ[ch] * 0.22f) * 1.16f;
        }

        default:    /* White */
            return wn;
    }
}

void VocoderEngine::setTiltDb (float db)      { tiltDb.store (juce::jlimit (-12.0f, 12.0f, db)); }
void VocoderEngine::setLevelTiltDb (float db) { levelTiltDb.store (juce::jlimit (-12.0f, 12.0f, db)); }

void VocoderEngine::setEnvelopeMs (float a, float r)
{
    attackMs.store  (juce::jlimit (0.5f, 200.0f,  a));
    releaseMs.store (juce::jlimit (5.0f, 2000.0f, r));
}

/* 范围与带宽都会重排 bin → band 的映射，走同一条 rebuild 通路。
   这两个 setter 每块都会被调用，值没变就不能重建 —— 重建会清掉冻结状态 */
void VocoderEngine::setBandRange (float loHz, float hiHz)
{
    const float lo = juce::jlimit (20.0f, 20000.0f, loHz);
    const float hi = juce::jlimit (40.0f, 20000.0f, hiHz);
    if (lo == rangeLo.load() && hi == rangeHi.load())
        return;

    rangeLo.store (lo);
    rangeHi.store (hi);
    pendingBands.store (1);
}

void VocoderEngine::setBandWidth (float percent)
{
    const float p = juce::jlimit (0.0f, 200.0f, percent);
    if (p == bandWidth.load())
        return;

    bandWidth.store (p);
    pendingBands.store (1);
}

void VocoderEngine::setBandSpacing (int mode)
{
    const int m = juce::jlimit (0, 4, mode);
    if (m == bandSpacing.load())
        return;

    bandSpacing.store (m);
    pendingBands.store (1);
}

/* 分离度：改的是带间交叠、平滑窗宽（STFT）与阶数（滤波组），必须重建。
   值没变就什么都不做 —— 重建会清掉包络与级联状态。 */
void VocoderEngine::setSeparation (int axis)
{
    const int a = juce::jlimit (0, 2, axis);
    if (a == sepAxis.load())
        return;

    sepAxis.store (a);
    pendingBands.store (1);
}

/* 跟随感：只换包络算法，不重建。切换瞬间旧状态原样留着，
   两种算法的状态量同量纲（都是幅度），接得上。 */
void VocoderEngine::setFollow (int axis) { flwAxis.store (juce::jlimit (0, 2, axis)); }

/* 对齐：只换归一写法，不重建 */
void VocoderEngine::setAlign (int axis)  { alnAxis.store (juce::jlimit (0, 2, axis)); }

void VocoderEngine::setVintage (bool on)   { vintage.store (on); }
/* −90 是关闭端点，范围必须真的到 −90：以前夹在 −80，
   界面设了负无限、引擎却收到 −80，门限就一直开着 —— 默认声音被逐带压掉一截 */
void VocoderEngine::setGateDb (float db)   { gateDb.store (juce::jlimit (-90.0f, 0.0f, db)); }
void VocoderEngine::setGateSlope (float s) { gateSlope.store (juce::jlimit (-12.0f, 12.0f, s)); }
void VocoderEngine::setOutputDb (float db) { outputDb.store (juce::jlimit (-24.0f, 24.0f, db)); }

void VocoderEngine::setUnvoicedAmount (float a) { unvAmount.store (juce::jlimit (0.0f, 1.0f, a)); }
void VocoderEngine::setUnvoicedSpeed (float s)  { unvSpeed.store (juce::jlimit (0.0f, 1.0f, s)); }
void VocoderEngine::setUnvoicedSens (float s)   { unvSens.store (juce::jlimit (0.0f, 1.0f, s)); }
void VocoderEngine::setUnvoicedDepth (float d)  { unvDepth.store (juce::jlimit (0.0f, 1.0f, d)); }
void VocoderEngine::setUnvoicedSource (int src) { unvSrc.store (src == 1 ? 1 : 0); }

void VocoderEngine::setLfoOn (bool b)         { lfoOn.store (b); }
void VocoderEngine::setLfoShape (int s)       { lfoShape.store (juce::jlimit (0, 4, s)); }
void VocoderEngine::setLfoRate (float hz)     { lfoRate.store (juce::jlimit (0.02f, 16.0f, hz)); }
void VocoderEngine::setLfoDepth (float d)     { lfoDepth.store (juce::jlimit (0.0f, 1.0f, d)); }
void VocoderEngine::setLfoSpread (float s)    { lfoSpread.store (juce::jlimit (0.0f, 8.0f, s)); }
void VocoderEngine::setLfoPhase (float p)
{
    lfoPh.store (p - std::floor (p));
    lfoAlign.store (true);       /* 相位被明确指定，下一帧以此为准 */
}

void VocoderEngine::setLfoFreeze (bool b)
{
    if (b) lfoAlign.store (true);
    lfoFrozen.store (b);
}

void VocoderEngine::rebuild()
{
    const int wantFft = pendingFft.exchange (0);
    if (wantFft > 0)
        fftSize = wantFft;

    const int wantBands = pendingBands.exchange (0);
    if (wantBands > 0)
        bandCount.store (juce::jlimit (1, kMaxBands, bandCount.load()));

    hop = fftSize / 4;
    numBins = fftSize / 2 + 1;

    int order = 7;
    while ((1 << order) < fftSize)
        ++order;
    fft = fftBank[juce::jlimit (0, 5, order - 7)].get();

    /* Hann 窗：分析与合成各乘一次 */
    for (int i = 0; i < fftSize; ++i)
        window[(size_t) i] = (float) (0.5 - 0.5 * std::cos (kTwoPi * i / fftSize));

    /* bin → band：按 Range 的上下界等比分配。
       同时算出每根 bin 在所属 band 内的归一位置，Band Width 用它做相邻柱的过渡 */
    const int nB = bandCount.load();
    const int nb = fftSize / 2;
    const double loHz = juce::jmax (20.0, (double) rangeLo.load());
    const double hiHz = juce::jmax (loHz * 1.5, (double) rangeHi.load());
    const double logSpan = std::log (hiHz / loHz);
    const int    spacing = bandSpacing.load();

    /* 分离度（STFT 侧）：两件事 —— 带间交叠权重的锐度、平滑窗的宽窄。
       默认档的幂恰好是 1.0，pow(x,1) 与原来的直取逐位相同，声音不动。 */
    const int   sep    = sepAxis.load();
    /* Balanced 交叠幂 1.5：从 1.6 往 Origin 退一小步（Cohesive 1.0 / Precise 2.2） */
    const float ovPow  = (sep == SepPrecise) ? 2.2f
                       : (sep == SepBal)     ? 1.5f : 1.0f;

    /* 频率权重：vocadayoo 那条 f / (8000·√(1+(f/8500)²))。
       以 1 kHz 为 0 dB、上下各限 12 dB —— 原曲线在 80 Hz 是 −40 dB，
       原样搬进这条已经按带归一的通路会几乎没有低频。
       这条权重压在逐 bin 增益上（等效于给声码器输出一道固定的存在感倾斜）。 */
    const double wRef = 1000.0 / (8000.0 * std::sqrt (1.0 + (1000.0 / 8500.0) * (1000.0 / 8500.0)));

    std::fill (bandWsum.begin(), bandWsum.end(), 0.0f);
    std::fill (bandCnt.begin(), bandCnt.end(), 0);

    for (int k = 0; k <= nb; ++k)
    {
        const double f = (double) k * sr / (double) fftSize;
        double u = (spacing == 0 || spacing == 1)
                 ? (spacing == 1 ? (f - loHz) / (hiHz - loHz)
                                 : std::log (juce::jmax (f, loHz) / loHz) / logSpan)
                 : spacingUnit (spacing, f, loHz, hiHz);
        u = juce::jlimit (0.0, 0.999999, u);

        const float pos = (float) (u * (double) nB);
        const int   b0  = juce::jlimit (0, nB - 1, (int) pos);

        binBand[(size_t) k] = b0;
        binB0  [(size_t) k] = b0;
        binB1  [(size_t) k] = juce::jmin (nB - 1, b0 + 1);
        binFrac[(size_t) k] = juce::jlimit (0.0f, 1.0f, pos - (float) b0);

        /* 交叠：这根 bin 按位置分给两根相邻带（三角权重）。
           统计端拿这两组权重累加，再除权重和 —— 带功率因此是「交叠窗口」
           里的加权平均，而不是互不相交的方块。
           分离度：幂越大权重越往两端的柱子集中，带间过渡越陡（精细）；
           幂 = 1 时就是原来的三角，逐位不变。 */
        const float fr = (ovPow == 1.0f) ? binFrac[(size_t) k]
                                         : std::pow (binFrac[(size_t) k], ovPow);
        binW0[(size_t) k] = 1.0f - fr;
        binW1[(size_t) k] = fr;
        bandWsum[(size_t) b0] += binW0[(size_t) k];
        bandWsum[(size_t) binB1[(size_t) k]] += binW1[(size_t) k];
        bandCnt[(size_t) b0] += 1;

        /* 频率权重（逐 bin） */
        const double fSafe = juce::jmax (10.0, f);
        const double wq = fSafe / (8000.0 * std::sqrt (1.0 + (fSafe / 8500.0) * (fSafe / 8500.0)));
        const double wDb = 20.0 * std::log10 (juce::jmax (1.0e-6, wq / wRef));
        binFreqG[(size_t) k] = juce::Decibels::decibelsToGain (
                                   (float) juce::jlimit (-3.0, 3.0, wDb));

        /* Range 之外要真的衰减，不能只是折进首尾那根柱子 ——
           否则「上限 3k」听起来和「上限 12k」没区别。
           两端各留半个倍频程的余弦斜坡，避免截断处出现咔嗒 */
        const double loFade = loHz;
        const double hiFade = hiHz * 1.5;
        double m = 1.0;
        if (f < loHz)
            m = 0.5 - 0.5 * std::cos (juce::MathConstants<double>::pi
                                      * juce::jlimit (0.0, 1.0, f / loFade));
        else if (f > hiHz)
            m = 0.5 + 0.5 * std::cos (juce::MathConstants<double>::pi
                                      * juce::jlimit (0.0, 1.0,
                                                      (f - hiHz) / (hiFade - hiHz)));
        binMask[(size_t) k] = (float) juce::jlimit (0.0, 1.0, m);
    }

    /* 频率权重的补平：按粉噪（每倍频程等能量，PSD ∝ 1/f）算输出总功率，
       再把整条权重乘一个系数，让它「只改平衡、不改响度」。
       不做这一步，上面 +12 dB 的高频会让人声整体响 10 dB 左右。 */
    {
        double num = 0.0, den = 0.0;
        for (int k = 1; k <= nb; ++k)
        {
            const double f = (double) k * sr / (double) fftSize;
            if (f > hiHz)
                break;                       /* 只按分析范围算，别让 16k 以上抬补平 */
            const double ref = 1.0 / juce::jmax (20.0, f);
            const double g = (double) binFreqG[(size_t) k];
            num += g * g * ref;
            den += ref;
        }
        freqMakeup = (num > 1.0e-12) ? (float) std::sqrt (den / num) : 1.0f;

        /* 补平之后实测粉噪仍高 2.8 dB（带的均方和逐 bin 的积分不完全等价），
           按 AE 测试的口径收回去。改权重曲线 / 限幅要重新量这个数。 */
        freqMakeup *= 0.785f;
        for (int k = 0; k <= nb; ++k)
            binFreqG[(size_t) k] *= freqMakeup;
    }

    /* 100 % = 现在的阶梯（每柱一根水平顶盖）；
       >100 % 向下一根柱子线性过渡；<100 % 在带与带的边界留缝 */
    bandKCur = juce::jlimit (-1.0f, 1.0f, (bandWidth.load() - 100.0f) / 200.0f);

    /* 平滑窗：默认 ±1/6 倍频程（2^(1/6)，现状）。
       精细档收到 ±1/12 —— 带内细节更硬；均衡档 ±1/9。
       窗宽只影响 1/3 倍频程那份带功率统计，逐 bin 的包络不受它管。 */
    /* Balanced 窗宽 ±1/9.5：从 ±1/10 往 Origin 退一小步（Cohesive ±1/6 / Precise ±1/12）*/
    const double smDiv = (sep == SepPrecise) ? 12.0 : (sep == SepBal ? 9.5 : 6.0);
    const double k = std::pow (2.0, 1.0 / smDiv);
    for (int b = 0; b <= nb; ++b)
    {
        const double f = (double) b * sr / (double) fftSize;
        const double loHz = f / k, hiHz = f * k;
        int lo = (int) std::floor (loHz * (double) fftSize / sr);
        int hi = (int) std::ceil  (hiHz * (double) fftSize / sr);
        smLo[(size_t) b] = juce::jlimit (0, nb, juce::jmin (lo, b));
        smHi[(size_t) b] = juce::jlimit (0, nb, juce::jmax (hi, b));
    }

    for (int b = 0; b < kMaxBands; ++b)
        bandGainLin[(size_t) b] = juce::Decibels::decibelsToGain (bandGainDb[b].load());

    std::fill (frozenEnvP.begin(), frozenEnvP.end(), 0.0f);
    for (float& v : frozenBandPow) v = 0.0f;

    rebuildCurve();
}

/* 曲线按 Range 的对数频率铺开，采样成逐 bin 的 dB。
   同时还顺手算好 Tilt 在每根 bin 上的权重（低频 +1 … 高频 −1），
   这样 Tilt 是在 dB 域加的，曲线被抬起时形状不会被压缩。 */
void VocoderEngine::rebuildCurve()
{
    const int nb = fftSize / 2;
    const double lo = juce::jmax (20.0, (double) rangeLo.load());
    const double hi = juce::jmax (lo * 1.5, (double) rangeHi.load());
    const double span = std::log (hi / lo);

    for (int k = 0; k <= nb; ++k)
    {
        const double f = (double) k * sr / (double) fftSize;
        double u = std::log (juce::jmax (f, lo) / lo) / span;
        u = juce::jlimit (0.0, 1.0, u);

        /* Level Tilt 权重翻向：正值抬高频（u=1 高频端 +1），和其余 tilt 一致 */
        binTiltW[(size_t) k] = (float) (2.0 * u - 1.0);

        if (curveCount <= 0)
            continue;

        const double pos = u * (double) (curveCount - 1);
        const int   i0  = juce::jlimit (0, curveCount - 1, (int) pos);
        const int   i1  = juce::jlimit (0, curveCount - 1, i0 + 1);
        const float fr  = (float) (pos - (double) i0);

        binCurveDb[(size_t) k] = curveDb[(size_t) i0] * (1.0f - fr)
                               + curveDb[(size_t) i1] * fr;
    }
}

float VocoderEngine::lfoWave (int shape, float phase)
{
    const float f = phase - std::floor (phase);

    switch (shape)
    {
        case Tri:        return 1.0f - 4.0f * std::abs (f - 0.5f);
        case Saw:        return 2.0f * f - 1.0f;
        case Square:     return f < 0.5f ? 1.0f : -1.0f;
        case SampleHold:
        {
            long n = (long) std::floor (phase);
            n &= 0xffff;
            const float h = std::sin ((float) n * 12.9898f) * 43758.5453f;
            return (h - std::floor (h)) * 2.0f - 1.0f;
        }
        default:         return std::sin (phase * juce::MathConstants<float>::twoPi);
    }
}

/* 带内平均功率（1/3 倍频程），用前缀和做到 O(N) */
/* 清音检测的时间常数与判定：两套引擎观测到的平坦度不同，但阈值语义一致 */
void VocoderEngine::updateUnv (float flat01)
{
    const float thr = 0.45f - 0.33f * unvSens.load();
    const float tgt = flat01 > thr ? 1.0f : 0.0f;

    /* Respond Speed：0 = Quick（15 ms），1 = Smooth（200 ms） */
    const float dt = (float) ((double) hop / sr);
    const float ms = 15.0f + unvSpeed.load() * 185.0f;
    const float c  = 1.0f - std::exp (-dt / (ms * 0.001f));
    unvDetect += c * (tgt - unvDetect);
}

/* LFO 逐带乘数：两套引擎都在 hop 边界更新一次，速率按 hop 推进，
   这样切换引擎时律动不会跳拍。 */
void VocoderEngine::updateLfo (int nBands)
{
    if (! lfoOn.load())
    {
        std::fill (lfoMul.begin(), lfoMul.begin() + juce::jmin (kMaxBands, nBands), 1.0f);
        return;
    }

    /* 相位对齐：冻结瞬间（或手动改过相位）把内部相位钉到 UI 给的值，
       这样「画面上冻住的那个形状」和「听到的律动」是同一相位的 */
    if (lfoAlign.exchange (false))
        lfoPhase = lfoPh.load();

    if (! lfoFrozen.load())
    {
        lfoPhase += (float) ((double) hop / sr) * lfoRate.load();
        if (lfoPhase >= 4096.0f) lfoPhase -= 4096.0f;
    }

    const int   shape  = lfoShape.load();
    const float dep    = lfoDepth.load();
    const float spread = lfoSpread.load();
    const float base   = lfoPhase;

    for (int b = 0; b < juce::jmin (kMaxBands, nBands); ++b)
    {
        const float u = nBands > 1 ? (float) b / (float) (nBands - 1) : 0.0f;
        /* 深度按 dB 算：±6 dB × dep。以前是 ±12 —— 和界面「0 dB 线往上只有
           6 dB 空间」对不上，画出来上半周被削平像方波，听觉上调制也过深。 */
        lfoMul[(size_t) b] = juce::Decibels::decibelsToGain (
                                 dep * 6.0f * lfoWave (shape, base + u * spread));
    }
}

/* 滤波组的逐带增益：曲线优先，电平条倾斜（Level Tilt）在 dB 域加上，平滑后转线性。
   曲线是「界面柱数」那么多个点，这里按带序号等比取点。
   注意这里加的是 levelTilt，不是 tilt —— tilt 是纯 EQ，不参与逐带增益。 */
void VocoderEngine::updateBandControl (int nBands)
{
    const float tilt = levelTiltDb.load();
    const bool  useCurve = curveCount > 0;

    for (int b = 0; b < juce::jmin (kMaxBands, nBands); ++b)
    {
        const float u = nBands > 1 ? (float) b / (float) (nBands - 1) : 0.0f;

        float db;
        if (useCurve)
        {
            const double pos = (double) u * (double) (curveCount - 1);
            const int   i0  = juce::jlimit (0, curveCount - 1, (int) pos);
            const int   i1  = juce::jlimit (0, curveCount - 1, i0 + 1);
            const float fr  = (float) (pos - (double) i0);
            db = curveDb[(size_t) i0] * (1.0f - fr) + curveDb[(size_t) i1] * fr;
        }
        else
        {
            db = bandGainDb[b].load();
        }

        const float target = juce::Decibels::decibelsToGain (
                                 juce::jlimit (-60.0f, 12.0f, db + tilt * (2.0f * u - 1.0f)));
        bdGain[b] += 0.23f * (target - bdGain[b]);
    }
}

/* 滤波组的系数：各带中心在 Range 里等比分布，Q 由 Band Width 决定。
   Band Width 100% → 相邻带刚好交叠（Q ≈ 1/(r−1)，r 为相邻中心频率比），
   更宽 → Q 更低、肩部更软，这正是「复古更宽」想要的效果。 */
/* 带矩阵电平：把每 hop 的带功率平滑一下，换算成 dBFS 存进只读副本。
   起音快、回落慢 —— 像电平表，画面不会一帧亮一帧灭。 */
void VocoderEngine::updateBandMeter (const float* power, int nB)
{
    const float dt = (float) hop / juce::jmax (1.0, sr);
    const float aC = 1.0f - std::exp (-dt / 0.008f);
    const float rC = 1.0f - std::exp (-dt / 0.130f);

    for (int b = 0; b < kMaxBands; ++b)
    {
        const float p = (b < nB) ? power[b] : 0.0f;
        float& m = bandMeterP[b];
        m += (p > m ? aC : rC) * (p - m);
        bandMeterDb[b] = 10.0f * std::log10 (juce::jmax (1.0e-9f, m));
    }
    bandMeterN = juce::jlimit (0, kMaxBands, nB);
    meterToBin = false;
}

/* STFT 档的矩阵：把 nb 根 bin 聚合成至多 kMaxMeterCols 列，逐列做同样的起音快/回落慢平滑。
   512 点 FFT 是 128 列、1024 点也还是 128 列 —— 分辨率不再涨，
   但已经比 20 根带细一个量级，30 Hz 的传输串也不会太长。 */
void VocoderEngine::updateBinMeter (const std::vector<float>& mag, int nb, float refP)
{
    const int cols = juce::jlimit (1, kMaxMeterCols, nb + 1);
    const float dt = (float) hop / juce::jmax (1.0, sr);
    const float aC = 1.0f - std::exp (-dt / 0.008f);
    const float rC = 1.0f - std::exp (-dt / 0.130f);

    /* 第一趟：按「显示频段」的对数轴取列，而不是把 nb 根 bin 线性均分。
       以前倒映的横轴是 0…Nyquist 线性，波形那边是 Range（80…16k 对数）——
       两套轴对不上，16k 以上那一截在倒映右侧整片是空的，看着像高频区没画。
       现在倒映第 c 列和波形第 c 列对应同一个频率，高频才铺得开。 */
    const double loHz  = juce::jmax (20.0, (double) rangeLo.load());
    const double hiHz  = juce::jmax (loHz * 1.5, (double) rangeHi.load());
    const double binHz = (double) sr / (double) (2 * juce::jmax (1, nb));
    float sumP = 0.0f;
    for (int c = 0; c < cols; ++c)
    {
        const double f0 = loHz * std::pow (hiHz / loHz, (double) c       / (double) cols);
        const double f1 = loHz * std::pow (hiHz / loHz, (double) (c + 1) / (double) cols);
        const int k0 = juce::jlimit (0, nb, (int) (f0 / binHz));
        const int k1 = juce::jlimit (k0 + 1, nb + 1, (int) (f1 / binHz) + 1);
        float p = 0.0f;
        int   cnt = 0;
        for (int k = k0; k < k1 && k <= nb; ++k)
        {
            p += mag[(size_t) k] * mag[(size_t) k];
            ++cnt;
        }
        binMeterRaw[(size_t) c] = p / (float) juce::jmax (1, cnt);
        sumP += binMeterRaw[(size_t) c];
    }

    /* bin 功率和带功率差着几十 dB（STFT 的 mag 是 N 归一过、带那边又除过 N·sumW2）。
       直接拿 bin 值画会让整条矩阵泛白，所以用同一帧的带功率总和做参考，慢跟随地校准量纲。 */
    if (sumP > 1.0e-12f && refP > 0.0f)
    {
        const float target = refP / sumP;
        const float k = 1.0f - std::exp (-dt / 0.050f);
        binMeterScale += k * (target - binMeterScale);
    }

    for (int c = 0; c < cols; ++c)
    {
        const float p = binMeterRaw[(size_t) c] * binMeterScale;
        float& m = binMeterP[(size_t) c];
        m += (p > m ? aC : rC) * (p - m);
        binMeterDb[(size_t) c] = 10.0f * std::log10 (juce::jmax (1.0e-9f, m));
    }
    binMeterN = cols;
    meterToBin = true;
}

/* 带中心频率：和 rebuildBands 的取法一致（各分布的 u 中点） */
float VocoderEngine::bandCenterHz (int b, int nB) const
{
    const double lo = juce::jmax (20.0, (double) rangeLo.load());
    const double hi = juce::jmax (lo * 1.5, (double) rangeHi.load());
    const double u0 = (double) b / (double) juce::jmax (1, nB);
    const double u1 = (double) (b + 1) / (double) juce::jmax (1, nB);
    const int    mode = bandSpacing.load();

    if (mode == 0)
        return (float) (lo * std::pow (hi / lo, 0.5 * (u0 + u1)));
    if (mode == 1)
        return (float) (lo + (hi - lo) * 0.5 * (u0 + u1));
    return (float) spacingFreq (mode, 0.5 * (u0 + u1), lo, hi);
}

/* 单带门限：阈值以上原样通过；以下按 4:1 往下压，最多压 60 dB。
   斜率交给界面上的 Slope 旋钮：0 = 平线，负 = 高频门槛更低（旧引擎那档 −4）。
   界面画线和这里用的是同一个 thr 公式，不会图音不合一。 */
float VocoderEngine::gateGainFor (float energy, float fcHz) const
{
    const float t = gateDb.load();
    if (t <= -89.5f)
        return 1.0f;                       /* −90 即关闭 */

    const float lvl = 10.0f * std::log10 (juce::jmax (1.0e-12f, energy));
    const float thr = t + gateSlope.load() * std::log2 (juce::jmax (20.0f, fcHz) / 1000.0f);

    if (lvl >= thr)
        return 1.0f;

    /* 4:1 下行扩展 = 阈值以下每掉 1 dB，输出多掉 3 dB（增益斜率 3）。
       最多压 60 dB：再往下就不再动，留一条听不见的尾巴，比硬切自然。 */
    const float gainDb = juce::jmax (-60.0f, 3.0f * (lvl - thr));
    return juce::Decibels::decibelsToGain (gainDb);
}

void VocoderEngine::rebuildBands()
{
    const int  nB  = juce::jlimit (1, kMaxBands, bandCount.load());
    const double lo = juce::jmax (20.0, (double) rangeLo.load());
    const double hi = juce::jmax (lo * 1.5, (double) rangeHi.load());

    bdBands = nB;

    /* 分离度的滤波组侧 = 阶数。串联 N 级相同的二阶带通，总带宽会缩窄，
       所以每级的 k 要放大一点，让 -3dB 带宽回到单级水平：
       带宽不动，只有裙边变陡。
       缩放量不是常数 —— 它随 Q 走，所以下面按每根带现解，别写死。

       解的依据：级联 N 级、每级峰值归一到 1 之后，-3dB 点满足
         (1-u)² = (2^(1/2N) - 1)·k²·u      （u = (f/fc)²）
       化开是 u² - (2 + c)u + 1 = 0，c = (2^(1/2N) - 1)·k²，
       两根开方就是带宽比。

       注意指数是 1/(2N) 而不是 1/N —— 差这一倍，解出来的 k 会小一半，
       级联就把每根带悄悄压窄，带间交叠跟着掉，整条声音掉十几 dB。 */
    bdStages = (sepAxis.load() == SepPrecise) ? 3
             : (sepAxis.load() == SepBal)     ? 2 : 1;

    const auto bwRatioOf = [] (double k, int n) -> double
    {
        const double c   = (std::pow (2.0, 1.0 / (2.0 * (double) n)) - 1.0) * k * k;
        const double A   = 2.0 + c;
        const double dis = A * A - 4.0;
        if (dis <= 0.0) return 0.0;
        const double uLo = 0.5 * (A - std::sqrt (dis));
        const double uHi = 0.5 * (A + std::sqrt (dis));
        return uLo > 0.0 ? std::sqrt (uHi / uLo) : 0.0;
    };

    /* 等价噪声带宽：∫|H|²df，归一化频率下对每根带做一次对数积分。
       峰值宽度大约是 k（Q 高时更窄），所以点数必须够密 ——
       96 点在峰区只有三四个采样，会把比值算成 1，补偿等于没做。 */
    const auto enbwOf = [] (double k, int n) -> double
    {
        double acc = 0.0;
        const double l0 = std::log (0.02), l1 = std::log (50.0);
        const int steps = 900;
        for (int i = 0; i < steps; ++i)
        {
            const double f0 = std::exp (l0 + (l1 - l0) * (double) i       / (double) steps);
            const double f1 = std::exp (l0 + (l1 - l0) * (double) (i + 1) / (double) steps);
            const double u  = f0 * f0;
            const double den = (1.0 - u) * (1.0 - u) + k * k * u;
            if (den <= 0.0) continue;
            /* 单级 |H| = k·u/den，再乘一次 k 才是「峰值归一成 1」的形状
               （bdSgK 干的就是这件事）。少了这层 k 会让级联那侧被 k^(2N)
               压小，比值整个反过来 —— comp 会算成衰减。 */
            const double h1 = k * k * u / den;
            acc += std::pow (h1 * h1, n) * (f1 - f0);
        }
        return juce::jmax (1.0e-9, acc);
    };

    /* 级数一变，旧的积分器状态就是别的结构的残留 —— 必须清，否则切换会炸一下 */
    std::fill (&bdMZ1[0][0][0], &bdMZ1[0][0][0] + 2 * kMaxStages * kMaxBands, 0.0f);
    std::fill (&bdMZ2[0][0][0], &bdMZ2[0][0][0] + 2 * kMaxStages * kMaxBands, 0.0f);
    std::fill (&bdCZ1[0][0][0], &bdCZ1[0][0][0] + 2 * kMaxStages * kMaxBands, 0.0f);
    std::fill (&bdCZ2[0][0][0], &bdCZ2[0][0][0] + 2 * kMaxStages * kMaxBands, 0.0f);
    const double wRef = 1000.0 / (8000.0 * std::sqrt (1.0 + (1000.0 / 8500.0) * (1000.0 / 8500.0)));

    /* Band Width：100 % 为基准，200 % → 相邻带宽翻倍（更软），
       0 % → 尽量窄（梳齿感）。这里映射成 Q 的缩放。 */
    const float bwPct  = juce::jlimit (0.0f, 300.0f, bandWidth.load());
    const float qScale = juce::jlimit (0.30f, 12.0f, 100.0f / juce::jmax (8.0f, bwPct));

    /* 二阶带通拿到的噪声功率正比于带宽（∝ 1/Q），而且 Q 高时相邻带不再交叠、
       总能量又少一截。两个效应叠起来，窄带会比宽带小二十几 dB —— 那不像
       「换个带宽」，像「音量旋钮坏了」。按 qScale^1.25 补回来，但给上限：
       极窄 + 40 带时全补偿会把峰值推到 1.7，宁可剩下几 dB 的音量差。 */
    /* 现在每根带按自己的载波电平归一（bdCarNorm），总的 bdNorm 退成 1：
       原来那套 qScale^1.25 只是「按带宽猜一个总增益」，带数一变就飘 3~4 dB。 */
    bdNorm = 1.0f;

    /* 带宽 >100% 时相邻带互相交叠，同一份能量被算好几遍 —— 按 qScale 收一点，
       否则 190% 会比 100% 响 6 dB 以上。窄带方向不补（那边本来就不叠）。 */
    bdBwComp = juce::jmin (1.0f, std::pow (qScale, 0.75f));

    for (int b = 0; b < nB; ++b)
    {
        /* 带中心：对数 = 等比中点；等 Hz = 算术中点。
           带宽按各自的几何算：对数带是等比宽度，等 Hz 带是固定带宽。
           Q 再乘 0.6436 —— 让 −3 dB 点落在半带处，相邻带交叠 55%，
           不留硬边界（硬边界就是那层「梳齿 / 金属」味）。 */
        const double u0 = (double) b / (double) nB;
        const double u1 = (double) (b + 1) / (double) nB;
        const double ratio = std::pow (hi / lo, 1.0 / (double) nB);
        const int    mode = bandSpacing.load();
        const double fc = (mode == 0) ? (lo * std::pow (hi / lo, 0.5 * (u0 + u1)))
                        : (mode == 1) ? (lo + (hi - lo) * 0.5 * (u0 + u1))
                                      : spacingFreq (mode, 0.5 * (u0 + u1), lo, hi);
        /* 带宽：默认两档用原来的等比/等 Hz 公式逐位不变；新档用相邻带中心之差。 */
        const double bwHz = (mode == 0) ? (fc * (ratio - 1.0) / std::sqrt (ratio))
                          : (mode == 1) ? ((hi - lo) / (double) nB)
                          : juce::jmax (1.0, spacingFreq (mode, u1, lo, hi)
                                             - spacingFreq (mode, u0, lo, hi));

        double q = (fc / juce::jmax (1.0, bwHz)) * 0.6436;
        q = juce::jlimit (0.7, 24.0, q * qScale);

        const double g = std::tan (juce::MathConstants<double>::pi
                                   * juce::jlimit (10.0, sr * 0.45, fc) / sr);
        /* k 按级数放大，封顶 1.9（Q 低于 0.53 时带通已经没有峰了）。
           放大一倍有据可依：单级带宽 = bwRatioOf(k,1)，二分求 k' 让
           N 级带宽等于它 —— 级联只该加陡度，不该让带变窄。 */
        double kNow = 1.0 / q;
        if (bdStages > 1)
        {
            const double bwTarget = bwRatioOf (kNow, 1);
            double lo = kNow, hi = 2.5;
            for (int it = 0; it < 28; ++it)
            {
                const double mid = 0.5 * (lo + hi);
                if (bwRatioOf (mid, bdStages) < bwTarget) lo = mid;
                else                                      hi = mid;
            }
            kNow = 0.5 * (lo + hi);
        }
        const double k = juce::jmin (1.9, kNow);

        /* 级联的噪声带宽补偿：单级 ENBW ÷ 级联 ENBW，开方回幅度域。
           单级那一侧必须用**未放宽的** k（1/q）—— 那才是原本的设计；
           级联那一侧用放宽后的 k。

           位置很关键：必须折进滤波器自身的带增益（最后一级的 bdSgK），
           让它同时作用在调制与载波上。乘在归一量（nrm）上是不行的 ——
           nrm 有 8 的硬顶，一旦夹住，补偿就彻底失效，精细档整条掉十几 dB。 */
        bdModComp[b] = (bdStages > 1)
            ? (float) std::sqrt (enbwOf (1.0 / q, 1) / enbwOf (k, bdStages))
            : 1.0f;

        const double a1 = 1.0 / (1.0 + g * (g + k));
        /* 每一级写一份：运行时只走前 bdStages 级，其余留 0。
           最后一级的 k 再乘补偿 —— 那一级的输出就是整条带的输出。 */
        for (int s = 0; s < kMaxStages; ++s)
        {
            const bool on = (s < bdStages);
            const bool last = (s == bdStages - 1);
            bdSg1[s][b] = on ? (float) a1          : 0.0f;
            bdSg2[s][b] = on ? (float) (g * a1)    : 0.0f;
            bdSg3[s][b] = on ? (float) (g * g * a1): 0.0f;
            bdSgK[s][b] = on ? (float) (k * (last ? bdModComp[b] : 1.0f)) : 0.0f;
        }

        /* 对齐 = 斜坡时的固定补偿：(fc/1k)^0.6，和 STFT 侧同一条。
           指数 0.6 = 从 0.7 往 Origin 退一小步；0.5 是老 simple 的 √，1.0 ≈ Silky。 */
        bdAlnG[b] = (float) std::pow (juce::jmax (20.0, fc) / 1000.0, 0.6);

        /* bdGain 不在这里复位：拖 Band Width 会反复重建，复位会咔嗒 */

        /* 频率权重：和 STFT 侧同一条曲线，以 1 kHz 为 0 dB、上下限 12 dB */
        const double wq = fc / (8000.0 * std::sqrt (1.0 + (fc / 8500.0) * (fc / 8500.0)));
        const double wDb = 20.0 * std::log10 (juce::jmax (1.0e-6, wq / wRef));
        bdFreqG[b] = juce::Decibels::decibelsToGain ((float) juce::jlimit (-3.0, 3.0, wDb))
                     * freqMakeup;
    }

    /* 带间交叠的全局补偿。
       逐带归一之后，每根带输出的就是「自己那段的调制能量」，总输出是各带之和。
       级联让每根带变窄，同一声源被更少的带捕捉 —— 这个和会跟着交叠一起缩水
       （实测 2 级 / 3 级分别掉 10 / 12 dB，滤波器本体只掉 1 dB，责任全在求和）。
       交叠因子可以直接积分出来：Ō = (1/(hi−lo))·∫ Σ_b |H_b(f)|² df。
       参考取「同一套几何的单级、未放宽、不补偿」—— 默认档 ō_now 与 ō_ref
       走的是同一段代码、同一个值，比值恰好 1.0，逐位等于现状。 */
    bdNorm = 1.0f;

    /* 分离度的电平平衡（写死的常数补偿）。
       级联把裙边削陡之后，整条输出会掉一截 —— 这不是选择性削掉什么，
       而是**平坦的宽带衰减**（实测：把逐带归一整个旁掉，220 Hz 与 1760 Hz
       掉得一模一样，三档分别是 0 / −8.8 / −13.6 dB）。
       既然是平的，就按平的去补，一个标量就够，不必去动归一。

       数值来源：20 带 / 20 Hz–16 kHz / Band Width 100% / 对数间距，
       纯音与白噪调制两种激励取整（−8.8 与 −8.7；−13.5 与 −14.2）。
       几何一变（带数、带宽、间距）这个数会偏一点点，偏了就在这两行上改。 */
    switch (sepAxis.load())
    {
        case SepBal:      bdSepMakeup = 2.754f; bdSepTrim = 1.0f;   break;   /* +8.8 dB  */
        case SepPrecise:  bdSepMakeup = 4.732f; bdSepTrim = 0.891f; break;   /* +13.5 dB，再 −1 dB 收平 */
        default:          bdSepMakeup = 1.0f;   bdSepTrim = 1.0f;   break;   /* Cohesive：原样 */
    }

    for (int b = nB; b < kMaxBands; ++b)
        bdGain[b] = 0.0f;
}


/* 带内平均功率（1/3 倍频程），用前缀和做到 O(N) */
void VocoderEngine::smoothPower (const std::vector<float>& mag, std::vector<float>& outP, int nb)
{
    cum[0] = 0.0f;
    for (int k = 0; k <= nb; ++k)
        cum[(size_t) (k + 1)] = cum[(size_t) k] + mag[(size_t) k] * mag[(size_t) k];

    for (int k = 0; k <= nb; ++k)
    {
        const int lo = smLo[(size_t) k];
        const int hi = juce::jmin (smHi[(size_t) k], nb);
        outP[(size_t) k] = (cum[(size_t) (hi + 1)] - cum[(size_t) lo]) / (float) (hi - lo + 1);
    }
}

/* 带内平均功率（按用户画的柱数分带）：bandfilter 那一档的粒度。
   权重来自 rebuild 里的三角交叠 —— 每根 bin 同时属于相邻两根带，
   按位置分配，所以带与带之间没有硬边界。 */
void VocoderEngine::bandPower (const std::vector<float>& mag, float* out, int nb, int nBands)
{
    for (int b = 0; b < kMaxBands; ++b)
        out[b] = 0.0f;

    for (int k = 0; k <= nb; ++k)
    {
        const float p = mag[(size_t) k] * mag[(size_t) k];
        out[binB0[(size_t) k]] += p * binW0[(size_t) k];
        out[binB1[(size_t) k]] += p * binW1[(size_t) k];
    }

    for (int b = 0; b < nBands; ++b)
        out[b] /= juce::jmax (1.0f, bandWsum[(size_t) b]);
}

/* 正弦组：在调制谱上找峰，抛物线插值出亚 bin 频率，与已有振荡器就近配对 */
void VocoderEngine::updatePartials (const float* mag, int nb, float aC, float rC)
{
    peaks.clear();

    float mx = 0.0f;
    for (int k = 1; k <= nb; ++k)
        mx = juce::jmax (mx, mag[k]);

    if (mx > 1.0e-7f)
    {
        const float floorMag = mx * 0.003f;      /* 比最强峰低 50 dB 的不要 */

        for (int k = 2; k < nb - 1; ++k)
        {
            const float c = mag[k];
            if (c < floorMag) continue;
            if (binMask[(size_t) k] < 0.05f) continue;
            if (! (c > mag[k - 1] && c >= mag[k + 1] && c >= mag[k - 2] && c > mag[k + 2]))
                continue;

            const float lm = std::log (mag[k - 1] + 1e-12f);
            const float lc = std::log (c + 1e-12f);
            const float lp = std::log (mag[k + 1] + 1e-12f);
            const float den = lm - 2.0f * lc + lp;

            float d = den != 0.0f ? 0.5f * (lm - lp) / den : 0.0f;
            d = juce::jlimit (-0.5f, 0.5f, d);

            Peak pk;
            pk.freq = ((float) k + d) * (float) sr / (float) fftSize;
            pk.amp  = 4.0f * std::exp (lc - 0.25f * (lm - lp) * d) / (float) fftSize;
            pk.band = binBand[(size_t) k];

            if (pk.freq < 25.0f || pk.freq > 0.45f * (float) sr || pk.amp <= 0.0f)
                continue;

            peaks.push_back (pk);
        }
    }

    if (peaks.size() > (size_t) kMaxPartials)
    {
        std::nth_element (peaks.begin(), peaks.begin() + kMaxPartials, peaks.end(),
                          [] (const Peak& a, const Peak& b) { return a.amp > b.amp; });
        peaks.resize ((size_t) kMaxPartials);
    }

    /* 帧初留一份旧幅度，合成时做线性过渡 */
    for (auto& p : partials)
        if (p.active)
            p.ampPrev = p.ampNow;

    bool used[kMaxPartials] {};
    for (const auto& pk : peaks)
    {
        int best = -1;
        float bestDist = 0.09f;          /* ≈ 9% 频率偏差以内算同一个振荡器 */

        for (int i = 0; i < kMaxPartials; ++i)
        {
            if (!partials[i].active || used[i]) continue;
            const float dist = std::abs (std::log (pk.freq / juce::jmax (1.0f, partials[i].freq)));
            if (dist < bestDist) { bestDist = dist; best = i; }
        }

        if (best >= 0)
        {
            auto& p = partials[best];
            used[best] = true;
            p.freq += 0.55f * (pk.freq - p.freq);
            p.ampNow += (pk.amp > p.ampNow ? aC : rC) * (pk.amp - p.ampNow);
            p.band = pk.band;
        }
        else
        {
            for (int i = 0; i < kMaxPartials; ++i)
            {
                if (partials[i].active) continue;
                auto& p = partials[i];
                p.freq = pk.freq;
                p.ampPrev = 0.0f;
                p.ampNow = pk.amp;
                p.phase = 0.0f;
                p.band = pk.band;
                p.active = true;
                used[i] = true;
                break;
            }
        }
    }

    /* 这一帧没找到对应峰的：快速衰减，落到听不见就回收 */
    for (int i = 0; i < kMaxPartials; ++i)
    {
        if (!partials[i].active || used[i]) continue;
        partials[i].ampNow = partials[i].ampPrev * 0.55f;
        if (partials[i].ampNow < 1.0e-5f)
        {
            partials[i].ampNow = 0.0f;
            partials[i].ampPrev = 0.0f;
            partials[i].active = false;
        }
    }

    /* ---- Trans：瞬态强调 ----
       整组峰的功率走快（4 ms）/ 慢（180 ms）两条跟随。快的高出慢的多少，
       就抬多少 —— 起音那一瞬抬起来，衰减时快跟随立刻掉回去，增益自然归 1。
       比逐个峰判起音稳：单个峰的幅度受配对影响，整组功率不会。 */
    {
        const float tr = sineTrans.load();
        float sp = 0.0f;
        for (const auto& p : partials)
            if (p.active) sp += p.ampNow * p.ampNow;

        const float dtS = (float) hop / (float) juce::jmax (1.0, sr);
        const float aF  = 1.0f - std::exp (-dtS / 0.004f);
        const float aS  = 1.0f - std::exp (-dtS / 0.180f);
        trFast += aF * (sp - trFast);
        trSlow += aS * (sp - trSlow);

        if (std::abs (tr) > 0.001f && trSlow > 1.0e-14f)
        {
            const float rr = juce::jlimit (1.0f, 4.0f, trFast / trSlow);
            /* −100…0…+100，0 是中性。正侧抬、负侧压，用倒数让两端对称：
               +100 % ⇒ 乘 rr，−100 % ⇒ 乘 1/rr，同一套 rr 两边互逆。 */
            sineTransGain = (tr >= 0.0f) ? 1.0f + tr * (rr - 1.0f)
                                         : 1.0f / (1.0f + (-tr) * (rr - 1.0f));
        }
        else sineTransGain = 1.0f;
    }

    /* ---- Smooth：峰间幅度平滑 ----
       正弦组的金属味主要来自相邻峰幅度忽大忽小（峰在 bin 之间跳）。
       按频率对每个峰做 ±0.4 倍频程的高斯加权平均，把这种跳动抹软。
       峰的位置不动，只动幅度 —— 动位置会听成走音。 */
    {
        const float sm = sineSmooth.load();
        if (sm > 0.001f)
        {
            /* 0…100 %，只能往正走：0 不作用，100 把每个峰完全拉到邻域平均。
               峰的位置不动，只动幅度 —— 动位置会听成走音。 */
            const float sig = 0.25f;
            const float win = 0.40f;
            int idx[kMaxPartials], n = 0;
            for (int i = 0; i < kMaxPartials; ++i)
                if (partials[i].active) idx[n++] = i;

            std::sort (idx, idx + n, [this] (int a, int b)
                       { return partials[a].freq < partials[b].freq; });

            float amp[kMaxPartials];
            for (int i = 0; i < n; ++i) amp[i] = partials[idx[i]].ampNow;

            for (int i = 0; i < n; ++i)
            {
                const float fi = partials[idx[i]].freq;
                float acc = 0.0f, wsum = 0.0f;

                for (int j = i; j >= 0; --j)
                {
                    const float oct = std::log2 (partials[idx[j]].freq / fi);
                    if (oct < -win) break;
                    const float w = std::exp (-(oct / sig) * (oct / sig));
                    acc += amp[j] * w;
                    wsum += w;
                }
                for (int j = i + 1; j < n; ++j)
                {
                    const float oct = std::log2 (partials[idx[j]].freq / fi);
                    if (oct > win) break;
                    const float w = std::exp (-(oct / sig) * (oct / sig));
                    acc += amp[j] * w;
                    wsum += w;
                }

                const float avg = (wsum > 1.0e-9f) ? acc / wsum : amp[i];
                partials[idx[i]].ampNow = juce::jmax (0.0f, amp[i] + (avg - amp[i]) * sm);
            }
        }
    }
}

/* 正弦组的发声：直接按频率与幅度写进重叠缓冲，不走 IFFT */
void VocoderEngine::synthSines()
{
    const int N = fftSize;
    const int nCh = juce::jlimit (1, 2, activeChannels);
    const int base = chan[0].olaRead;

    for (auto& p : partials)
    {
        if (!p.active) continue;

        const int   binK = juce::jlimit (0, fftSize / 2,
                              (int) std::lround ((double) p.freq * (double) fftSize / sr));
        const int   bandK = juce::jlimit (0, kMaxBands - 1, p.band);
        const float g = (curveCount > 0 ? binGainLin[(size_t) binK] : bandGainLin[(size_t) bandK])
                      * lfoMul[(size_t) bandK];
        const double inc = kTwoPi * (double) p.freq / sr;
        const double phaseStart = (double) p.phase;

        double ph = phaseStart;
        int done = 0;
        while (done < N)
        {
            const int pos = (base + done) % N;
            const int run = juce::jmin (N - done, N - pos);

            for (int j = 0; j < run; ++j)
            {
                const int n = done + j;
                const float amp = (p.ampPrev + (p.ampNow - p.ampPrev) * ((float) n / (float) N))
                                  * g * sineTransGain;
                const float s = amp * lutSin (sinLut, ph) * window[(size_t) n] * kHannSumNorm;

                for (int ch = 0; ch < nCh; ++ch)
                    chan[ch].ola[(size_t) (pos + j)] += s;

                ph += inc;
                if (ph >= kTwoPi) ph -= kTwoPi;
            }
            done += run;
        }

        /* 下一帧的相位基准在 hop 之后，不是 N 之后 */
        p.phase = (float) wrapTwoPi (phaseStart + inc * (double) hop);
    }
}

void VocoderEngine::processFrame()
{
    const int N = fftSize;
    const int nb = numBins - 1;              /* 最高 bin 索引 = N/2 */
    constexpr float eps = 1e-9f;

    const bool  frz       = freeze.load();
    const int   nBands    = bandCount.load();
    /* 载波 Trim 的线性量与平方，比值归一要用它把 trim 剔除（原因见 ratioFull 处） */
    const float carTrimLin = juce::Decibels::decibelsToGain (carTrimDb.load());
    const float carTrimSq  = carTrimLin * carTrimLin;
    const float tilt      = levelTiltDb.load();   /* 电平条倾斜，不是 EQ */
    const bool  vintageNow = vintage.load();

    /* 复古档把带间过渡天然推宽一些 —— 模拟滤波器组的肩部本来就软 */
    const float bk        = juce::jlimit (0.0f, 1.0f, bandKCur + (vintageNow ? 0.45f : 0.0f));
    const bool  notchMode = bandKCur < 0.0f;

    const int  cmode = carrierType.load();
    const int  rmode = resynthMode.load();
    const bool cross = (cmode == CarResynth && rmode == RsCross);
    const bool sine  = (cmode == CarResynth && rmode == RsSine);

    /* ---------- 1. 分析：两通道各做一次 FFT，留下幅度 ---------- */
    for (int ch = 0; ch < activeChannels; ++ch)
    {
        auto& c = chan[ch];
        auto& dst = (ch == 0) ? magA : magB;

        for (int i = 0; i < N; ++i)
        {
            const int idx = (c.ringWrite + i) % N;
            modFft[(size_t) i] = c.modRing[(size_t) idx] * window[(size_t) i];
        }
        for (int i = N; i < 2 * N; ++i)
            modFft[(size_t) i] = 0.0f;

        fft->performRealOnlyForwardTransform (modFft.data());

        for (int k = 0; k <= nb; ++k)
        {
            const float re = modFft[(size_t) (2 * k)];
            const float im = modFft[(size_t) (2 * k + 1)];
            dst[(size_t) k] = std::sqrt (re * re + im * im);
        }
    }
    if (activeChannels < 2)
        std::copy (magA.begin(), magA.begin() + (nb + 1), magB.begin());

    /* ---------- 1b. 逐带门限（Gate） ----------
       位置在包络跟随之前：门限的开关斜率交给 Attack/Release 去抹平，
       所以 Gate 自己不需要长时值参数。
       判门用 L/R 的带功率取 max —— 两声道独立判门会让声像来回漂。
       检测走的是未门限的 magA/magB，浊音检测那一路不受影响。 */
    float bandGate[kMaxBands];
    {
        const bool gateOn = gateDb.load() > -89.5f;
        for (int b = 0; b < kMaxBands; ++b)
            bandGate[b] = 1.0f;

        /* 逐带功率：门限要用它，带矩阵也要用它，所以门限关着也得算。
           按三角权重分给相邻两根带 —— 于是「这根带有多响」是交叠窗口里的
           加权结果，不是互不相交的方块。再乘回本带自己的 bin 数，
           量纲仍是「这根带的能量」，门限那套 −4 dB/oct 校准不用重标。 */
        float e[kMaxBands] {};
        for (int k = 0; k <= nb; ++k)
        {
            const float pa = magA[(size_t) k] * magA[(size_t) k];
            const float pb = magB[(size_t) k] * magB[(size_t) k];
            const float p  = juce::jmax (pa, pb);
            e[binB0[(size_t) k]] += p * binW0[(size_t) k];
            e[binB1[(size_t) k]] += p * binW1[(size_t) k];
        }

        /* Σ|X|² ÷ (N · Σw²) 就是这根带在时域上的功率 */
        const float sumW2 = 0.375f * (float) N;
        const float normDiv = (float) N * sumW2;

        float pw[kMaxBands] {};
        for (int b = 0; b < nBands; ++b)
        {
            const float raw = e[b] * ((float) bandCnt[(size_t) b]
                                      / juce::jmax (1.0f, bandWsum[(size_t) b])) / normDiv;
            if (gateOn)
                bandGate[b] = gateGainFor (raw, bandCenterHz (b, nBands));

            /* 带矩阵看的就是「门限之后」的包络：门关掉多少，那一格就暗多少 */
            pw[b] = raw * bandGate[b] * bandGate[b];
        }

        float refP = 0.0f;
        for (int b = 0; b < nBands; ++b) refP += pw[b];
        updateBinMeter (magA, nb, refP);
    }

    /* ---------- 2. Attack / Release：逐 bin 的包络跟随 ----------
       必须逐 bin 而不是「带内比例」：门关到底时瞬时幅度为零，
       任何比例都乘不出声音，包络就跟不下去（release 会失效）。 */
    const float dt = (float) ((double) hop / sr);
    const float aT = juce::jmax (0.0005f, attackMs.load()  * 0.001f);
    const float rT = juce::jmax (0.0005f, releaseMs.load() * 0.001f);
    const float aC = 1.0f - std::exp (-dt / aT);
    const float rC = 1.0f - std::exp (-dt / rT);

    /* 包络跟随换成斜率限速（vocadayoo 的 slop~）：一帧最多走 dt / 时间，
       也就是「满刻度 1.0 用 aT 秒走完」。指数包络在慢时值上和它几乎重合，
       但快起音比它软 —— 辅音糊掉一半是这个原因。
       限速必须有绝对刻度：先把 |X| 归成「满刻度正弦 = 1.0」（Hann 相干增益 N/4），
       否则幅度上千的信号一帧只走一点点，包络跟不动。 */
    const float aStep = dt / aT;
    const float rStep = dt / rT;
    const float magUnit = 4.0f / (float) N;

    /* 跟随感：同一个量（幅度包络），三种走法。
       软 = 斜率限速（现状，vocadayoo 的 slop~）；
       中 = 指数 A/R，快起音比限速软一点；
       利 = 功率域平滑再开方 —— 零相位功率包络的离散版，对相位不敏感、起音更硬。 */
    const int flw = flwAxis.load();

    if (flw == FlwMellow)
    {
        for (int k = 0; k <= nb; ++k)
        {
            const float gk = bandGate[binBand[(size_t) k]];

            const float a = magA[(size_t) k] * gk * magUnit;
            envA[(size_t) k] += juce::jlimit (-rStep, aStep, a - envA[(size_t) k]);

            const float b = magB[(size_t) k] * gk * magUnit;
            envB[(size_t) k] += juce::jlimit (-rStep, aStep, b - envB[(size_t) k]);
        }
    }
    else if (flw == FlwBal)
    {
        /* Balanced 时间常数 ×0.85：从 0.7 往 Origin 退一小步，起音仍比默认硬一点，
           但仍是指数 A/R，不是 Sharp 的功率域 —— 形式不变，只推系数。 */
        const float aCb = 1.0f - std::exp (-dt / (aT * 0.85f));
        const float rCb = 1.0f - std::exp (-dt / (rT * 0.85f));
        for (int k = 0; k <= nb; ++k)
        {
            const float gk = bandGate[binBand[(size_t) k]];

            const float a = magA[(size_t) k] * gk * magUnit;
            float& ea = envA[(size_t) k];
            ea += (a > ea ? aCb : rCb) * (a - ea);

            const float b = magB[(size_t) k] * gk * magUnit;
            float& eb = envB[(size_t) k];
            eb += (b > eb ? aCb : rCb) * (b - eb);
        }
    }
    else
    {
        for (int k = 0; k <= nb; ++k)
        {
            const float gk = bandGate[binBand[(size_t) k]];

            const float a = magA[(size_t) k] * gk * magUnit;
            float& ea = envA[(size_t) k];
            float& pa = powEnvA[(size_t) k];
            if (pa <= 0.0f) pa = ea * ea;      /* 从别的档切进来时接上，别从零起 */
            pa += (a * a > pa ? aC : rC) * (a * a - pa);
            ea = std::sqrt (juce::jmax (0.0f, pa));

            const float b = magB[(size_t) k] * gk * magUnit;
            float& eb = envB[(size_t) k];
            float& pb = powEnvB[(size_t) k];
            if (pb <= 0.0f) pb = eb * eb;
            pb += (b * b > pb ? aC : rC) * (b * b - pb);
            eb = std::sqrt (juce::jmax (0.0f, pb));
        }
    }

    /* ---------- 3. 带功率：调制侧（每通道）、载波侧（合成时算） ---------- */
    if (!sine)
    {
        bandPower (envA, bandPowMod[0], nb, nBands);
        bandPower (envB, bandPowMod[1], nb, nBands);
    }
    /* 逐 bin 调制功率：Cross 要用它做瞬时对齐；Enhance 的谱形校准也要用它当参考，
       所以增强开着时即使不是 Cross 也得算一份。 */
    if (cross || carrierEnhance.load())
    {
        smoothPower (envA, envPModA, nb);
        smoothPower (envB, envPModB, nb);
    }

    /* ---------- 3c. 清音检测：谱平坦度 ----------
       浊音有谐波结构，几何平均远小于算术平均 → 平坦度低；
       摩擦音像噪声，两者接近 → 平坦度高。比值开方后归到 0…1。 */
    if (unvAmount.load() > 0.0001f || unvDepth.load() > 0.0001f)
    {
        double sumLog = 0.0, sumLin = 0.0;
        int cnt = 0;
        const int step = nb > 400 ? 2 : 1;

        for (int k = 4; k <= nb; k += step)
        {
            const float p = 0.5f * (magA[(size_t) k] * magA[(size_t) k]
                                  + magB[(size_t) k] * magB[(size_t) k]) + 1e-12f;
            sumLog += std::log ((double) p);
            sumLin += (double) p;
            ++cnt;
        }

        float flat = 0.0f;
        if (cnt > 0 && sumLin > 0.0)
        {
            const double geo = std::exp (sumLog / (double) cnt);
            const double ari = sumLin / (double) cnt;
            flat = (float) juce::jlimit (0.0, 1.0, std::sqrt (geo / ari));
        }

        /* Sens 越高，阈值越低 → 越容易判成清音 */
        updateUnv (flat);
    }
    else
    {
        unvDetect += 0.15f * (0.0f - unvDetect);
    }

    /* ---------- 4. LFO ---------- */
    updateLfo (nBands);

    /* 写回基础增益平滑后的值（不含 LFO，LFO 要鲜锐不能被打磨）。
       有曲线时逐 bin 处理：曲线本身就是全分辨率的，Tilt 在 dB 域叠加。 */
    const bool useCurve = curveCount > 0;

    if (useCurve)
    {
        for (int k = 0; k <= nb; ++k)
        {
            const float db = juce::jlimit (-60.0f, 12.0f,
                                           binCurveDb[(size_t) k] + tilt * binTiltW[(size_t) k]);
            const float target = juce::Decibels::decibelsToGain (db);
            binGainLin[(size_t) k] += 0.23f * (target - binGainLin[(size_t) k]);
        }
    }
    else
    {
        for (int b = 0; b < nBands; ++b)
        {
            const float u = nBands > 1 ? (float) b / (float) (nBands - 1) : 0.0f;
            const float db = bandGainDb[b].load() + tilt * (2.0f * u - 1.0f);
            const float target = juce::Decibels::decibelsToGain (juce::jlimit (-60.0f, 12.0f, db));
            bandGainLin[(size_t) b] += 0.23f * (target - bandGainLin[(size_t) b]);
        }
    }

    /* 冻结时保存的就是当前这一帧的包络（跨通道平均，保持立体声稳定） */
    if (!frz)
    {
        for (int b = 0; b < nBands; ++b)
            frozenBandPow[b] = 0.5f * (bandPowMod[0][b] + bandPowMod[1][b]);

        if (cross)
            for (int k = 0; k <= nb; ++k)
                frozenEnvP[(size_t) k] = 0.5f * (envPModA[(size_t) k] + envPModB[(size_t) k]);
    }

    /* ---------- 3b：正弦组 ---------- */
    if (sine)
    {
        for (int k = 0; k <= nb; ++k)
            monoMag[(size_t) k] = 0.5f * (magA[(size_t) k] + magB[(size_t) k]);

        if (!frz)
            updatePartials (monoMag.data(), nb, aC, rC);

        synthSines();
        return;
    }

    /* ---------- 5. 合成：换幅度、保相位、重叠相加 ---------- */
    for (int ch = 0; ch < activeChannels; ++ch)
    {
        auto& c = chan[ch];
        const auto& envP = (ch == 0) ? envPModA : envPModB;
        const float* bandP = bandPowMod[ch];

        for (int i = 0; i < N; ++i)
        {
            const int idx = (c.ringWrite + i) % N;
            carFft[(size_t) i] = c.carRing[(size_t) idx] * window[(size_t) i];
        }
        for (int i = N; i < 2 * N; ++i)
            carFft[(size_t) i] = 0.0f;

        fft->performRealOnlyForwardTransform (carFft.data());

        for (int k = 0; k <= nb; ++k)
        {
            const float cr = carFft[(size_t) (2 * k)];
            const float ci = carFft[(size_t) (2 * k + 1)];
            carMag[(size_t) k] = std::sqrt (cr * cr + ci * ci);
        }

        /* 载波侧也走同一套 Attack/Release 检测。
           以前调制用平滑包络、载波用瞬时幅度，两边统计量不同 —— 同一个信号
           进去出来能差 1.5 dB，而且换个快慢时值响度还会跟着飘。 */
        auto& ec = envC[ch];
        for (int k = 0; k <= nb; ++k)
        {
            const float a = carMag[(size_t) k] * magUnit;
            ec[(size_t) k] += juce::jlimit (-rStep, aStep, a - ec[(size_t) k]);
        }

        if (cross)
            smoothPower (ec, carBandPow, nb);        /* 3a：1/3 倍频程 */
        else
            bandPower (ec, bandPowCar, nb, nBands);   /* 噪声 / 外源：按柱分带 */

        const float dNow = depth.load();
        const int   alnNow = alnActive;   /* 淡变期间不动：比值跟着 alnActive 走 */

        /* Enhance = 载波谱形校准，参考「调制信号自己的长期谱」。
           带级整体已经由 ratio 对齐到调制带功率，所以这里只取「带内偏差」——
           整份比值再补一次会变成双重补偿，声音会过亮过薄。
           时间常数 0.4 s：校准的是谱的体质，不是这一帧的内容。 */
        const bool calOn = carrierEnhance.load() && !cross;

        /* 统计量只维护一条，左右取 mid，两个通道共用 —— 修「L 检测当全部」造成的声像飘移。
           旧版用通道 0 的谱算，这条从中声道量出的 EQ 施加到两边；立体声载波左右内容不同时，
           同一条 EQ 落在两边不等量，声像就被慢慢推走。现在调制取 (A+B)/2、载波取 (envC[0]+envC[1])/2，
           左右施加的是对称的同一条，声像不动；单侧静音也只贡献一半，不会把统计量拽崩。
           R 的 envC 是上一 hop 的（ch==1 还没跑），差一个 hop 相对 0.4 s 时间常数可忽略。 */
        if (ch == 0)
        {
            const float aB = 1.0f - std::exp (-(float) hop / juce::jmax (1.0, (double) sr) / 0.40f);

            if (! calPrimed)
            {
                for (int k = 0; k <= nb; ++k)
                {
                    /* 调制侧存功率（包络的平方），和载波侧同为功率 ——
                       以前调制存幅度、载波存功率，开方后是 sqrt(幅度/功率)，
                       量纲不对，等于偏爱弱信号：4 kHz 的弱调制被抬得比 1 kHz 还多。
                       冻结谱 frozenEnvP 在存的时候已经是左右 mid，直接用。 */
                    const float ma = frz ? frozenEnvP[(size_t) k]
                                         : 0.5f * (envPModA[(size_t) k] + envPModB[(size_t) k]);
                    calModAvg[(size_t) k] = ma * ma;
                    const float c0 = 0.5f * (envC[0][(size_t) k] + envC[1][(size_t) k]);
                    calCarAvg[(size_t) k] = c0 * c0;
                }
                calPrimed = true;
            }
            else
            {
                for (int k = 0; k <= nb; ++k)
                {
                    const float ma = frz ? frozenEnvP[(size_t) k]
                                         : 0.5f * (envPModA[(size_t) k] + envPModB[(size_t) k]);
                    const float mP = ma * ma;
                    /* 载波用 envC 的平方：bandPowCar 是「带的」功率，同一带内所有 bin 同值，
                       拿它做 bin 级校准会退化成带级，和 ratio 重复。envC 才是逐 bin 的。
                       左右各取一份再平均，得到中声道的逐 bin 载波包络。 */
                    const float cc = 0.5f * (envC[0][(size_t) k] + envC[1][(size_t) k]);
                    const float cP = cc * cc;
                    calModAvg[(size_t) k] += aB * (mP - calModAvg[(size_t) k]);
                    calCarAvg[(size_t) k] += aB * (cP - calCarAvg[(size_t) k]);
                }
            }

            for (int k = 0; k <= nb; ++k)
            {
                const float gg = std::sqrt ((calModAvg[(size_t) k] + 1.0e-12f)
                                            / (calCarAvg[(size_t) k] + 1.0e-12f));
                calG[(size_t) k] = juce::jlimit (1.0e-3f, 1.0e3f, gg);
            }

            if (calOn)
            {
                /* 带内平均取对数域（等于几何平均）。算术平均会把窄带峰摊薄：
                   一个带里 17 个 bin、只有 1 个是峰时，算术平均把 3.2 摊成 0.19，
                   校准只剩 1.2 倍，几乎白做。对数域平均保留峰的「分量」。 */
                float sumB[kMaxBands] {};
                int   cntB[kMaxBands] {};
                for (int k = 0; k <= nb; ++k)
                {
                    const int b = juce::jlimit (0, kMaxBands - 1, binB0[(size_t) k]);
                    sumB[b] += std::log (calG[(size_t) k]);
                    ++cntB[b];
                }
                for (int b = 0; b < kMaxBands; ++b)
                    if (cntB[b] > 0) sumB[b] = std::exp (sumB[b] / (float) cntB[b]);

                for (int k = 0; k <= nb; ++k)
                {
                    const int b = juce::jlimit (0, kMaxBands - 1, binB0[(size_t) k]);
                    const float avg = (cntB[b] > 0) ? sumB[b] : 1.0f;
                    calRel[(size_t) k] = juce::jlimit (0.25f, 4.0f, calG[(size_t) k] / juce::jmax (1.0e-3f, avg));
                }
            }
        }

        float pSum = 0.0f, pWet = 0.0f;   /* 校准前后的谱功率，守恒用 */
        for (int k = 0; k <= nb; ++k)
        {
            const float magC = carMag[(size_t) k];
            const int   b0   = binB0[(size_t) k];
            const int   b1   = binB1[(size_t) k];
            const float f    = binFrac[(size_t) k];

            /* Band Width：100 % 时每根 bin 只用自己那根柱子的增益（阶梯）；
               >100 % 向下一根柱子线性过渡（频谱曲线变连续）；
               <100 % 反过来，在带与带的边界压出凹陷，形成缝隙。
               有曲线时增益本身是全分辨率的，这一档改去控制「包络」的带间过渡，
               所以听感上的台阶/缝隙还在，只是位置从增益挪到了元音形态上。 */
            const float edge = juce::jmin (f, 1.0f - f) * 2.0f;   /* 0 边界 · 1 中心 */
            const float nf   = 1.0f + bandKCur * (1.0f - edge);
            const float ew   = useCurve ? f * juce::jmax (0.0f, bk) : 0.0f;

            float g, lm;
            if (useCurve)
                g = binGainLin[(size_t) k];
            else if (notchMode)
                g = bandGainLin[(size_t) b0] * nf;
            else
            {
                const float w = f * bk;
                g = bandGainLin[(size_t) b0] * (1.0f - w) + bandGainLin[(size_t) b1] * w;
            }

            if (notchMode)
                lm = lfoMul[(size_t) b0] * nf;
            else
            {
                const float w = f * bk;
                lm = lfoMul[(size_t) b0] * (1.0f - w) + lfoMul[(size_t) b1] * w;
            }

            /* 输出 = |C| × sqrt(调制包络功率 / 载波同处功率)
               展开就是「包络盖在载波上」：载波自己的谐波纹理原样留着，
               带内能量对齐，不会随带宽变薄。 */
            float modP, carP;
            if (cross)
            {
                modP = frz ? frozenEnvP[(size_t) k] : envP[(size_t) k];
                carP = carBandPow[(size_t) k];
            }
            else
            {
                modP = frz ? frozenBandPow[b0] : bandP[b0];
                carP = bandPowCar[b0];

                if (ew > 0.0f)
                {
                    const float modP1 = frz ? frozenBandPow[b1] : bandP[b1];
                    const float carP1 = bandPowCar[b1];
                    modP += (modP1 - modP) * ew;
                    carP += (carP1 - carP) * ew;
                }

                if (useCurve && notchMode)
                    modP *= nf;
            }

            /* 比值上限：8（+18 dB）时，载波在某根带里几乎没有能量而调制侧有内容，
               就把那格底噪放大 18 dB —— 「每根空带都在响」的来源。收到 6（+15.6 dB），
               既留够暗侧链的补偿余量，又不至于炸；真正的过冲由输出软膝兜住。 */
            /* carP 是「乘过 trim 的」载波功率，比值要对回未 trim 的量，
               否则 trim 会被归一原样除回去，旋钮等于没接线。 */
            /* 对齐那根轴：三种「多大程度上强迫输出谱等于人声谱」的写法。
                 Silky（默认，现状）= 逐 bin 比值，载波只交相位与纹理；
                 Balanced        = 不除载波，改乘固定斜坡 √(f/1k)（simple 那套）；
                 Original        = 连斜坡也不给，输出就是「载波 × 包络」（voclib）。
               后两档不出现 carTrimSq：载波电平本来就该原样放行，trim 直接起作用。 */
            float ratioFull;
            if (alnNow == AlnSilky)
            {
                ratioFull = juce::jlimit (0.0f, 6.0f,
                                          std::sqrt (modP * carTrimSq / (carP + 1e-12f)));
            }
            else
            {
                const float modAmp = std::sqrt (juce::jmax (0.0f, modP));
                float r = modAmp;
                if (alnNow == AlnBal)
                {
                    /* Balanced = 斜坡：指数 0.6（原 0.5 是 √）。
                       0.5 = 完全不归一的老 simple；1.0 ≈ Silky 的逐 bin 比值。
                       0.6 是从 0.7 往 Origin 退一小步，仍偏 Nuance 一侧。 */
                    const float hz = (float) k * (float) sr / (float) fftSize;
                    r *= std::pow (juce::jmax (20.0f, hz) / 1000.0f, 0.6f);
                }
                ratioFull = juce::jlimit (0.0f, 6.0f, r);
            }
            /* Depth：把比值朝 1 收。0 % ⇒ 每带增益恒为 1，输出就是载波本身；
               100 % ⇒ 完全跟随调制包络。中间走 dB 域（原因见 depthGain）。 */
            const float ratio = depthGain (ratioFull, dNow);
            /* 校准开的时候，频率权重换成「调制谱 / 载波谱」的带内偏差。
               binFreqG 原本是固定粉噪补平 —— 那是校准到「平」，
               而这里校准到「调制」，两者做的是同一件事，不该同时存在。 */
            /* 先只留「载波 × 比值」，形状（逐带增益 / LFO / 掩码）暂存到 formGain。
               Cross 的深度要拿「只有包络」的那一版跟它比，所以形状晚一点再乘。 */
            formGain[(size_t) k] = g * lm * binMask[(size_t) k];
            binBase[(size_t) k]  = magC * ratio;
            /* 带内全平：0 % 变成纯粹的「带通器」，一点纹理都没有，
               和 100 % 的载波颗粒才拉得开。 */
            const float cntB  = (float) juce::jmax (1, bandCnt[(size_t) b0]);
            const float flatP = (frz ? frozenBandPow[b0] : bandP[b0])
                                * carTrimSq / cntB;
            formEnv[(size_t) k]  = std::sqrt (juce::jmax (0.0f, flatP)) / magUnit;
        }

        /* Cross 的深度：载波在带内的「谐波细部」保留多少。
           100 % ⇒ 全分辨率的载波谱形（纹理全在）；
           0   ⇒ 只剩 1/3 倍频程的谱包络，细部被抹平，听上去是纯带通声码器。
           以前这旋钮是把整条谱乘一个常数，0 % 等于原样放行载波（等于没声码化），
           那不是「Cross 的深度」，是「声码器的干湿」。
           这里不去另算一个「平坦幅度」，而是把输出本身平滑一遍再混 ——
           两端量纲天然一致，不会出现 0 % 那头轻几十 dB 的事。 */
        const float dtX = (float) hop / (float) juce::jmax (1.0, sr);
        const float aX  = 1.0f - std::exp (-dtX / 0.025f);
        crossMixSm += aX * ((cross ? crossMix.load() : 1.0f) - crossMixSm);
        const float xmNow = crossMixSm;
        phaseAmtSm += aX * (phaseAmt.load() - phaseAmtSm);
        const float phNow = phaseAmtSm;

        if (cross)
        {
            const float xm = xmNow;
            if (xm < 0.999f)
            {
                /* 两端先对齐总功率，否则 0 % 那头会凭空响 10 dB ——
                   「只有包络」用的是调制侧的能量，载波里没内容的格子它照样出声。 */
                float e0 = 0.0f, e1 = 0.0f;
                for (int k = 0; k <= nb; ++k)
                {
                    const float b = binBase[(size_t) k];
                    const float f = formEnv[(size_t) k];
                    e0 += b * b;
                    e1 += f * f;
                }
                const float gs = (e1 > 1.0e-20f) ? std::sqrt (e0 / e1) : 1.0f;

                for (int k = 0; k <= nb; ++k)
                    binBase[(size_t) k] = binBase[(size_t) k] * xm
                                          + formEnv[(size_t) k] * gs * (1.0f - xm);
            }
        }

        for (int k = 0; k <= nb; ++k)
            binBase[(size_t) k] *= formGain[(size_t) k];

        /* 共振峰搬移：把输出谱的包络整体沿频率轴挪，包络里的细节（载波纹理）不动。
           增益 = 搬移后位置的包络 / 本位置的包络；最后整体归一，所以只改音色不改响度。
           包络取 ±0.12 倍频程的对数域均值 —— 再宽就把共振峰自身抹平了。 */
        {
            const float fSt = formantSt.load();
            if (std::abs (fSt) > 0.05f)
            {
                constexpr float kOct = 0.12f;
                const float r   = std::pow (2.0f, fSt / 12.0f);
                const float wHi = std::pow (2.0f, kOct);
                const float wLo = 1.0f / wHi;

                cum[0] = 0.0f;
                for (int k = 0; k <= nb; ++k)
                    cum[(size_t) (k + 1)] = cum[(size_t) k]
                                            + std::log (binBase[(size_t) k] + 1.0e-12f);

                for (int k = 0; k <= nb; ++k)
                {
                    const int lo = juce::jmax (0,  (int) std::floor ((float) k * wLo));
                    const int hi = juce::jmin (nb, (int) std::ceil  ((float) k * wHi));
                    formEnv[(size_t) k] = (cum[(size_t) (hi + 1)] - cum[(size_t) lo])
                                          / (float) juce::jmax (1, hi - lo + 1);
                }

                for (int k = 0; k <= nb; ++k)
                {
                    const float x  = (float) k / r;
                    const int   j0 = juce::jlimit (0, nb, (int) std::floor (x));
                    const int   j1 = juce::jmin (nb, j0 + 1);
                    const float fr = juce::jlimit (0.0f, 1.0f, x - (float) j0);
                    const float eS = formEnv[(size_t) j0]
                                     + (formEnv[(size_t) j1] - formEnv[(size_t) j0]) * fr;
                    formGain[(size_t) k] = std::exp (juce::jlimit (-1.1f, 1.1f,
                                                    eS - formEnv[(size_t) k]));
                }

                float p0 = 0.0f, p1 = 0.0f;
                for (int k = 0; k <= nb; ++k)
                {
                    const float b  = binBase[(size_t) k];
                    const float gg = b * formGain[(size_t) k];
                    p0 += b * b;
                    p1 += gg * gg;
                }
                const float gs = (p1 > 1.0e-20f) ? std::sqrt (p0 / p1) : 1.0f;

                for (int k = 0; k <= nb; ++k)
                    binBase[(size_t) k] *= formGain[(size_t) k] * gs;
            }
        }

        for (int k = 0; k <= nb; ++k)
        {
            const float base = binBase[(size_t) k];
            const float r    = calRel[(size_t) k];
            pSum += base * base;
            pWet += base * r * base * r;
        }

        if (cross)
        {
            /* Cross 的输出不走「增益 × 载波 FFT」那条路。
               那条路有个致命限制：载波若是几根正弦，空 bin 的 carFft 恒为 0，
               任何增益乘上去还是 0 —— 所谓「0 % 把带内拉平」根本做不到，
               深度旋钮自然听起来像没接线。这里直接把目标幅度写进复谱：
               有能量的 bin 沿用载波相位，空 bin 补一个逐帧变化的伪相位，
               于是 0 % 真的能自己长出带内能量（纯带通声码器的那种底噪），
               100 % 则与原来的增益写法逐字等价。 */
            /* 深度接近满值时把 flatMix 钉成 0：不给空 bin 留一丝伪相位能量，
               否则 100 % 那头会自己长出一层底噪，把载波线的对比冲淡。 */
            const float flatMix = (xmNow > 0.999f) ? 0.0f : (1.0f - xmNow);
            phSeed += 0x9E3779B9u;

            for (int k = 0; k <= nb; ++k)
            {
                const float re  = carFft[(size_t) (2 * k)];
                const float im  = carFft[(size_t) (2 * k + 1)];
                const float mag = std::sqrt (re * re + im * im);
                const float amp = binBase[(size_t) k] * binFreqG[(size_t) k];

                /* 阈值要用「相对目标幅度」而不是绝对零：加窗之后纯正弦也会
                   往每个 bin 漏一点能量，那些泄漏值远大于 1e-7，却根本不算载波内容。
                   低于目标 2 % 就当空 bin，给它补一个自己的相位。 */
                const bool hasEnergy = mag > amp * 0.02f;
                float pr, pi;
                if (hasEnergy)
                {
                    pr = re / mag; pi = im / mag;
                }
                else
                {
                    uint32_t h = (uint32_t) k * 2654435761u ^ phSeed;
                    h ^= h >> 13; h *= 1274126177u; h ^= h >> 16;
                    const float a = 6.2831853f * (float) (h & 0xffffu) / 65536.0f;
                    pr = std::cos (a); pi = std::sin (a);
                }

                /* 相位随机量：把每个 bin 的相位沿最短弧转到一个属于自己的伪随机角。
                   0 = 保持原相位（相干，瞬态清楚）；1 = 全随机（冲激被抹掉，声音散开）。
                   只改相位不改幅度，所以谱包络与电平一动不动。 */
                if (phNow > 0.0005f)
                {
                    uint32_t hr = (uint32_t) k * 2246822519u ^ (phSeed ^ 0x85ebca6bu);
                    hr ^= hr >> 15; hr *= 2246822519u; hr ^= hr >> 13;
                    const float ar = 6.2831853f * (float) (hr & 0xffffu) / 65536.0f;
                    const float a0 = std::atan2 (pi, pr);
                    float dA = ar - a0;
                    while (dA >  3.14159265f) dA -= 6.28318531f;
                    while (dA <= -3.14159265f) dA += 6.28318531f;
                    const float a2 = a0 + dA * phNow;
                    pr = std::cos (a2); pi = std::sin (a2);
                }

                const float aOut = hasEnergy ? amp : amp * flatMix;
                carFft[(size_t) (2 * k)]     = aOut * pr;
                carFft[(size_t) (2 * k + 1)] = aOut * pi;
            }

            /* 负频率取共轭，IFFT 出来才是实信号 */
            for (int k = 1; k < nb; ++k)
            {
                carFft[(size_t) (2 * (N - k))]     =  carFft[(size_t) (2 * k)];
                carFft[(size_t) (2 * (N - k) + 1)] = -carFft[(size_t) (2 * k + 1)];
            }
        }
        else
        {
            if (calOn)
            {
                /* 校准换掉了频响，整条谱的能量会跟着漂 —— 以前开关一按就是整体 +7 dB，
                   混音里等于偷偷改音量。这里按「不含校准的幅度」加权，
                   让 Σ 功率在乘 calRel 前后相等，剩下才是真正的形状差。 */
                const float cs = (pWet > 1.0e-20f) ? std::sqrt (pSum / pWet) : 1.0f;
                for (int k = 0; k <= nb; ++k)
                    scale[(size_t) k] = binBase[(size_t) k]
                                        * juce::jlimit (0.25f, 4.0f, calRel[(size_t) k] * cs)
                                        / (carMag[(size_t) k] + eps);
            }
            else
            {
                for (int k = 0; k <= nb; ++k)
                    scale[(size_t) k] = binBase[(size_t) k] * binFreqG[(size_t) k]
                                        / (carMag[(size_t) k] + eps);
            }

            for (int k = 1; k < nb; ++k)   /* 负频率镜像，保证 IFFT 出来是实信号 */
                scale[(size_t) (N - k)] = scale[(size_t) k];

            for (int k = 0; k < N; ++k)
            {
                carFft[(size_t) (2 * k)]     *= scale[(size_t) k];
                carFft[(size_t) (2 * k + 1)] *= scale[(size_t) k];
            }
        }

        fft->performRealOnlyInverseTransform (carFft.data());

        for (int i = 0; i < N; ++i)
            c.ola[(size_t) ((c.olaRead + i) % N)] += carFft[(size_t) i] * window[(size_t) i] * kOverlapNorm;
    }
}

/* 切档时只清积分器。包络与慢检测（bdEnvRef / bdModMs / bdCarMs 等）留着 ——
   它们是幅度估计，不会把旧波形和新系数乘出尖峰，留着还能让淡入那 7 ms
   一结束就有完整的声音，不用等包络重新爬。 */
void VocoderEngine::clearBandState()
{
    for (int ch = 0; ch < 2; ++ch)
        for (int s = 0; s < kMaxStages; ++s)
            for (int b = 0; b < kMaxBands; ++b)
            {
                bdMZ1[ch][s][b] = bdMZ2[ch][s][b] = 0.0f;
                bdCZ1[ch][s][b] = bdCZ2[ch][s][b] = 0.0f;
            }
}

/* 逐带归一。用 alnActive（正在生效的那一档）而不是原子值 ——
   淡变期间它不动，比值就不动；淡到静音那一刻它换掉、这个函数立刻跟着跑一遍，
   等淡回来时增益已经是新的了。 */
void VocoderEngine::updateBandNorm()
{
    const float carTrimLin = juce::Decibels::decibelsToGain (carTrimDb.load());

    for (int b = 0; b < bdBands; ++b)
    {
        /* 输出带能量 = 载波带能量 × 包络均方 × 归一²，
           要它等于调制带能量，归一就是 sqrt(调制/载波) / 包络 RMS */
        /* 载波与包络都取左右 mid：原版只用 bdCarMs[0] / bdEnvMs（L），
           立体声载波左右不平衡时，归一值按 L 算再施加到两边，声像会被拉偏。 */
        const float carRms = std::sqrt (juce::jmax (0.0f, 0.5f * (bdCarMs[0][b] + bdCarMs[1][b])));
        const float envRms = std::sqrt (juce::jmax (0.0f, 0.5f * (bdEnvMs[0][b] + bdEnvMs[1][b])));
        const float modRms = std::sqrt (juce::jmax (0.0f, bdModMs[b]));
        const float den    = carRms * envRms;

        /* 对齐三档（和 STFT 侧同一套语义）：
           Silky（默认，现状）= 逐带 RMS 匹配，输出谱 = 人声谱；
           Balanced = 不除载波，改乘固定斜坡 √(fc/1k)（simple 那套）；
           Original = 连斜坡也不给，输出就是「载波 × 包络」（voclib）。
           后两档不乘 carTrimLin —— 载波电平本来就该原样放行。 */
        float nrm;
        if (alnActive == AlnSilky)
        {
            /* 乘 carTrimLin：把 trim 从归一里剔掉，否则载波一拧归一就跟着变，白拧 */
            nrm = (modRms > 1.0e-5f && den > 1.0e-9f)
                    ? juce::jlimit (0.0f, 8.0f,
                        0.565f * bdBwComp * carTrimLin * modRms / den)
                    : 0.0f;
        }
        else if (alnActive == AlnBal)
        {
            nrm = (modRms > 1.0e-5f)
                    ? juce::jlimit (0.0f, 8.0f,
                        0.565f * bdBwComp * modRms * bdAlnG[b])
                    : 0.0f;
        }
        else
        {
            nrm = (modRms > 1.0e-5f)
                    ? juce::jlimit (0.0f, 8.0f, 0.565f * bdBwComp * modRms)
                    : 0.0f;
        }
        /* Depth：0 % 时归一量恒为 1 ⇒ 每带原样放行载波。
           同样走 dB 域，否则滤波组这边最后一格旋钮才起作用。 */
        bdCarNorm[b] = depthGain (nrm, depth.load());
    }
}

/* 滤波组的一个样本：每个带两路带通（调制 / 载波）+ 包络相乘。
   调制那路整流后做 Attack/Release 跟随，乘到载波那路的带通输出上，
   所有带相加。TPS SVF 的 band 输出峰增益是 1/k = Q，乘 k 归一到 1。 */
float VocoderEngine::bandSample (int ch, float m, float car, bool frz)
{
    const int nB = bdBands;
    const int stages = bdStages;
    const int flw = bdFlwNow;
    /* lean 不干预带内处理：Enhance 校准与共振峰搬移都是全局效果层，
       非 Internal 载波同样使用，同源精简不该把它们关掉。
       精简只在输出处淡出电平锚定，见 anchorG。 */
    float sum = 0.0f;

    for (int b = 0; b < nB; ++b)
    {
        /* --- 调制：N 级带通串联 → 整流 → 包络 ---
           每级输出乘自己的 k（SVF 的 band 峰增益是 1/k），N 级串完
           带内增益仍是 1，所以不需要额外的补偿量。 */
        float mv = m;
        for (int s = 0; s < stages; ++s)
        {
            const float a1 = bdSg1[s][b], a2 = bdSg2[s][b], a3 = bdSg3[s][b];
            const float v3 = mv - bdMZ2[ch][s][b];
            const float v1 = a1 * bdMZ1[ch][s][b] + a2 * v3;
            const float v2 = bdMZ2[ch][s][b] + a2 * bdMZ1[ch][s][b] + a3 * v3;
            bdMZ1[ch][s][b] = 2.0f * v1 - bdMZ1[ch][s][b];
            bdMZ2[ch][s][b] = 2.0f * v2 - bdMZ2[ch][s][b];
            mv = v1 * bdSgK[s][b];
        }

        const float rectRaw = std::abs (mv);

        /* 门限判门用的原始带能量（不带门限），每 hop 汇总一次 —— 只用 L，保持门限对称 */
        if (ch == 0)
            bdGateAcc[b] += rectRaw * rectRaw;

        /* 参考包络：必须看没被门限压过的样子，否则归一会把门限效果又算回去。
           左右各存一份（以前只有 L），归一与 Enhance 都取两声道 mid，
           立体声载波左右不平衡时声像才不会被 L 单独拉偏。 */
        {
            float& er = bdEnvRef[ch][b];
            if (flw == FlwMellow)   er += juce::jlimit (-bdRStep, bdAStep, rectRaw - er);
            else if (flw == FlwBal) er += (rectRaw > er ? bdFAC : bdFRC) * (rectRaw - er);
            else                    er = (rectRaw > er) ? rectRaw
                                                        : juce::jmax (0.0f, er - bdRStep);
        }

        const float rect = rectRaw * bdGate[b];
        if (! frz)
        {
            float& e = bdEnv[ch][b];
            /* 跟随感三档，语义和 STFT 侧同一套：
               软 = 斜率限速（现状）；中 = 指数 A/R；
               利 = 瞬时起 + 绝对刻度漏电 —— 低电平也很快落回去，颗粒最硬。 */
            if (flw == FlwMellow)   e += juce::jlimit (-bdRStep, bdAStep, rect - e);
            else if (flw == FlwBal) e += (rect > e ? bdFAC : bdFRC) * (rect - e);
            else                    e = (rect > e) ? rect : juce::jmax (0.0f, e - bdRStep);
        }

        /* --- 载波：同样 N 级 --- */
        float cv = car;
        for (int s = 0; s < stages; ++s)
        {
            const float a1 = bdSg1[s][b], a2 = bdSg2[s][b], a3 = bdSg3[s][b];
            const float w3 = cv - bdCZ2[ch][s][b];
            const float w1 = a1 * bdCZ1[ch][s][b] + a2 * w3;
            const float w2 = bdCZ2[ch][s][b] + a2 * bdCZ1[ch][s][b] + a3 * w3;
            bdCZ1[ch][s][b] = 2.0f * w1 - bdCZ1[ch][s][b];
            bdCZ2[ch][s][b] = 2.0f * w2 - bdCZ2[ch][s][b];
            cv = w1 * bdSgK[s][b];
        }

        const float cb = cv;
        const float eb = bdEnv[ch][b];

        /* 50 ms 功率检测：
             bdModMs：调制带多响 —— 门限/平坦度用，保持 L 单份（两声道共用，对称）。
             bdEnvMs：包络自己的均方（Attack/Release 抬成峰值保持，必须除掉）—— 左右各一份。
             bdCarMs：载波带多响 —— 本来就分通道。
           bdEnvMs 分通道后，归一与 Enhance 取 mid，不再让 L 独占检测。 */
        if (ch == 0)
            bdModMs[b] += bdMsC * (rect * rect - bdModMs[b]);
        bdEnvMs[ch][b] += bdMsC * (bdEnvRef[ch][b] * bdEnvRef[ch][b] - bdEnvMs[ch][b]);
        float& msq = bdCarMs[ch][b];
        msq += bdMsC * (cb * cb - msq);

        /* 逐带归一/曲线/LFO/频率权重 + Enhance 校准 + 共振峰搬移都是常规处理，
           lean 一律不碰；它只管输出处的全局电平锚定。 */
        sum += cb * eb * bdGain[b] * lfoMul[(size_t) b] * bdCarNorm[b] * bdFreqG[b]
               * bdCalRel[b] * bdFormG[b];
    }

    return sum * bdNorm * bdSepMakeup;
}

void VocoderEngine::process (juce::AudioBuffer<float>& buffer,
                             const juce::AudioBuffer<float>* sidechain)
{
    const int numSamples = buffer.getNumSamples();
    const int nch = juce::jmin (numChannels, buffer.getNumChannels());

    /* 窗长 / 带数要换，必须先把新尺寸落实，再读 N 与 H。
       否则这一块会用旧盘长写环形缓冲、按新盘长出帧 —— 前几个 hop 全是错位的。*/
    if (pendingFft.load() > 0 || pendingBands.load() > 0)
    {
        const int oldN = fftSize;
        rebuild();

        if (fftSize != oldN)
        {
            /* 盘长变了，重叠缓冲里装的是旧窗口的重叠和，读出来只是噪声 */
            for (auto& c : chan)
            {
                std::fill (c.ola.begin(), c.ola.end(), 0.0f);
                std::fill (c.modRing.begin(), c.modRing.end(), 0.0f);
                std::fill (c.carRing.begin(), c.carRing.end(), 0.0f);
                c.ringWrite = 0;
                c.olaRead = 0;
            }
            hopCounter = 0;
        }
    }

    const int N = fftSize;
    const int H = hop;
    /* 湿声的延迟量：STFT 是整窗，滤波组是 0 */
    const int latNow = (engine.load() == EngBand) ? 0 : N;
    const bool bypassedNow = bypassed.load();
    const float wet = bypassedNow ? 0.0f : mix.load();
    const int soloMode = bypassedNow ? SoloOff : solo.load();
    const float trim = juce::Decibels::decibelsToGain (modTrimDb.load());

    /* 输出级 */
    const float outGain    = juce::Decibels::decibelsToGain (outputDb.load());

    /* Tilt EQ：一阶互补分频，低频 ×gl、高频 ×gh，支点 700 Hz。
       正值 = 高频亮、低频暗（和面板旋钮往右的方向一致）：
       首次实现把两个符号写反了，+12 变成了「低频 +6 / 高频 −6」，
       听感就是「变闷」，和旋钮方向相反。
       只作用在湿声上 —— 纯 EQ，不参与逐带增益，也不改电平条。 */
    const float tiltEq = tiltDb.load();
    const bool  tiltOn = std::abs (tiltEq) > 0.05f;
    const float tiltGl = std::pow (10.0f, -tiltEq * 0.5f / 20.0f);
    const float tiltGh = std::pow (10.0f,  tiltEq * 0.5f / 20.0f);
    const float tiltA  = 1.0f - std::exp (-juce::MathConstants<float>::twoPi * 700.0f / (float) sr);

    /* 载波自己的 Tilt：同一套互补分频，只是挂在载波进分析之前。
       注意它的增益会被比值归一除回去（声码器的输出电平由调制决定），
       所以这里真正能听出来的是「载波频谱倾了多少」。 */
    const float carTiltEq = carTiltDb.load();
    const bool  carTiltOn = std::abs (carTiltEq) > 0.05f;
    const float carTiltGl = std::pow (10.0f, -carTiltEq * 0.5f / 20.0f);
    const float carTiltGh = std::pow (10.0f,  carTiltEq * 0.5f / 20.0f);

    const float modTiltEq = modTiltDb.load();
    const bool  modTiltOn = std::abs (modTiltEq) > 0.05f;
    const float modTiltGl = std::pow (10.0f, -modTiltEq * 0.5f / 20.0f);
    const float modTiltGh = std::pow (10.0f,  modTiltEq * 0.5f / 20.0f);

    /* 载波 Trim 必须在归一「之外」：比值归一算的是载波带功率，
       载波一旦乘了 trim，归一也会跟着除回去，trim 就成了摆设。
       所以归一用的功率按未 trim 的量算（见 carTrimLin 的使用处）。 */
    const float carTrimLin = juce::Decibels::decibelsToGain (carTrimDb.load());
    const bool  carTrimOn  = std::abs (carTrimLin - 1.0f) > 0.001f;

    /* 清音直通 */
    const float unvAmt = unvAmount.load();
    const float unvDep = unvDepth.load();

    const int  cmodeRaw = carrierType.load();
    const int  csrc  = carrierSrc.load();
    const int  rmode = resynthMode.load();
    const int  mmode = modMode.load();
    const int  msrc  = modSource.load();

    const int engNow = engine.load();
    const bool bandEng = (engNow == EngBand);
    const bool frz = freeze.load();

    /* 同源精简判定：载波下拉直接选 Internal（不是 Resynth 里退化出来的那个）、
       调制也选 Internal —— 两路都取本轨输入，UI 层面写死，不存在误判。
       两套引擎共用同一个判定和同一条平滑曲线，切引擎/切开关都不会跳电平。 */
    const bool bothInternal = (cmodeRaw == CarExternal && csrc == SrcInput
                                && mmode == ModExternal && msrc == SrcInput);
    /* 只在滤波组生效：spectrum 的精简会退化成熨平的干声，不做半套旁路。
       开关状态照样存盘，切引擎过去不会误作用，切回来还是用户那次的选择。 */
    const float leanTgt = (bandEng && bothInternal && lean.load()) ? 1.0f : 0.0f;
    leanMix += 0.04f * (leanTgt - leanMix);
    if (std::abs (leanMix - leanTgt) < 1.0e-4f) leanMix = leanTgt;

    /* 清音源切换平滑：目标 0 = Mod（原调制声）, 1 = Noise（白噪）。
       在 hop 之外按块更新，切源时源与匹配增益一起走同一条 mix，不跳电平。 */
    const float unvSrcTgt = (unvSrc.load() == 0) ? 1.0f : 0.0f;
    unvSrcMix += 0.08f * (unvSrcTgt - unvSrcMix);
    if (std::abs (unvSrcMix - unvSrcTgt) < 1.0e-4f) unvSrcMix = unvSrcTgt;

    /* 重合成要频谱级访问，滤波组摸不到那个精度 —— 那一档在滤波组里退化成外源 */
    const int  cmode = (bandEng && cmodeRaw == CarResynth) ? CarExternal : cmodeRaw;
    const bool sineMode = (cmode == CarResynth && rmode == RsSine);
    const bool crossMode = (cmode == CarResynth && rmode == RsCross);
    const bool vintageNow = vintage.load();

    /* 切引擎等于换一条完全不同的信号路径：另一套的滤波器状态、重叠缓冲
       全部作废，不然切回来会吐出上一次的残留尾巴 */
    if (engNow != lastEngine)
    {
        lastEngine = engNow;
        reset();
    }

    activeChannels = nch;

    const int scCh = sidechain != nullptr ? sidechain->getNumChannels() : 0;
    const int scN  = sidechain != nullptr ? sidechain->getNumSamples() : 0;
    const bool scOk = (scCh > 0 && scN > 0);

    /* 外源：本轨输入 / 侧链都可以；没接侧链就回落到本轨输入 */
    const bool modFromSC = (mmode == ModExternal && msrc == SrcSidechain && scOk);
    const bool carFromSC = (csrc == SrcSidechain && scOk);

    if (filterDirty.exchange (false))
    {
        for (int ch = 0; ch < 2; ++ch)
        {
            modHP[ch].setCutoffFrequency (modHp.load());
            modLP[ch].setCutoffFrequency (modLp.load());
            carHP[ch].setCutoffFrequency (carHp.load());
            carLP[ch].setCutoffFrequency (carLp.load());
        }
    }

    /* 滤波组系数只在参数真的变了才重算（比较签名，避免每块都 tan） */
    if (bandEng)
    {
        const float sig[7] = { (float) bandCount.load(), rangeLo.load(), rangeHi.load(),
                               bandWidth.load(), vintage.load() ? 1.0f : 0.0f,
                               (float) bandSpacing.load(), (float) sepAxis.load() };
        if (sig[0] != bdSig[0] || sig[1] != bdSig[1] || sig[2] != bdSig[2]
             || sig[3] != bdSig[3] || sig[4] != bdSig[4] || sig[5] != bdSig[5]
             || sig[6] != bdSig[6])
        {
            /* 离散档（0 带数 / 4 复古 / 5 分布 / 6 分离度）换的是「结构」——
               系数、级数、输出增益一起跳，必须淡变。
               连续档（1 范围下 / 2 范围上 / 3 带宽）拖旋钮会一路重建，
               走去淡变会变成断续的，照旧即时换。 */
            const bool discrete = (sig[0] != bdSig[0] || sig[4] != bdSig[4]
                                || sig[5] != bdSig[5] || sig[6] != bdSig[6]);
            std::copy (sig, sig + 7, bdSig);
            bdDirty = true;

            if (bdXF == 0)
            {
                if (discrete)
                {
                    bdXF  = 1;
                    bdXFG = 1.0f;      /* 从满值开始淡出 */
                }
                else
                {
                    rebuildBands();
                    updateBandControl (bdBands);
                    bdDirty = false;
                }
            }
            else if (discrete && bdXF == 2)
            {
                bdXF = 1;              /* 淡入途中又切：从当前位置再降下去 */
            }
        }

        /* 滤波组的包络是逐样本跟随的，限速也按样本算：
           每样本最多走 1/(时间·采样率) —— 也就是「一个满刻度用多久走完」，
           和 vocadayoo 的 slop~ 同一种定义。
           中 / 利两档改走指数系数，同一组时间常数换算。 */
        const float aSec = juce::jmax (0.0005f, attackMs.load()  * 0.001f);
        const float rSec = juce::jmax (0.0005f, releaseMs.load() * 0.001f);
        bdAStep = 1.0f / (float) (sr * (double) aSec);
        bdRStep = 1.0f / (float) (sr * (double) rSec);
        /* Balanced 的指数时间常数 ×0.85，和 STFT 侧同一退幅（只这档用） */
        bdFAC   = 1.0f - std::exp (-1.0f / (float) (sr * (double) aSec * 0.85));
        bdFRC   = 1.0f - std::exp (-1.0f / (float) (sr * (double) rSec * 0.85));

        /* 三根取向每块缓存一次，别在逐样本循环里读原子 */
        bdFlwNow = flwAxis.load();
        bdAlnNow = alnAxis.load();

        /* 对齐三档的电平平衡（基准 Silky = 1.0）。
           数值来源：20 带 / 20–16000 Hz / 220 Hz 锯齿调制 + 噪声载波，
           取稳态 rms 的比值。必须用低电平测（0.22）—— 0.7 的锯齿输出已经顶到
           1.0，削顶会把大信号压回去，读出来的差距比真实的小一半以上。
           线性区实测（补偿前）：Original −29.2 dB、Balanced −27.0 dB。 */
        bdAlnMkNext = (bdAlnNow == AlnOriginal) ? 29.1f
                    : (bdAlnNow == AlnBal)      ? 22.4f : 1.0f;
    }

    /* STFT 侧的对齐平衡。基数和上面不同（逐 bin 匹配 / 斜坡）：
       线性区实测（补偿前）Original −16.7 dB、Balanced −13.6 dB。 */
    {
        const int alnB = alnAxis.load();
        alnMkFftNext = (alnB == AlnOriginal) ? 6.85f
                     : (alnB == AlnBal)      ? 4.50f : 1.0f;

        /* 换对齐也必须淡变：它改的是逐带 / 逐 bin 归一，增益一次跳 20~29 dB，
           只在输出侧乘常数是遮不住的（实测跳变 100 倍）。 */
        if (alnB != bdAlnLast)
        {
            bdAlnLast = alnB;
            if (bdXF == 0) { bdXF = 1; bdXFG = 1.0f; }
        }
        else if (bdXF == 0)
        {
            /* 没在淡变：目标直接生效（稳态下逐位等于原来） */
            bdAlnMk    = bdAlnMkNext;
            alnMkFftT  = alnMkFftNext;
            alnActive  = alnB;
        }
    }

    /* 曲线换手：拿不到锁就下一块再来，绝不阻塞音频线程 */
    if (curvePending.load (std::memory_order_acquire))
    {
        const juce::SpinLock::ScopedTryLockType lock (curveLock);
        if (lock.isLocked())
        {
            const int n = juce::jlimit (0, kMaxCurve, curveStageN);
            std::copy (curveStage.begin(), curveStage.begin() + n, curveDb.begin());
            curveCount = n;
            rebuildCurve();
            /* 滤波组的逐带增益在 hop 边界重取，这里不用动 */
            curvePending.store (false, std::memory_order_release);
        }
    }

    /* 直通电平匹配：每 hop 用湿声与调制信号的 rms 比值校正一次，
       否则清音段接进来会比声码器输出小一大截 */
    float accWet = 0.0f, accMod = 0.0f, accNz = 0.0f;
    float unvNzSmp[2] { 0.0f, 0.0f };   /* 当前样本的清音白噪（高通后） */

    /* bypass 时仍照常跑引擎：延迟与内部状态保持连续，解除时不会吐出残留 */
    for (int i = 0; i < numSamples; ++i)
    {
        float dry[2] { 0.0f, 0.0f };
        float dAl[2] { 0.0f, 0.0f };
        float wetS[2] { 0.0f, 0.0f };
        float modNow[2] { 0.0f, 0.0f };
        float modAl[2] { 0.0f, 0.0f };
        float carNow[2] { 0.0f, 0.0f };

        /* 切档的淡变增益。每样本只走一步 —— 放在通道循环外面，
           否则立体声会双倍速走完。 */
        float xf = 1.0f;
        if (bdXF != 0)
        {
            if (bdXF == 1)
            {
                xf = bdXFG;
                bdXFG -= (bandEng ? bdXStepOut : bdXStepOutFft);
                if (bdXFG <= 0.0f)
                {
                    /* 已经淡到 0：这时候换系数、清积分器，无论怎么跳都听不见。
                       STFT 那边不用重建 —— 比值每 hop 自己重算，静音这 2.5 ms
                       足够跨过一次 hop 更新。 */
                    bdXFG = 0.0f;
                    /* 这里才换新值：静音着呢，跳多少都听不见 */
                    bdAlnMk   = bdAlnMkNext;
                    alnMkFftT = alnMkFftNext;
                    alnActive = bdAlnLast;
                    if (bandEng)
                    {
                        rebuildBands();
                        updateBandControl (bdBands);
                        clearBandState();
                        updateBandNorm();   /* 增益也要现在就换，别等下一个 hop */
                    }
                    bdDirty = false;
                    bdXF = 2;
                }
            }
            else
            {
                xf = bdXFG;
                bdXFG += bdXStepIn;
                if (bdXFG >= 1.0f)
                {
                    bdXFG = 1.0f;
                    bdXF = 0;
                    if (bdDirty)          /* 淡入途中变过的，现在补上 */
                    {
                        rebuildBands();
                        updateBandControl (bdBands);
                        bdDirty = false;
                    }
                }
            }
        }

        const float alnMk = bandEng ? bdAlnMk : alnMkFftT;

        for (int ch = 0; ch < nch; ++ch)
        {
            auto& c = chan[ch];
            const float in = buffer.getSample (ch, i);
            dry[ch] = in;

            /* 写进对齐线，同时取出 latNow 个样本之前的那一个 */
            dryLine[ch][(size_t) dryW] = in;
            dAl[ch] = dryLine[ch][(size_t) ((dryW - latNow + kLineLen) % kLineLen)];

            /* 调制信号：内部噪声 / 侧链 / 本轨输入，都要走低切 / 高切 / Trim */
            float m;
            if (mmode == ModNoise)
                m = carrierNoise (modNoiseColor.load(), ch, rng.nextFloat() * 2.0f - 1.0f) * kNoiseTrim;
            else if (modFromSC)
                m = sidechain->getSample (juce::jmin (ch, scCh - 1), i);
            else
                m = in;

            m = modHP[ch].processSample (0, m);
            m = modLP[ch].processSample (0, m);
            if (modTiltOn)
            {
                float& mlp = modTiltLp[ch];
                mlp += tiltA * (m - mlp);
                m = modTiltGl * mlp + modTiltGh * (m - mlp);
            }
            m *= trim;

            /* 载波：噪声 / 外源 / （重合成不用时域载波）。
               注意：噪声载波这里【不】做电平归约 —— 正常通路里输出带功率
               ≡ 调制带功率，载波自己的电平被比值除掉了，缩放它等于缩放比值，
               反而把恒等条件破坏掉。噪声的听感对齐放到 Solo 监听那一处做。 */
            float car = 0.0f;
            if (cmode == CarNoise)
                car = carrierNoise (noiseColor.load(), ch, rng.nextFloat() * 2.0f - 1.0f);
            else if (cmode == CarExternal || crossMode)
                car = carFromSC ? sidechain->getSample (juce::jmin (ch, scCh - 1), i) : in;

            /* 载波裁频段：噪声想软一点砍高频，外源想瘦一点砍低频，都靠这一对 */
            car = carHP[ch].processSample (0, car);
            car = carLP[ch].processSample (0, car);

            if (carTiltOn)
            {
                float& clp = carTiltLp[ch];
                clp += tiltA * (car - clp);
                car = carTiltGl * clp + carTiltGh * (car - clp);
            }

            if (carTrimOn)
                car *= carTrimLin;

            if (bandEng)
            {
                /* 滤波组：不进 STFT 环形缓冲，直接逐带算。
                   切档的淡变就乘在这里，只碰湿声，干声/延迟线不受影响。 */
                wetS[ch] = bandSample (ch, m, car, frz) * xf * alnMk;
            }
            else
            {
                c.modRing[(size_t) c.ringWrite] = m;
                c.carRing[(size_t) c.ringWrite] = car;
                c.ringWrite = (c.ringWrite + 1) % N;

                wetS[ch] = c.ola[(size_t) c.olaRead] * alnMk * xf;
                c.ola[(size_t) c.olaRead] = 0.0f;
                c.olaRead = (c.olaRead + 1) % N;
            }

            /* 湿声过 Tilt EQ（纯 EQ 级，监听载波/调制不受影响） */
            if (tiltOn)
            {
                float& lp = tiltLp[ch];
                lp += tiltA * (wetS[ch] - lp);
                wetS[ch] = tiltGl * lp + tiltGh * (wetS[ch] - lp);
            }

            modNow[ch] = m;

            /* 调制抽头同样对齐：清音直通、门限、监听都跟着湿声的时间轴走 */
            modLine[ch][(size_t) dryW] = m;
            modAl[ch] = modLine[ch][(size_t) ((dryW - latNow + kLineLen) % kLineLen)];

            /* 监听载波也要走在湿声的时间轴上（STFT 有 N 样本延迟）。
               以前这里给的是实时载波，监听时比湿声早 21 ms，AB 对比会听岔。 */
            carLine[ch][(size_t) dryW] = car;
            const float carAl = carLine[ch][(size_t) ((dryW - latNow + kLineLen) % kLineLen)];

            /* 正弦组没有时域载波，监听载波时给正弦组的输出（那本来就已经延迟过） */
            carNow[ch] = sineMode ? wetS[ch] : carAl;

            /* 清音白噪源：独立随机流 + 独立高通，和调制源各算各的电平。
               每样本都跑（不只在替换时），滤波器从 0 拉起来才没有瞬态。 */
            unvNzSmp[ch] = unvNzHP[ch].processSample (0, nzRng.nextFloat() * 2.0f - 1.0f);
        }

        if (++dryW >= kLineLen)
            dryW = 0;

        /* 电平锚定取左右 mid —— 和 Enhance 校准同一套对称检测。
           以前只看左声道：立体声载波左右不平衡时，锚定被左耳一个人带偏，
           右耳的电平变化它看不见，开 Enhance 就会觉得整体电平不对。
           按实际通道数归一：单声道(nch=1)时退成原来的 wetS[0]²，逐位不变。 */
        accWet += (wetS[0] * wetS[0]
                   + (nch > 1 ? wetS[1] * wetS[1] : 0.0f)) / (float) nch;
        accMod += (modAl[0] * modAl[0]
                   + (nch > 1 ? modAl[1] * modAl[1] : 0.0f)) / (float) nch;
        accNz += (unvNzSmp[0] * unvNzSmp[0]
                  + (nch > 1 ? unvNzSmp[1] * unvNzSmp[1] : 0.0f)) / (float) nch;

        if (++hopCounter >= H)
        {
            hopCounter = 0;

            const float wr = std::sqrt (accWet / (float) H);
            const float mr = std::sqrt (accMod / (float) H);
            if (mr > 1.0e-4f && wr > 1.0e-4f)
            {
                /* 原来允许 6 倍（+15 dB），一旦湿声忽然比调制响，匹配值就卡在上限，
                   清音一路把干声整段顶出来 —— 这就是「莫名其妙漏干声」的来源 */
                const float tgt = juce::jlimit (0.6f, 1.6f, wr / mr);
                unvMatch += 0.5f * (tgt - unvMatch);

                /* 白噪替换源单独匹配：让噪声段的 RMS 落回湿声电平，
                   和调制源对齐到同一目标 —— 切 Noise/Mod 才不会忽大忽小。
                   白噪高通后 RMS 稳定，用同一个hop节奏平滑即可。 */
                const float nr = std::sqrt (accNz / (float) H);
                if (nr > 1.0e-4f)
                {
                    const float tgtN = juce::jlimit (0.05f, 1.0f, wr / nr);
                    unvNzMatch += 0.5f * (tgtN - unvNzMatch);
                }

                /* 全局电平锚定：不管引擎 / 三轴 / 载波怎么换，湿声都收敛到
                   调制输入的 −0.75 dB（用户要的 0～−1.5 dB 区间中点）。
                   湿声偏响就压、偏轻就抬；0.1 的慢平滑避免逐 hop 抽气。
                   限幅 ±12 dB：对齐轴那几档（除/不除载波）本身差十几 dB，
                   限窄了补不到位；只挡静音段的极端比值爆掉。 */
                const float want = 0.916f * mr;                 /* −0.75 dB */
                const float ag   = juce::jlimit (0.25f, 4.0f, want / wr);
                levelAnchorG += 0.1f * (ag - levelAnchorG);
            }
            accWet = accMod = accNz = 0.0f;

            if (bandEng)
            {
                /* 滤波组没有帧，但控制量仍按 hop 节奏更新，LFO 才不会随引擎变快变慢 */
                updateLfo (bdBands);
                updateBandControl (bdBands);

                /* 逐带门限：这次 hop 里各带的平均能量对阈值 */
                {
                    const bool on = gateDb.load() > -89.5f;
                    float pw[kMaxBands] {};
                    for (int b = 0; b < bdBands; ++b)
                    {
                        const float e = bdGateAcc[b] / (float) juce::jmax (1, hop);
                        if (on)
                            bdGate[b] = gateGainFor (e, bandCenterHz (b, bdBands));
                        else
                            bdGate[b] = 1.0f;   /* 门限关掉必须真的复位：以前只在不关时写，
                                                   从 −30 拧回 −90 会一直停在最后那个衰减值上 */
                        pw[b] = e * bdGate[b] * bdGate[b];
                        bdGateAcc[b] = 0.0f;
                    }
                    updateBandMeter (pw, bdBands);
                }

                updateBandNorm();

                /* 共振峰搬移（滤波组版）。归一之后每根带的能量就等于调制带能量，
                   所以输出的谱形就是调制侧那条谱形 —— 把它整体沿频率轴挪即可。
                   增益乘在归一之后（bdFormG 只在输出侧），否则会被逐带归一除回去，
                   和 Trim 掉的是同一个坑。 */
                {
                    const float fSt   = formantSt.load();
                    const bool  fOn   = std::abs (fSt) > 0.05f;
                    const bool  dirty = fOn || std::abs (bdFormG[0] - 1.0f) > 1.0e-4f;

                    if (dirty && bdBands > 0)
                    {
                        const double lo = juce::jmax (20.0, (double) rangeLo.load());
                        const double hi = juce::jmax (lo * 1.5, (double) rangeHi.load());
                        const int    mode = bandSpacing.load();
                        const float  r   = std::pow (2.0f, fSt / 12.0f);
                        const float  idxPerOct = (float) bdBands
                                                / (float) std::log2 (hi / lo);

                        /* 3 点平滑：逐带的调制功率本身就抖，直接拿它当包络会被放得更大 */
                        float env[kMaxBands] {};
                        for (int b = 0; b < bdBands; ++b)
                        {
                            const float v = std::sqrt (juce::jmax (0.0f, bdModMs[b]));
                            const float p = (b > 0) ? std::sqrt (juce::jmax (0.0f, bdModMs[b - 1])) : v;
                            const float q = (b + 1 < bdBands) ? std::sqrt (juce::jmax (0.0f, bdModMs[b + 1])) : v;
                            env[b] = 0.25f * p + 0.50f * v + 0.25f * q;
                        }

                        float tg[kMaxBands] {};
                        float p0 = 0.0f, p1 = 0.0f;
                        for (int b = 0; b < bdBands; ++b)
                        {
                            const float fc = bandCenterHz (b, bdBands);
                            /* 目标频率 fc/r 落在分布上的归一位置 → 带索引。
                               Log 档仍走原来的倍频程索引式，逐位不变。 */
                            const float x  = (mode == 0)
                                ? ((float) b - std::log2 (r) * idxPerOct)
                                : ((float) (spacingUnit (mode, fc / r, lo, hi) * (double) bdBands) - 0.5f);

                            const int   j0 = juce::jlimit (0, bdBands - 1, (int) std::floor (x));
                            const int   j1 = juce::jmin (bdBands - 1, j0 + 1);
                            const float fr = juce::jlimit (0.0f, 1.0f, x - (float) j0);
                            const float eS = env[j0] + (env[j1] - env[j0]) * fr;

                            const float gg = juce::jlimit (0.25f, 4.0f,
                                                           eS / juce::jmax (1.0e-6f, env[b]));
                            tg[b] = fOn ? gg : 1.0f;
                            const float pw = juce::jmax (0.0f, bdModMs[b]);
                            p0 += pw;
                            p1 += pw * tg[b] * tg[b];
                        }

                        /* 只挪谱形不改响度：按调制功率加权把总功率收回来 */
                        const float gs = (p1 > 1.0e-20f) ? std::sqrt (p0 / p1) : 1.0f;
                        for (int b = 0; b < bdBands; ++b)
                        {
                            const float tgt = tg[b] * gs;
                            bdFormG[b] += 0.25f * (tgt - bdFormG[b]);
                        }
                    }
                }

                /* Enhance（滤波组版）。STFT 那边校准落在「带内的 bin 形状」上，
                   滤波组一根带就是一个带通，带内没有自由度可塑形，所以把校准
                   挪到「带与带之间」：用调制包络的谱形去拉开载波谱的起伏。
                   0.4 s 慢跟随：校准的是谱的体质，不是这一帧的内容。
                   关掉时朝 1 平滑回去，避免开关瞬间跳变。 */
                {
                    const float aCal = 1.0f - std::exp (-(float) H
                                        / juce::jmax (1.0, (double) sr) / 0.40f);
                    const bool calOnB = carrierEnhance.load();

                    for (int b = 0; b < bdBands; ++b)
                    {
                        /* 调制与载波都取左右 mid —— 修「L 检测当全部」的声像飘移。
                           这条校准是左右共用的带间 EQ，用单侧量测再施加到两边会推声像。 */
                        const float mP = 0.5f * (bdEnvMs[0][b] + bdEnvMs[1][b]);
                        const float cP = 0.5f * (bdCarMs[0][b] + bdCarMs[1][b]);
                        if (! bdCalPrimed)
                        {
                            bdCalModMs[b] = mP;
                            bdCalCarMs[b] = cP;
                        }
                        else
                        {
                            bdCalModMs[b] += aCal * (mP - bdCalModMs[b]);
                            bdCalCarMs[b] += aCal * (cP - bdCalCarMs[b]);
                        }
                    }
                    bdCalPrimed = true;

                    if (calOnB)
                    {
                        /* 全程对数域：先按单带允许范围夹住，再减去「有内容带」的
                           加权几何平均 —— 平均值归零，形状部分就干净了。
                           没有内容的带（w→0）自然回落到 1，不参与形状中枢。 */
                        float lsum = 0.0f, wsum = 0.0f;
                        for (int b = 0; b < bdBands; ++b)
                        {
                            const float gg = std::sqrt ((bdCalModMs[b] + 1.0e-12f)
                                                        / (bdCalCarMs[b] + 1.0e-12f));
                            const float l  = std::log (juce::jlimit (0.25f, 4.0f, gg));
                            const float d  = bdCalModMs[b] + bdCalCarMs[b];
                            const float w  = juce::jlimit (0.0f, 1.0f, d / (d + 1.0e-7f));
                            bdCalW[(size_t) b]  = w;
                            bdCalLg[(size_t) b] = l * w;
                            lsum += bdCalLg[(size_t) b];
                            wsum += w;
                        }
                        const float avgL = lsum / juce::jmax (1.0e-6f, wsum);

                        /* 光按几何平均归是不够的。滤波组里 bdCarNorm 已经把每根带
                           对到调制带能量，被强调的带常常就是唯一还在出声的带 ——
                           这时形状归一退化成整体增益（实测 +9 dB 全抬）。
                           所以按「估计的每带输出功率」再加一道：让 Σ 功率 × rel²
                           前后相等，剩下的才是真正的形状差。 */
                        float eSum = 0.0f, eWet = 0.0f;
                        for (int b = 0; b < bdBands; ++b)
                        {
                            /* 1.6 次方：校准量本身是「调制 / 载波」的幅度比，
                               原样应用只是一次性的形状搬运；抬成 1.6 才是「强调」，
                               听感上才是清晰度而不是轻微染色。 */
                            const float rel = std::exp (juce::jlimit (-1.6f, 1.6f,
                                                1.6f * (bdCalLg[(size_t) b] - bdCalW[(size_t) b] * avgL)));
                            bdCalLg[(size_t) b] = rel;

                            /* 带输出功率 ∝ 载波带功率 × 归一² × 包络均方 —— 都取左右 mid */
                            const float nrm = bdCarNorm[b];
                            const float e   = juce::jmax (0.0f, 0.5f * (bdCarMs[0][b] + bdCarMs[1][b]))
                                              * nrm * nrm
                                              * juce::jmax (0.0f, 0.5f * (bdEnvMs[0][b] + bdEnvMs[1][b]));
                            eSum += e;
                            eWet += e * rel * rel;
                        }
                        const float scale = (eWet > 1.0e-20f)
                                              ? std::sqrt (eSum / eWet) : 1.0f;

                        for (int b = 0; b < bdBands; ++b)
                        {
                            const float tgt = juce::jlimit (0.25f, 4.0f,
                                                            bdCalLg[(size_t) b] * scale);
                            bdCalRel[b] += 0.15f * (tgt - bdCalRel[b]);
                        }
                    }
                    else
                    {
                        for (int b = 0; b < bdBands; ++b)
                            bdCalRel[b] += 0.15f * (1.0f - bdCalRel[b]);
                    }
                }

                /* 平坦度用「带包络之间的分散程度」近似：浊音能量集中在几根带，
                   摩擦音则铺满整排 —— 和 FFT 侧的谱平坦度是同一件事 */
                if (unvAmt > 0.0001f || unvDep > 0.0001f)
                {
                    double sumLog = 0.0, sumLin = 0.0;
                    int cnt = 0;
                    for (int b = 0; b < bdBands; ++b)
                    {
                        const float e = 0.5f * (bdEnv[0][b] + bdEnv[1][b]) + 1e-9f;
                        const float p = e * e;
                        sumLog += std::log ((double) p);
                        sumLin += (double) p;
                        ++cnt;
                    }
                    float flat = 0.0f;
                    if (cnt > 1 && sumLin > 0.0)
                    {
                        const double geo = std::exp (sumLog / (double) cnt);
                        const double ari = sumLin / (double) cnt;
                        flat = (float) juce::jlimit (0.0, 1.0, std::sqrt (geo / ari));
                    }
                    /* 带数少时平坦度天然偏低，按带数做一个温和补偿 */
                    flat = juce::jlimit (0.0f, 1.0f, flat * std::sqrt ((float) bdBands / 20.0f));
                    updateUnv (flat);
                }
                else
                {
                    unvDetect += 0.15f * (0.0f - unvDetect);
                }
            }
            else
            {
                processFrame();
            }
        }

        /* 清音（unvoiced）：
           摩擦音是宽带噪声，进门声码器会被糊成一条带。检测到这种帧时，
           把「干声的高频段」接进来替换湿声的同一段，低频始终留给声码器。
           Amount = 最多替换多少，Depth = 检测置信的权重（低时只有非常确定
           的清音才替换），Respond / Sens 管检测快慢与阈值。
           注意这里不是常驻交叉：没检测到清音，Amount 一点都不混。 */
        const float unvA = juce::jlimit (0.0f, 1.0f,
                                         unvAmt * unvDetect * (0.40f + 0.60f * unvDep));

        for (int ch = 0; ch < nch; ++ch)
        {
            float out;
            /* Solo 监听是「直出」，绕过了比值归一 —— 白噪载波 RMS 0.577
               会原样打到输出，听起来比干声响 11 dB，像是插件自己在爆。
               监听时把它对齐到正常素材的电平，A/B 才有意义。 */
            if (soloMode == SoloCarrier)
                out = carNow[ch] * ((cmode == CarNoise) ? kNoiseTrim : 1.0f);
            else if (soloMode == SoloMod)     out = modAl[ch];
            else
            {
                /* 湿声先乘全局锚定增益（切模式响度统一到输入的 −0.75 dB），
                   干声不动 —— 干湿比仍由 wet 旋钮说了算。
                   bdSepTrim 乘在锚定之后：这是分离度档位的残余电平微调，
                   放在锚定前面会被它回吞（bdSepMakeup 调不动就是这原因）。 */
                /* 同源精简把全局锚定淡出到 1：逐带归一本来就让输出 ≈ 输入，
                   再锚一次反而把「自己套自己」的电平压掉 0.75 dB。
                   bdSepTrim 是分离度残余微调，骨架的一部分，不动。 */
                const float anchorG = 1.0f + (1.0f - leanMix) * (levelAnchorG - 1.0f);
                const float wetAnchor = wetS[ch] * anchorG
                                      * (bandEng ? bdSepTrim : 1.0f);
                out = dAl[ch] * (1.0f - wet) + wetAnchor * wet;
                /* 清音替换源两选一：Mod = 分析源本身（Internal 干声 / Sidechain 侧链人声，
                   调制选 Noise 时退回本轨干声）；Noise = 独立白噪。
                   两路滤波器都一直跑（不只在替换时），从 0 拉起来才不会有瞬态。
                   替换源吃各自的电平匹配 + 全局锚定，清音段才不会比声码段突然响一截。
                   unvSrcMix 对「源」和「匹配增益」用同一条曲线混合，切源不跳电平。 */
                const float usrcMod = (mmode == ModNoise) ? dAl[ch] : modAl[ch];
                const float uhpMod  = unvHP[ch].processSample (0, usrcMod);
                const float mixNz   = unvSrcMix;
                const float uhp     = uhpMod * (1.0f - mixNz) + unvNzSmp[ch] * mixNz;
                const float mt      = unvMatch * (1.0f - mixNz) + unvNzMatch * mixNz;
                if (unvA > 1.0e-4f)
                    out = out * (1.0f - unvA) + uhp * mt * anchorG * unvA;
            }

            float finalOut = out * outGain;

            /* 输出软膝 —— 只在逼近满刻度时接管。噪声载波的峰值因子天生高，
               加上曲线 +12 dB、LFO、Output 正增益，任何一条都可能把峰值推到
               1.3 以上硬切。这里不改变响度，只把「越界」这一小截折回来。 */
            {
                const float ax = std::abs (finalOut);
                if (ax > kSoftKnee)
                {
                    const float span   = 1.0f - kSoftKnee;
                    const float shaped = kSoftKnee + span * std::tanh ((ax - kSoftKnee) / span);
                    finalOut = (finalOut < 0.0f ? -shaped : shaped);
                }
            }

            if (vintageNow)
            {
                /* 复古：软饱和给一点谐波厚度，一阶低通模拟电路的高频损失 */
                finalOut = std::tanh (finalOut * 1.3f) * 0.78f;
                vintLp[ch] += 0.70f * (finalOut - vintLp[ch]);
                finalOut = vintLp[ch];
            }

            buffer.setSample (ch, i, finalOut);
        }
    }
}
