#pragma once

#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <memory>
#include <vector>

/* ============================================================================
   Lucid Vocoder —— DSP 核心（STFT 引擎）

   一句话结构：拿「调制信号」的频谱包络，去套「载波」，再逐 bin 缩放，最后
   重叠相加回来。调制与载波各自可以是内部生成或外部输入。

   载波三种模式：
     Noise     内部白噪声
     External  外源（本轨输入 / 侧链，二选一）
     Resynth   FFT 重合成，两个子模式：
       Cross     谱交叉：调制带功率 / 载波带功率 → 逐 bin 增益
                 输出 = 调制包络 ⊙ 载波细部（载波的谐波纹理原样保留）
       SineBank  正弦组：每帧在调制谱上找峰（抛物线插值到亚 bin），
                 一排正弦按峰频率重新发声，载波完全不用

   调制两种模式：外源（输入 / 侧链）、内部噪声。

   逐帧（STFT）：
     1. 调制 x[n] 乘窗 → FFT → 幅度 |M[k]| → Attack/Release 逐 bin 跟随 → env
     2. 载波 c[n] 乘窗 → FFT → 复谱 C[k]
     3. 目标幅度：普通模式 = env[k] × band 增益 × tilt × LFO
                  Cross  = |C[k]| × sqrt(调制带功率 / 载波带功率) × 增益
     4. Y[k] = C[k] × (目标幅度 / |C[k]|)      ← 只换幅度，相位仍是载波的
     5. IFFT → 乘窗 → 重叠相加
   SineBank 跳过 2/4/5，直接按峰的频率与幅度加正弦进重叠缓冲。

   band 只是「一组 bin 共用同一根柱子的增益」。
   ========================================================================== */
class VocoderEngine
{
public:
    static constexpr int kMaxBands    = 80;
    static constexpr int kMaxCurve    = 4096;   /* 曲线点数上限（FFT 4096 → 2048 根柱）*/
    static constexpr int kMaxFft      = 4096;
    static constexpr int kMaxPartials = 64;

    enum LfoShape { Sin = 0, Tri, Saw, Square, SampleHold };

    /* 载波：内部噪声 / 外源 / FFT 重合成 */
    enum Carrier  { CarNoise = 0, CarExternal, CarResynth };
    /* 重合成子模式：谱交叉 / 正弦组 */
    enum Resynth  { RsCross = 0, RsSine };
    enum Source   { SrcInput = 0, SrcSidechain };
    enum ModMode  { ModExternal = 0, ModNoise };
    enum Solo     { SoloOff = 0, SoloCarrier, SoloMod };
    /* 两套引擎：STFT（高分辨率，有延迟）/ 滤波组（零延迟，经典带通） */
    enum Engine   { EngFft = 0, EngBand };

    /* ---------- 三根取向 ----------
       它们不是连续参数，是「结构」：换档等于换一条算法。
       语义在两套引擎上对齐，落到哪个量由各自决定 —— 同一个轴，
       STFT 靠交叠与平滑，滤波组靠阶数与包络。
       默认全停在「现状」那一档，所以升级后声音不动。 */
    enum SepAxis  { SepCohesive = 0, SepBal, SepPrecise };  /* Separation 黏合 / 均衡 / 精细 */
    enum FlwAxis  { FlwMellow   = 0, FlwBal, FlwSharp };    /* Follow    缓 / 中 / 利 */
    enum AlnAxis  { AlnOriginal = 0, AlnBal, AlnSilky };    /* Alignment 原样 / 斜坡 / 匹配 */

    VocoderEngine();

    void prepare (double sampleRate, int maximumBlockSize);
    void reset();

    /* 以下 setter 可从消息线程调用，内部用原子量交接 */
    void setEngine (int e);             // Engine
    void setFftSize (int n);            // 128 / 256 / 512 / 1024 / 2048 / 4096
    void setBandCount (int n);          // 1..80，这是「包络的分带数」，不是曲线分辨率
    void setBandGainDb (int band, float db);   /* 回退通路：没有曲线时按 40 带给增益 */

