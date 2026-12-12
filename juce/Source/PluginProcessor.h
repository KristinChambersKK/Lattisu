#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "VocoderEngine.h"

class LucidVocoderProcessor : public juce::AudioProcessor
{
public:
    static constexpr int kMaxBands = VocoderEngine::kMaxBands;

    LucidVocoderProcessor();
    ~LucidVocoderProcessor() override = default;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "Lucid Vocoder"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.5; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

    /* 前端 → 后端：一次快照，键是参数短名 */
    void applySnapshot (const juce::var& snapshot);

    /* A/B 两槽内容 + 当前槽（JSON 字符串），存进 ValueTree 随工程保存 */
    void setABSlots (const juce::String& json);

    /* 预设名 + 干净基线：不进参数表，作为 ValueTree 属性随工程存盘 */
    void setPresetMeta (const juce::String& json);

    /* 后端 → 前端：打开编辑器时把当前状态整份送过去 */
    juce::var makeSnapshot() const;

    /* 带矩阵：每带门限后的电平（dBFS）。界面 30 Hz 取一次。 */
    int readBandMeter (float* dstDb, int maxN) const { return engine.readBandMeter (dstDb, maxN); }

    juce::AudioProcessorValueTreeState apvts;

    /* 曲线不进参数表：它是画的，不是旋的。存在状态里，按 dB 全分辨率传给引擎。 */
    static constexpr int kMaxCurve = VocoderEngine::kMaxCurve;

private:
    juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    void pushToEngine();
    void pushCurve();                         /* 把当前曲线交给引擎（消息线程）*/
    void setCurveDb (const float* db, int n);  /* 同时更新副本，供状态保存 */
    float paramValue (const juce::String& id) const;
    void setParamValue (const juce::String& id, float value);

    VocoderEngine engine;

    mutable juce::CriticalSection curveLock;
    std::vector<float> curveCopy;              /* 最近一次收到的曲线（dB）*/
    mutable int curveLen = 0;

    std::atomic<float>* pBypass = nullptr;
    std::atomic<float>* pEngine = nullptr;
    std::atomic<float>* pBands  = nullptr;
    std::atomic<float>* pFft    = nullptr;
    std::atomic<float>* pMix    = nullptr;
    std::atomic<float>* pFreeze = nullptr;
    std::atomic<float>* pTilt   = nullptr;
    std::atomic<float>* pLvlTilt = nullptr;
    std::atomic<float>* pAtk    = nullptr;
    std::atomic<float>* pRel    = nullptr;
    std::atomic<float>* pLfoOn  = nullptr;
    std::atomic<float>* pLfoShp = nullptr;
    std::atomic<float>* pLfoRt  = nullptr;
    std::atomic<float>* pLfoDep = nullptr;
    std::atomic<float>* pLfoSpr = nullptr;
    std::atomic<float>* pLfoPhs = nullptr;
    std::atomic<float>* pLfoFrz = nullptr;
    std::atomic<float>* pLean   = nullptr;   /* 同源精简：仅双边 Internal 时生效，默认关 */
    std::atomic<float>* pCarSrc = nullptr;
    std::atomic<float>* pCarIn  = nullptr;
    std::atomic<float>* pResyn  = nullptr;
    std::atomic<float>* pModMd  = nullptr;
    std::atomic<float>* pModSrc = nullptr;
    std::atomic<float>* pModHp  = nullptr;
    std::atomic<float>* pModLp  = nullptr;
    std::atomic<float>* pModTr  = nullptr;
    std::atomic<float>* pModTl  = nullptr;
    std::atomic<float>* pMNCol  = nullptr;
    std::atomic<float>* pSolo   = nullptr;
    std::atomic<float>* pEnh    = nullptr;
    std::atomic<float>* pCarHp  = nullptr;
    std::atomic<float>* pCarLp  = nullptr;
    std::atomic<float>* pCarTr  = nullptr;
    std::atomic<float>* pCarTl  = nullptr;
    std::atomic<float>* pNCol   = nullptr;
    std::atomic<float>* pXmix   = nullptr;
    std::atomic<float>* pPhs    = nullptr;
    std::atomic<float>* pForm   = nullptr;
    std::atomic<float>* pSTr    = nullptr;
    std::atomic<float>* pSSm    = nullptr;

    std::atomic<float>* pRngLo  = nullptr;
    std::atomic<float>* pRngHi  = nullptr;
    std::atomic<float>* pDepth  = nullptr;
    std::atomic<float>* pBw     = nullptr;
    std::atomic<float>* pSpacing = nullptr;
    std::atomic<float>* pVint   = nullptr;
    std::atomic<float>* pGate   = nullptr;
    std::atomic<float>* pGSlp  = nullptr;
    std::atomic<float>* pOut    = nullptr;
    std::atomic<float>* pUnvAmt = nullptr;
    std::atomic<float>* pUnvSpd = nullptr;
    std::atomic<float>* pUnvSns = nullptr;
    std::atomic<float>* pUnvDep = nullptr;
    std::atomic<float>* pUnvSrc = nullptr;   /* 清音源：0 = Noise（默认）, 1 = Mod */

    /* 三根取向 + 预设 */
    std::atomic<float>* pChar   = nullptr;
    std::atomic<float>* pSep    = nullptr;
    std::atomic<float>* pFlw    = nullptr;
    std::atomic<float>* pAln    = nullptr;

    static constexpr int fftChoices[6] { 256, 512, 1024, 2048, 4096, 128 };
    int lastEngine = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LucidVocoderProcessor)
};