    /* 用户画的曲线：dB，点数 = 界面柱子数，按 Range 等比铺开。
       设过之后它取代 band 增益；包络的分带仍是 setBandCount 那一套。 */
    void setCurveDb (const float* db, int n);
    void setMix (float wet01);
    void setFreeze (bool shouldFreeze);
    void setBypass (bool shouldBypass);

    /* 载波 / 调制 */
    void setCarrierType (int type);      // Carrier
    void setCarrierInput (int src);      // Source：外源走哪一路
    void setResynthMode (int mode);      // Resynth
    void setCarrierEnhance (bool on);
    /* 同源精简：仅「载波 Internal + 调制 Internal + 滤波组」三样同时成立才生效。
       STFT 下不生效（那边的精简退化成干声，不提供）；状态照样存盘，切回来还在。
       旁路电平锚定、Enhance 校准、共振峰搬移三层，保留逐带归一这个电平骨架。
       默认关，老工程升级声音不变。 */
    void setLean (bool on);
    void setCarrierFilter (float hpHz, float lpHz);  // 载波低切 / 高切
    void setCarrierTrimDb (float db);                // 载波电平
    void setCarrierTiltDb (float db);                // 载波 Tilt（纯 EQ）
    void setNoiseColor (int c);                      /* 0 White · 1 Pink · 2 Brown
                                                        3 Blue · 4 Wind · 5 Gritty */
    void setCrossMix (float wet01);                  // Cross 的深度：谐波细部保留多少
    void setPhaseAmt (float a01);                    // Cross 的相位随机量：0 相干 · 1 逐 bin 随机
    void setFormantSt (float st);                    // 共振峰搬移（半音）
    void setSineTrans (float v);                     // 正弦组：瞬态强调（−1…1，0 中性）
    void setSineSmooth (float v);                    // 正弦组：峰间幅度平滑（−1…1，0 中性）
    void setDepth (float d);            /* 声码化深度：0 = 载波直通，1 = 完全跟随调制 */
    void setModMode (int mode);          // ModMode
    void setModSource (int src);         // Source：外源走哪一路
    void setModFilter (float hpHz, float lpHz);
    void setModTrimDb (float db);
    void setModTiltDb (float db);              // 调制 Tilt（纯 EQ）
    void setModNoiseColor (int c);             // 调制噪声颜色
    void setSolo (int mode);             // Solo

    void setTiltDb (float db);          // 纯 EQ：湿声的低/高反向倾斜，不碰逐带增益
    void setLevelTiltDb (float db);     // 电平条倾斜：改逐带增益，和画出来的线一致
    void setEnvelopeMs (float attackMs, float releaseMs);

    /* 频谱范围 / 带间过渡 */
    void setBandRange (float loHz, float hiHz);   // 20 … 20k
    void setBandWidth (float percent);            // 0 = 带间留缝，100 = 阶梯，200 = 完全线性
    /* 带中心怎么铺：0 = 对数等分（每带同样的倍频程），1 = 等 Hz 间隔。
       等 Hz 是经典模拟声码器的几何，低频分辨率低但每带带宽一致。 */
    void setBandSpacing (int mode);

    /* 三根取向（见 SepAxis / FlwAxis / AlnAxis）。
       分离度改的是带间交叠与平滑窗 / 滤波器阶数，要重建；
       跟随感只换包络算法，不重建；
       对齐只换归一写法，不重建。 */
    void setSeparation (int axis);
    void setFollow (int axis);
    void setAlign (int axis);

    /* 复古：更宽的带间过渡 + 轻微饱和与高频柔化 */
    void setVintage (bool on);

    /* 输出级 */
    void setGateDb (float db);                    // −90 视为关闭
    void setGateSlope (float dbPerOct);            // 门槛斜率，0 = 平线
    void setOutputDb (float db);

    /* 清音直通：主量 + 检测器三参数 */
    void setUnvoicedAmount (float a01);
    void setUnvoicedSpeed (float spd01);          // 0 快 … 1 慢
    void setUnvoicedSens (float s01);
    void setUnvoicedDepth (float d01);
    void setUnvoicedSource (int src);           // 0 = Noise（默认）, 1 = Mod（原调制声）

    void setLfoOn (bool);
    void setLfoShape (int shape);       // LfoShape
    void setLfoRate (float hz);
    void setLfoDepth (float dep01);     // 0 … 0.95
    void setLfoSpread (float cycles);   // 跨频谱几个波
    void setLfoPhase (float ph01);
    void setLfoFreeze (bool);

    void process (juce::AudioBuffer<float>& buffer,
                  const juce::AudioBuffer<float>* sidechain = nullptr);

    /* 滤波组引擎是零延迟的，只有 STFT 才需要按窗长补偿 */
    int getLatencySamples() const
    {
        return engine.load() == EngBand ? 0 : fftSize;
    }

    /* 测试用：当前清音置信度 0…1 */
    float getUnvoicedDetect() const { return unvDetect; }

    /* 带矩阵：每带门限之后的电平（dBFS），每 hop 更新一次。
       音频线程写、消息线程读，最坏情况是两带的更新差一个 hop，画面看不出来。 */
    int readBandMeter (float* dstDb, int maxN) const
    {
        if (meterToBin)
        {
            const int n = juce::jmin (maxN, binMeterN);
            for (int b = 0; b < n; ++b)
                dstDb[b] = binMeterDb[(size_t) b];
            return n;
        }
        const int n = juce::jmin (maxN, bandMeterN);
        for (int b = 0; b < n; ++b)
            dstDb[b] = bandMeterDb[b];
        return n;
    }


private:
    struct Channel
    {
        std::vector<float> modRing, carRing, ola;
        int ringWrite = 0, olaRead = 0;
    };

    /* 正弦组里的一个振荡器 */
    struct Partial
    {
        float freq = 0.0f;      /* Hz */
        float ampPrev = 0.0f, ampNow = 0.0f;
        float phase = 0.0f;     /* 弧度，帧起点 */
        int   band = 0;
        bool  active = false;
    };

    struct Peak
    {
        float freq = 0.0f, amp = 0.0f;
        int   band = 0;
    };

    void rebuild();
    void rebuildCurve();                /* 把曲线采样成逐 bin 的 dB 与 Tilt 权重 */
    void rebuildBands();                /* 滤波组：中心频率、Q、TPT 系数 */
    void updateLfo (int nBands);        /* LFO 逐带乘数（两套引擎共用）*/
    void updateBandControl (int nBands);/* 滤波组：逐带增益（曲线 + Tilt，带平滑）*/
    void updateUnv (float flat01);      /* 清音检测的时间常数与阈值 */
    float bandSample (int ch, float m, float car, bool frz);
    /* 色噪发生器：白 / 粉 / 棕 / 蓝 / 水 / Gritty。wn 是 −1…1 的白噪样本，
       返回值已经做过响度对齐，切换色噪时 Solo 监听不会一大一小。 */
    float carrierNoise (int color, int ch, float wn);
    void processFrame();
    void smoothPower (const std::vector<float>& mag, std::vector<float>& outP, int nb);

    /* 每带地板清理：阈值下 4:1 下行扩展，压到 −60 dB 为止。
       energy 是该带的总能量（STFT 侧已按 N·Σw² 归一成时域功率，滤波组侧就是均方）*/
    float gateGainFor (float energy, float fcHz) const;
    float bandCenterHz (int b, int nB) const;
    void bandPower (const std::vector<float>& mag, float* out, int nb, int nBands);
    void updatePartials (const float* mag, int nb, float aC, float rC);
    void synthSines();
    static float lfoWave (int shape, float phase);

    double sr = 48000.0;
    int fftSize = 1024, hop = 256, numBins = 513;

    std::unique_ptr<juce::dsp::FFT> fftBank[6];   /* 128 … 4096 预建，避免音频线程分配 */
    juce::dsp::FFT* fft = nullptr;

    std::vector<float> window;
    std::vector<float> modFft, carFft, scale, frozenEnvP;
    std::vector<float> magA, magB;                /* 每通道分析幅度 */
    std::vector<float> envA, envB;                /* 每通道逐 bin 的包络跟随（Attack/Release）*/
    /* 跟随感「利」那档：包络在功率域里平滑，再开方。零相位功率包络的离散版，
       比幅度域平滑更不挑相位，瞬态也更硬。 */
    std::vector<float> powEnvA, powEnvB;
    std::vector<float> envPModA, envPModB;        /* 调制谱的 1/3 倍频程带功率 */
    std::vector<float> carMag, carBandPow;        /* 载波幅度 / 载波带功率（3a 用）*/
    std::vector<float> envC[2];                   /* 载波逐 bin 包络，分通道 —— Enhance 的 mid 检测要左右各有 */
    std::vector<float> monoMag;                   /* 正弦组用的单声道分析谱 */
    float bandPowMod[2][kMaxBands] {};            /* 调制：每通道每带平均功率 */
    float bandPowCar[kMaxBands] {};               /* 载波：当前通道每带平均功率 */
    float frozenBandPow[kMaxBands] {};            /* 冻结时存下的调制带功率 */
    std::vector<int>   smLo, smHi;                /* 1/3 倍频程平滑的 bin 区间 */
    std::vector<float> cum;                       /* 前缀和，逐帧复用 */
    std::vector<float> sinLut;                    /* 正弦查表，避开逐样本 std::sin */
    std::vector<int>   binBand;
    std::vector<float> binFrac;                   /* band 内的归一位置，给带宽过渡用 */
    std::vector<int>   binB0, binB1;              /* 相邻两根柱子 */
    /* 带交叠：每根 bin 按归一位置分给 b0 / b1 两根带（三角权重），
       统计端按权重累加、再除权重和。bandWsum 就是这个权重和。
       硬分配（一根 bin 只属于一根带）会让噪声载波听出 20 根梳齿。 */
    std::vector<float> binW0, binW1, bandWsum;
    std::vector<int>   bandCnt;                   /* 每根带自己的 bin 数（量纲还原用） */
    std::vector<float> binFreqG;                  /* 频率权重（逐 bin，线性增益） */
    /* Enhance 校准：调制 / 载波各维护一条慢跟随的 bin 谱形，取比值塑形载波。
       带内归一后只保留「带内偏差」——带级整体已经由 ratio 对齐过，这里再补一次会双份。 */
    std::vector<float> calModAvg, calCarAvg, calG, calRel;
    std::vector<float> binBase;                   /* 不含校准权重的输出幅度（守恒用） */
    std::vector<float> formEnv, formGain;         /* 共振峰搬移：对数包络 / 逐 bin 增益 */
    float sineTransGain = 1.0f;                   /* 正弦组的瞬态提升（每帧算一次） */
    float trFast = 0.0f, trSlow = 0.0f;           /* 瞬态检测的快 / 慢功率跟随 */
    bool  calPrimed = false;
    float freqMakeup = 1.0f;                      /* 权重的补平系数（粉噪总功率不变）*/
    std::vector<float> binMask;                   /* Range 之外的 bin 渐窄到 0 */
    std::vector<float> bandGainLin;
    std::vector<float> lfoMul;

    /* ---------- 滤波组引擎 ----------
       每个带两路带通（调制 / 载波），调制那路整流取包络，两者相乘相加。
       零延迟、无 STFT —— 这是经典声码器的做法，颗粒感来自滤波器的肩部。 */
    /* 阶数：每带最多 3 级 TPT SVF 串联。
       级数 = 分离度那根轴：1 级二阶（现状）→ 2 级四阶 → 3 级六阶。
       串联会让总带宽变窄，所以每级的 k 要按 1/√(2^(1/N)−1) 放大 ——
       否则「更陡」会听成「更窄」。 */
    static constexpr int kMaxStages = 3;
    float bdSg1[kMaxStages][kMaxBands] {}, bdSg2[kMaxStages][kMaxBands] {};
    float bdSg3[kMaxStages][kMaxBands] {}, bdSgK[kMaxStages][kMaxBands] {};
    float bdMZ1[2][kMaxStages][kMaxBands] {}, bdMZ2[2][kMaxStages][kMaxBands] {};
    float bdCZ1[2][kMaxStages][kMaxBands] {}, bdCZ2[2][kMaxStages][kMaxBands] {};
    int   bdStages = 1;
    /* 指数 A/R 的每样本系数（跟随感「中 / 利」两档用；软档仍走斜率限速） */
    float bdFAC = 0.0f, bdFRC = 0.0f;
    /* 对齐 = 斜坡时的固定补偿 √(fc / 1 kHz)，逐带在 rebuildBands 里算 */
    float bdAlnG[kMaxBands] {};
    /* 级联的等价噪声带宽补偿：更陡的裙边会削掉一部分宽带噪声，
       若不补，归一拿削过的调制量当参考，切到精细档整条声音会掉十几 dB。
       逐带在 rebuildBands 里算（单级 ENBW / 级联 ENBW 的平方根）。 */
    float bdModComp[kMaxBands] {};
    float bdSepMakeup = 1.0f;      /* 分离度级联的平坦衰减补偿（写死常数，见 rebuildBands）*/
    /* 分离度各档的残余电平微调，乘在**全局电平锚定之后**。
       锚定会把湿声往「调制电平 −0.75 dB」拉，任何乘在它前面的增益都会被
       回吞 —— 所以 bdSepMakeup 调不动的那一小截残余只能放在这里补。
       实测（20 带 / 20–16k / 低电平线性区）：Precise 比 Cohesive 高 0.96 dB，
       Balanced 高 0.37 dB。Precise 压 −1 dB 后，FB 的 Character 两端就齐了。 */
    float bdSepTrim = 1.0f;

    /* 对齐三档的电平平衡。
       Silky 是逐带 / 逐 bin 匹配，输出电平天然最满；Original 走 voclib 那条
       「载波 × 包络」的路，什么都不补，线性区实测低 29 dB（FB）/ 17 dB（STFT）。
       作为 Character 的三档，切过去不该音量塌 —— 补回来。
       切换本身走和分离度同一套淡变：这个轴改的是逐带归一，增益一次跳 29 倍，
       只在输出侧平滑是盖不住的。 */
    float bdAlnMk = 1.0f;        /* 滤波组：当前生效的平衡 */
    float alnMkFftT = 1.0f;      /* STFT：当前生效的平衡 */
    float bdAlnMkNext = 1.0f;    /* 目标值。要到淡到静音那一刻才换上，
                                    否则第一个样本就带着新增益打出去（实测跳 100 倍） */
    float alnMkFftNext = 1.0f;
    int   bdAlnLast = -1;        /* 上一块读到的 aln，用来触发淡变 */
    int   alnActive = 2;         /* 正在生效的 aln。STFT 的比值只认它 —— 淡变期间
                                    它不变，比值就不变；淡到静音那一刻才换，
                                    换完再淡回来，hop 边界怎么跨都不会响 */

    /* 切档的淡入淡出。
       离散档（带数 / 复古 / 分布 / 分离度）一换，系数、级数、输出增益全是
       一次性替换的，旧滤波状态乘新系数就会「咔」一下。
       处理方式：旧参数先淡到 0 → 换系数并清积分器 → 新参数淡回来。
       连续参数（范围 / 带宽）不走这条路 —— 拖旋钮会反复重建，淡入淡出会把它
       切成断续的。它们照旧即时重建。 */
    int   bdXF = 0;                 /* 0 稳态 / 1 淡出 / 2 淡入 */
    float bdXFG = 1.0f;             /* 当前淡入淡出增益 */
    float bdXStepOut = 0.0f, bdXStepIn = 0.0f;
    float bdXStepOutFft = 0.0f;    /* STFT 要跨过一个 hop 才换比值，淡出更长 */
    bool  bdDirty = false;          /* 淡入淡出期间又变了，等这一轮结束再重建 */
    void  clearBandState();         /* 只清积分器：包络和慢检测留着，淡入后立刻有形 */
    void  updateBandNorm();         /* 逐带归一。淡到静音那一刻也要调一次 ——
                                       否则它要等下一个 hop 才换，那时已经在淡回了 */
    float bdEnv[2][kMaxBands] {};          /* 每通道每带的调制包络 */
    float bdCarMs[2][kMaxBands] {};        /* 每通道每带载波带通的均方（慢跟随）*/
    float bdModMs[kMaxBands] {}, bdEnvMs[2][kMaxBands] {};/* 调制带功率（L 单份，仅门限用）/ 包络均方（分通道）*/
    float bdEnvRef[2][kMaxBands] {};       /* 不带门限的包络副本，分通道 —— 归一与 Enhance 都取左右 mid */
    float bdGate[kMaxBands] {};            /* 逐带门限增益（0…1，每 hop 更新）*/
    float bandMeterP[kMaxBands] {};        /* 带矩阵用的功率（带平滑）*/
    float bandMeterDb[kMaxBands] {};       /* 上面换算成 dBFS 的只读副本 */
    int   bandMeterN = 0;

    /* STFT 档的矩阵：按 bin 分组，比「带」细。列数上限 kMaxMeterCols，
       再细就到不了 30 Hz 的刷新节奏，字符串也扛不住。 */
    static constexpr int kMaxMeterCols = 128;
    std::vector<float> binMeterP, binMeterDb, binMeterRaw;
    int  binMeterN = 0;
    float binMeterScale = 1.0f;   /* bin 功率 → 带功率量纲的自适应换算 */
    bool meterToBin = false;
    void  updateBandMeter (const float* power, int nB);
    void  updateBinMeter (const std::vector<float>& mag, int nb, float refP);
    float bdGateAcc[kMaxBands] {};         /* 门限判门用的原始带能量累加 */
    float bdCarNorm[kMaxBands] {};         /* = 1/载波带 RMS，把每根带归一到「同样响」*/
    /* Enhance 的滤波组版：没有带内自由度，所以校准落在带与带之间。
       bdCalModMs / bdCalCarMs 是 0.4 s 慢跟随的调制包络功率与载波带功率，
       取比值再按全带几何平均归一 —— 只改形状不改总能量，出来的是「清晰度」。 */
    float bdCalModMs[kMaxBands] {}, bdCalCarMs[kMaxBands] {};
    float bdCalRel[kMaxBands] {};
    float bdCalLg[kMaxBands] {}, bdCalW[kMaxBands] {};
    bool  bdCalPrimed = false;
    float bdMsC = 0.001f;                  /* 上面的时间常数系数 */
    float bdBwComp = 1.0f;                 /* 带宽变宽 → 带间交叠 → 总功率补偿 */
    float bdGain[kMaxBands] {};            /* 平滑后的线性增益（含 Tilt，不含 LFO）*/
    float bdFreqG[kMaxBands] {};           /* 频率权重（等 Hz / 对数两种几何，逐带） */
    float bdFormG[kMaxBands] {};           /* 共振峰搬移的逐带增益（hop 级更新） */
    float bdNorm = 1.0f;                   /* 保留给常驻校准（现在由逐带归一接手）*/
    float bdAStep = 0.004f, bdRStep = 0.0001f;  /* 斜率限速：每样本最多走多少幅度 */
    float bdSig[7] {};                     /* 系数签名：带数/范围/带宽/复古/分布/阶数 */
    int   bdBands = 20;
    int   lastEngine = -1;                 /* 切引擎时清状态，避免残留 */

    /* 曲线通路 */
    std::vector<float> curveStage;                /* 消息线程写入的中转 */
    std::vector<float> curveDb;                   /* 生效的曲线（dB，长度 curveCount）*/
    std::vector<float> binCurveDb, binTiltW;      /* 曲线采样到 bin：dB 与 Tilt 权重 */
    std::vector<float> binGainLin;                /* 逐 bin 的线性增益（带平滑）*/
    int curveCount = 0;
    int curveStageN = 0;
    juce::SpinLock curveLock;
    std::atomic<bool> curvePending { false };
    std::vector<Peak>  peaks;
    Partial partials[kMaxPartials];
    Channel chan[2];

    /* 对齐线：湿声有 N 个样本延迟（滤波组 0），干声 / 调制抽头必须延后同样的量。
       否则部分混合会叠出梳状、起音出现两次；清音直通那一路更会把干声提前漏出来。 */
    static constexpr int kLineLen = kMaxFft + 1;
    std::vector<float> dryLine[2], modLine[2], carLine[2];
    int dryW = 0;
    int numChannels = 2;
    int activeChannels = 2;        /* 本次 process 实际有多少通道（单声道素材别按双声道算）*/
    int hopCounter = 0;

    float lfoPhase = 0.0f;

    juce::Random rng;
    juce::Random nzRng;   /* 清音白噪专用：不干扰载波/调制噪声的随机序列 */

    /* 调制路径滤波（低切 / 高切），每通道一组 */
    juce::dsp::StateVariableTPTFilter<float> modHP[2], modLP[2];

    /* 载波路径同样一组：噪声 / 内源 / 外源都要能被裁频段 */
    juce::dsp::StateVariableTPTFilter<float> carHP[2], carLP[2];

    /* 载波 Tilt：和输出级那个 Tilt 同一个算法，只是作用在载波上 */
    float carTiltLp[2] { 0.0f, 0.0f };

    /* 粉噪状态（Paul Kellet 近似，每通道一份）。白噪直接满刻度刺激，
       粉噪的能量随频率往下压，声码化后的齿音会少一截。 */
    float pinkZ[2][7] {};

    /* 其余色噪都从同一路白噪派生，状态集中放在这一处 ——
       STFT 和滤波组两条路径共用 carrierNoise()，切引擎时不会两边算法打架。 */
    float brownZ[2] {};          /* 棕噪：一阶积分器（带泄漏，不然会漂） */
    float blueZ[2]  {};          /* 蓝噪：粉噪的一阶差分，能量往高频斜 */
    float gritZ[2]  {};          /* Gritty：量化保持用的采样保持值 */
    float gritLp[2] {};          /* Gritty：粗颗粒的平滑极点 */
    float waterZ[2][2] {};       /* Wind：两级低通，把棕噪压成气流 */
    float waterPh[2] {};         /* Wind：缓慢起伏的相位 */
    uint32_t phSeed = 0x1234567u;/* Cross 的 0 % 端给空 bin 补的伪随机相位 */

    /* Tilt EQ：一阶互补分频（700 Hz）→ 低频 ×gl、高频 ×gh。
       纯 EQ，只作用在湿声上，和电平条、逐带增益没有任何关系。 */
    float tiltLp[2] { 0.0f, 0.0f };

    /* 清音替换源的高通：混进来的干声只补摩擦音待的那一段，
       低频永远留给声码器 —— 否则一拉 Unvoiced 整条人声就变干 */
    juce::dsp::StateVariableTPTFilter<float> unvHP[2];
    float unvHpHz = 1200.0f;

    /* 清音替换源选择：Noise（白噪，默认）或 Mod（原来的调制声）。
       白噪走独立的高通 + 电平匹配，和调制源各算各的 RMS；
       切换时对源和增益一起做平滑 mix，避免爆响与咔哒。 */
    std::atomic<int> unvSrc { 0 };
    juce::dsp::StateVariableTPTFilter<float> unvNzHP[2];

    std::atomic<float> bandGainDb[kMaxBands];
    std::atomic<int>   bandCount { 20 };
    std::atomic<int>   pendingFft { 0 };
    std::atomic<int>   pendingBands { 0 };
    std::atomic<int>   engine { EngFft };
    std::atomic<float> mix { 1.0f };
    std::atomic<bool>  freeze { false };
    std::atomic<bool>  bypassed { false };

    std::atomic<int>   carrierType { CarNoise };
    std::atomic<int>   carrierSrc { SrcSidechain };
    std::atomic<int>   resynthMode { RsCross };
    std::atomic<bool>  carrierEnhance { false };
    std::atomic<float> carHp { 80.0f }, carLp { 16000.0f };
    std::atomic<float> carTrimDb { 0.0f };
    std::atomic<float> carTiltDb { 0.0f };
    std::atomic<int>   noiseColor { 0 };     /* 0 白 · 1 粉 */
    std::atomic<float> modTiltDb { 0.0f };
    std::atomic<int>   modNoiseColor { 0 };
    float modTiltLp[2] { 0.0f, 0.0f };
    std::atomic<float> crossMix { 1.0f };    /* Cross 深度：1 = 载波细部全留，0 = 带内拉平 */
    float crossMixSm = 1.0f;                   /* 深度的一阶平滑，拖旋钮不咔哒 */
    std::atomic<float> phaseAmt { 0.0f };    /* Cross 的相位随机量 */
    float phaseAmtSm = 0.0f;
    std::atomic<float> formantSt { 0.0f };   /* 共振峰搬移，半音 */
    std::atomic<float> sineTrans { 0.0f }, sineSmooth { 0.0f };
    std::atomic<float> depth { 1.0f };
    std::atomic<int>   modMode { ModExternal };
    std::atomic<int>   modSource { SrcInput };
    std::atomic<float> modHp { 80.0f }, modLp { 12000.0f };
    std::atomic<float> modTrimDb { 0.0f };
    std::atomic<int>   solo { SoloOff };
    std::atomic<bool>  filterDirty { true };

    std::atomic<float> tiltDb { 0.0f };        /* 纯 EQ */
    std::atomic<float> levelTiltDb { 0.0f };   /* 电平条倾斜（逐带增益） */
    std::atomic<float> attackMs { 6.0f }, releaseMs { 180.0f };

    /* 三根取向。默认 = 现状，所以老工程读进来声音不变。 */
    std::atomic<int> sepAxis { SepCohesive }, flwAxis { FlwMellow }, alnAxis { AlnSilky };
    /* 音频线程每块缓存一次，避免逐样本 / 逐带读原子 */
    int bdFlwNow = FlwMellow;
    int bdAlnNow = AlnSilky;

    std::atomic<float> rangeLo { 20.0f }, rangeHi { 16000.0f };
    std::atomic<float> bandWidth { 100.0f };
    std::atomic<int>   bandSpacing { 0 };   /* 0 = 对数，1 = 等 Hz */
    std::atomic<bool>  vintage { false };
    std::atomic<float> gateDb { -60.0f };   /* −90 即关闭；−60 默认只清地板 */
    std::atomic<float> gateSlope { 0.0f };  /* dB/oct，0 = 平；−4 是旧引擎行为 */
    std::atomic<float> outputDb { 0.0f };
    std::atomic<float> unvAmount { 0.0f }, unvSpeed { 0.45f };
    std::atomic<float> unvSens { 0.5f }, unvDepth { 0.7f };

    /* 音频线程内部状态（非原子） */
    float bandKCur = 0.0f;        /* 当前带宽系数，0 阶梯 … 1 线性 */
    float unvDetect = 0.0f;       /* 清音置信 0…1 */
    float unvMatch = 1.0f;        /* 调制源直通量与湿声的电平匹配 */
    float unvNzMatch = 1.0f;      /* 白噪直通量与湿声的电平匹配（独立于调制源） */
    float unvSrcMix = 0.0f;       /* 源切换平滑：0 = Mod, 1 = Noise */
    /* 全局湿声电平锚定：把湿声对齐到调制输入的 0～−1.5 dB（取中点 −0.75 dB）。
       只在 hop 边界慢速更新，切任何模式 / 引擎 / 档位响度都落在同一区间。 */
    float levelAnchorG = 1.0f;
    /* 同源精简：0=完整流程，1=全旁路。切换时按块平滑，避免按开关那一下跳电平。 */
    float leanMix = 0.0f;
    float vintLp[2] { 0.0f, 0.0f };   /* 复古档的高频柔化状态 */

    std::atomic<bool>  lean { false };          /* 同源精简开关（判定在 process 里做）*/

    std::atomic<bool>  lfoOn { false }, lfoFrozen { false }, lfoAlign { false };
    std::atomic<int>   lfoShape { Sin };
    std::atomic<float> lfoRate { 0.8f }, lfoDepth { 1.0f };
    std::atomic<float> lfoSpread { 1.0f }, lfoPh { 0.0f };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VocoderEngine)
};
