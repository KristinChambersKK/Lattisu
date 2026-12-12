#include "PluginProcessor.h"
#include "PluginEditor.h"

LucidVocoderProcessor::LucidVocoderProcessor()
    : AudioProcessor (BusesProperties()
                        .withInput  ("Input",     juce::AudioChannelSet::stereo(), true)
                        .withInput  ("Sidechain", juce::AudioChannelSet::stereo(), true)
                        .withOutput ("Output",    juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMS", createLayout())
{
    pBypass = apvts.getRawParameterValue ("bypass");
    pEngine = apvts.getRawParameterValue ("engine");
    pBands  = apvts.getRawParameterValue ("bands");
    pFft    = apvts.getRawParameterValue ("fft");
    pMix    = apvts.getRawParameterValue ("mix");
    pFreeze = apvts.getRawParameterValue ("freeze");
    pTilt   = apvts.getRawParameterValue ("tilt");
    pLvlTilt = apvts.getRawParameterValue ("levelTilt");
    pAtk    = apvts.getRawParameterValue ("atk");
    pRel    = apvts.getRawParameterValue ("rel");
    pLfoOn  = apvts.getRawParameterValue ("lfoOn");
    pLfoShp = apvts.getRawParameterValue ("lfoShape");
    pLfoRt  = apvts.getRawParameterValue ("lfoRate");
    pLfoDep = apvts.getRawParameterValue ("lfoDep");
    pLfoSpr = apvts.getRawParameterValue ("lfoSpread");
    pLfoPhs = apvts.getRawParameterValue ("lfoPhase");
    pLfoFrz = apvts.getRawParameterValue ("lfoFreeze");
    pLean   = apvts.getRawParameterValue ("lean");
    pCarSrc = apvts.getRawParameterValue ("carrierSrc");
    pCarIn  = apvts.getRawParameterValue ("carrierIn");
    pResyn  = apvts.getRawParameterValue ("resynth");
    pModMd  = apvts.getRawParameterValue ("modMode");
    pModSrc = apvts.getRawParameterValue ("modSrc");
    pModHp  = apvts.getRawParameterValue ("modHP");
    pModLp  = apvts.getRawParameterValue ("modLP");
    pModTr  = apvts.getRawParameterValue ("modTrim");
    pModTl  = apvts.getRawParameterValue ("modTilt");
    pMNCol  = apvts.getRawParameterValue ("modNoiseColor");
    pSolo   = apvts.getRawParameterValue ("solo");
    pEnh    = apvts.getRawParameterValue ("enhance");
    pCarHp  = apvts.getRawParameterValue ("carHP");
    pCarLp  = apvts.getRawParameterValue ("carLP");
    pCarTr  = apvts.getRawParameterValue ("carTrim");
    pCarTl  = apvts.getRawParameterValue ("carTilt");
    pNCol   = apvts.getRawParameterValue ("noiseColor");
    pXmix   = apvts.getRawParameterValue ("crossMix");
    pPhs    = apvts.getRawParameterValue ("phaseAmt");
    pForm   = apvts.getRawParameterValue ("formant");
    pSTr    = apvts.getRawParameterValue ("sineTrans");
    pSSm    = apvts.getRawParameterValue ("sineSmooth");

    pRngLo  = apvts.getRawParameterValue ("rangeLo");
    pRngHi  = apvts.getRawParameterValue ("rangeHi");
    pDepth  = apvts.getRawParameterValue ("depth");
    pBw     = apvts.getRawParameterValue ("bandWidth");
    pSpacing = apvts.getRawParameterValue ("bandSpacing");
    pVint   = apvts.getRawParameterValue ("vintage");
    pGate   = apvts.getRawParameterValue ("gateDb");
    pGSlp  = apvts.getRawParameterValue ("gateSlope");
    pOut    = apvts.getRawParameterValue ("outputDb");
    pUnvAmt = apvts.getRawParameterValue ("unvAmount");
    pUnvSpd = apvts.getRawParameterValue ("unvSpeed");
    pUnvSns = apvts.getRawParameterValue ("unvSens");
    pUnvDep = apvts.getRawParameterValue ("unvDepth");
    pUnvSrc = apvts.getRawParameterValue ("unvSource");

    pChar   = apvts.getRawParameterValue ("character");
    pSep    = apvts.getRawParameterValue ("separation");
    pFlw    = apvts.getRawParameterValue ("follow");
    pAln    = apvts.getRawParameterValue ("align");

    curveCopy.assign ((size_t) kMaxCurve, 0.0f);
}
juce::AudioProcessorValueTreeState::ParameterLayout LucidVocoderProcessor::createLayout()
{
    using namespace juce;
    std::vector<std::unique_ptr<RangedAudioParameter>> params;

    params.push_back (std::make_unique<AudioParameterBool> ("bypass", "Bypass", false));
    params.push_back (std::make_unique<AudioParameterChoice> ("engine", "Engine",
                        StringArray { "STFT", "Filterbank" }, 1));
    params.push_back (std::make_unique<AudioParameterInt>  ("bands", "Bands", 4, 80, 20));
    params.push_back (std::make_unique<AudioParameterChoice> ("fft", "FFT Size",
                        StringArray { "256", "512", "1024", "2048", "4096", "128" }, 2));
    params.push_back (std::make_unique<AudioParameterFloat> ("mix", "Mix",
                        NormalisableRange<float> (0.0f, 100.0f, 0.1f), 100.0f));
    params.push_back (std::make_unique<AudioParameterBool> ("freeze", "Freeze", false));
    params.push_back (std::make_unique<AudioParameterFloat> ("tilt", "Tilt",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("levelTilt", "Level Tilt",
                        NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("atk", "Attack",
                        NormalisableRange<float> (0.5f, 200.0f, 0.1f, 0.45f), 6.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("rel", "Release",
                        NormalisableRange<float> (5.0f, 2000.0f, 1.0f, 0.45f), 180.0f));
    params.push_back (std::make_unique<AudioParameterBool>  ("lfoOn", "LFO", false));
    params.push_back (std::make_unique<AudioParameterChoice> ("lfoShape", "LFO Shape",
                        StringArray { "Sin", "Tri", "Saw", "Square", "S&H" }, 0));
    params.push_back (std::make_unique<AudioParameterFloat> ("lfoRate", "LFO Rate",
                        NormalisableRange<float> (0.02f, 16.0f, 0.01f, 0.4f), 0.8f));
    params.push_back (std::make_unique<AudioParameterFloat> ("lfoDep", "LFO Depth",
                        NormalisableRange<float> (0.0f, 100.0f, 0.5f), 100.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("lfoSpread", "LFO Spread",
                        NormalisableRange<float> (0.0f, 8.0f, 0.05f), 1.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("lfoPhase", "LFO Phase",
                        NormalisableRange<float> (0.0f, 360.0f, 1.0f), 0.0f));
    params.push_back (std::make_unique<AudioParameterBool>  ("lfoFreeze", "LFO Freeze", false));

    /* 载波：内部噪声 / 外源（本轨 Internal 或侧链 Sidechain）/ FFT 重合成（谱交叉 · 正弦组）
       UI 上 Internal 与 External 是并列的两档，共用这里 External 这一档，靠 carrierIn 区分 */
    params.push_back (std::make_unique<AudioParameterChoice> ("carrierSrc", "Carrier",
                        StringArray { "Noise", "External", "Resynth" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("carrierIn", "Carrier Input",
                        StringArray { "Internal", "Sidechain" }, 1));
    params.push_back (std::make_unique<AudioParameterChoice> ("resynth", "Resynthesis",
                        StringArray { "Cross", "Sine" }, 0));
    params.push_back (std::make_unique<AudioParameterBool> ("enhance", "Enhance", false));
    /* 同源精简：双边 Internal 时旁路电平锚定 / Enhance / 共振峰，走近恒等路径。
       默认关 —— 老工程升级进来声音不变。前端只在双边 Internal 时露出开关。 */
    params.push_back (std::make_unique<AudioParameterBool> ("lean", "Same-Source Lean", false));
    params.push_back (std::make_unique<AudioParameterFloat> ("carHP", "Carrier Low Cut",
                        NormalisableRange<float> (20.0f, 2000.0f, 1.0f, 0.4f), 80.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("carLP", "Carrier High Cut",
                        NormalisableRange<float> (500.0f, 20000.0f, 1.0f, 0.4f), 16000.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("carTrim", "Carrier Trim",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("carTilt", "Carrier Tilt",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterChoice> ("noiseColor", "Noise Color",
                        StringArray { "White", "Pink", "Brown", "Blue", "Wind", "Gritty" }, 0));
    params.push_back (std::make_unique<AudioParameterFloat> ("crossMix", "Cross Depth",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 100.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("phaseAmt", "Cross Phase",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("formant", "Formant",
                        NormalisableRange<float> (-12.0f, 12.0f, 0.1f), 0.0f));
    /* Trans 双极性（0 中性，负侧压瞬态）；Smooth 只能往正走（0 不作用） */
    params.push_back (std::make_unique<AudioParameterFloat> ("sineTrans", "Sine Transient",
                        NormalisableRange<float> (-100.0f, 100.0f, 1.0f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("sineSmooth", "Sine Smooth",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f));
    /* 调制：外源（输入或侧链）/ 内部噪声 */
    params.push_back (std::make_unique<AudioParameterChoice> ("modMode", "Modulation Mode",
                        StringArray { "External", "Noise" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("modSrc", "Modulation Input",
                        StringArray { "Internal", "Sidechain" }, 0));
    params.push_back (std::make_unique<AudioParameterFloat> ("modHP", "Mod Low Cut",
                        NormalisableRange<float> (20.0f, 2000.0f, 1.0f, 0.4f), 80.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("modLP", "Mod High Cut",
                        NormalisableRange<float> (500.0f, 20000.0f, 1.0f, 0.4f), 16000.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("modTrim", "Mod Trim",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("modTilt", "Modulation Tilt",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterChoice> ("modNoiseColor", "Modulation Noise Color",
                        StringArray { "White", "Pink", "Brown", "Blue", "Wind", "Gritty" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("solo", "Solo",
                        StringArray { "Off", "Carrier", "Modulation" }, 0));

    /* 分析范围 / 带间过渡 / 输出级 / 清音 */
    params.push_back (std::make_unique<AudioParameterFloat> ("rangeLo", "Range Low",
                        NormalisableRange<float> (20.0f, 20000.0f, 1.0f, 0.35f), 80.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("rangeHi", "Range High",
                        NormalisableRange<float> (40.0f, 20000.0f, 1.0f, 0.3f), 16000.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("bandWidth", "Band Width",
                        NormalisableRange<float> (0.0f, 300.0f, 1.0f), 100.0f));
    /* 带中心怎么铺：0 = 对数等分，1 = 等 Hz 间隔 */
    params.push_back (std::make_unique<AudioParameterFloat> ("depth", "Depth",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 100.0f));

    /* 三根取向 + 预设。它们是结构不是参数 —— 换档等于换一条算法，所以用 Choice。
       character 只是 UI 状态：Digital / Analog 按下就把三根轴一起写进去，
       手改任一根就跳 Custom；DSP 不读它。
       默认档全落在「现状」上，所以老工程读进来声音不动。 */
    params.push_back (std::make_unique<AudioParameterChoice> ("character", "Character",
                        StringArray { "Digital", "Custom", "Analog" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("separation", "Separation",
                        StringArray { "Cohesive", "Balanced", "Precise" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("follow", "Follow",
                        StringArray { "Mellow", "Balanced", "Sharp" }, 0));
    params.push_back (std::make_unique<AudioParameterChoice> ("align", "Alignment",
                        StringArray { "Original", "Balanced", "Silky" }, 2));
    params.push_back (std::make_unique<AudioParameterChoice> ("bandSpacing", "Band Spacing",
                        StringArray { "Log", "Linear", "Mel", "Offset", "Power" }, 0));
    params.push_back (std::make_unique<AudioParameterBool>  ("vintage", "Vintage", false));
    params.push_back (std::make_unique<AudioParameterFloat> ("gateDb", "Gate",
                        NormalisableRange<float> (-90.0f, 0.0f, 0.5f), -90.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("gateSlope", "Gate Slope",
                        NormalisableRange<float> (-12.0f, 12.0f, 0.5f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("outputDb", "Output",
                        NormalisableRange<float> (-6.0f, 6.0f, 0.1f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("unvAmount", "Unvoiced",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("unvSpeed", "Unvoiced Respond",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 45.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("unvSens", "Unvoiced Sens",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 50.0f));
    params.push_back (std::make_unique<AudioParameterFloat> ("unvDepth", "Unvoiced Depth",
                        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 70.0f));
    params.push_back (std::make_unique<AudioParameterChoice> ("unvSource", "Unvoiced Source",
                        juce::StringArray { "Noise", "Mod" }, 0));

    /* 电平曲线不在这里：它由界面画、存在插件状态里（见 getStateInformation）。
       参数表只留真正能旋、能自动化的东西。 */

    return { params.begin(), params.end() };
}

void LucidVocoderProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    engine.prepare (sampleRate, samplesPerBlock);
    engine.setFftSize (fftChoices[juce::jlimit (0, 5, (int) pFft->load())]);
    lastEngine = juce::jlimit (0, 1, (int) pEngine->load());
    engine.setEngine (lastEngine);
    setLatencySamples (engine.getLatencySamples());

    /* 状态可能比 prepare 先到，缓冲区刚建好，这里补一次交接 */
    pushCurve();
}

void LucidVocoderProcessor::setCurveDb (const float* db, int n)
{
    n = juce::jlimit (0, kMaxCurve, n);
    if (n <= 1)
        return;

    {
        const juce::ScopedLock lock (curveLock);
        std::copy (db, db + n, curveCopy.begin());
        curveLen = n;
    }

    engine.setCurveDb (db, n);
}

void LucidVocoderProcessor::pushCurve()
{
    const juce::ScopedLock lock (curveLock);
    if (curveLen > 1)
        engine.setCurveDb (curveCopy.data(), curveLen);
}

void LucidVocoderProcessor::pushToEngine()
{
    engine.setBandCount ((int) pBands->load());
    engine.setFftSize (fftChoices[juce::jlimit (0, 5, (int) pFft->load())]);

    /* 引擎切换会改延迟（滤波组是零延迟的），必须重新报给宿主 */
    const int eng = juce::jlimit (0, 1, (int) pEngine->load());
    if (eng != lastEngine)
    {
        lastEngine = eng;
        engine.setEngine (eng);
        setLatencySamples (engine.getLatencySamples());
    }
    engine.setMix (pMix->load() * 0.01f);
    engine.setFreeze (pFreeze->load() > 0.5f);
    engine.setBypass (pBypass->load() > 0.5f);
    engine.setTiltDb (pTilt->load());
    engine.setLevelTiltDb (pLvlTilt->load());
    engine.setEnvelopeMs (pAtk->load(), pRel->load());
    engine.setLfoOn (pLfoOn->load() > 0.5f);
    engine.setLfoShape ((int) pLfoShp->load());
    engine.setLfoRate (pLfoRt->load());
    engine.setLfoDepth (pLfoDep->load() * 0.01f);
    engine.setLfoSpread (pLfoSpr->load());
    engine.setLfoPhase (pLfoPhs->load() / 360.0f);
    engine.setLfoFreeze (pLfoFrz->load() > 0.5f);

    engine.setLean (pLean->load() > 0.5f);
    engine.setCarrierType ((int) pCarSrc->load());
    engine.setCarrierInput ((int) pCarIn->load());
    engine.setResynthMode ((int) pResyn->load());
    engine.setCarrierEnhance (pEnh->load() > 0.5f);
    engine.setCarrierFilter (pCarHp->load(), pCarLp->load());
    engine.setCarrierTrimDb (pCarTr->load());
    engine.setCarrierTiltDb (pCarTl->load());
    engine.setNoiseColor ((int) pNCol->load());
    engine.setModTiltDb (pModTl->load());
    engine.setModNoiseColor ((int) pMNCol->load());
    engine.setCrossMix (pXmix->load() * 0.01f);
    engine.setPhaseAmt (pPhs->load() * 0.01f);
    engine.setFormantSt (pForm->load());
    engine.setSineTrans (pSTr->load() * 0.01f);
    engine.setSineSmooth (pSSm->load() * 0.01f);
    engine.setModMode ((int) pModMd->load());
    engine.setModSource ((int) pModSrc->load());
    engine.setModFilter (pModHp->load(), pModLp->load());
    engine.setModTrimDb (pModTr->load());
    engine.setSolo ((int) pSolo->load());

    engine.setBandRange (pRngLo->load(), pRngHi->load());
    engine.setBandWidth (pBw->load());
    engine.setDepth (pDepth->load() * 0.01f);
    engine.setBandSpacing ((int) pSpacing->load());
    engine.setVintage (pVint->load() > 0.5f);
    engine.setGateDb (pGate->load());
    engine.setGateSlope (pGSlp->load());
    engine.setOutputDb (pOut->load());
    engine.setUnvoicedAmount (pUnvAmt->load() * 0.01f);
    engine.setUnvoicedSpeed (pUnvSpd->load() * 0.01f);
    engine.setUnvoicedSens (pUnvSns->load() * 0.01f);
    engine.setUnvoicedDepth (pUnvDep->load() * 0.01f);
    engine.setUnvoicedSource ((int) pUnvSrc->load());

    /* 三根取向。character 不进引擎 —— 它只决定界面上亮哪一格。 */
    engine.setSeparation ((int) pSep->load());
    engine.setFollow ((int) pFlw->load());
    engine.setAlign ((int) pAln->load());
}

void LucidVocoderProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const int numSamples = buffer.getNumSamples();
    for (int ch = getTotalNumInputChannels(); ch < buffer.getNumChannels(); ++ch)
        buffer.clear (ch, 0, numSamples);

    pushToEngine();

    /* 旁链总线：没接线时 JUCE 给一块静音，这里用 isEnabled 判断是否真的接了 */
    juce::AudioBuffer<float> scBuf;
    const juce::AudioBuffer<float>* sc = nullptr;
    if (auto* bus = getBus (true, 1))
    {
        if (bus->isEnabled() && bus->getNumberOfChannels() > 0)
        {
            scBuf = getBusBuffer (buffer, true, 1);
            sc = &scBuf;
        }
    }

    engine.process (buffer, sc);
}

float LucidVocoderProcessor::paramValue (const juce::String& id) const
{
    if (auto* p = apvts.getRawParameterValue (id))
        return p->load();
    return 0.0f;
}

void LucidVocoderProcessor::setParamValue (const juce::String& id, float value)
{
    if (auto* p = apvts.getParameter (id))
        p->setValueNotifyingHost (p->convertTo0to1 (value));
}

void LucidVocoderProcessor::applySnapshot (const juce::var& snapshot)
{
    auto* obj = snapshot.getDynamicObject();
    if (obj == nullptr)
        return;

    /* 先写普通参数，最后写 lfoFreeze：冻结会触发相位对齐，必须让相位先到位 */
    for (const auto& prop : obj->getProperties())
    {
        const auto id = prop.name.toString();
        if (id.isEmpty() || id.startsWith ("__") || id == "lfoFreeze"
             || id == "curve" || id == "curveN")
            continue;

        setParamValue (id, (float) (double) prop.value);
    }

    if (obj->hasProperty ("lfoFreeze"))
        setParamValue ("lfoFreeze", (float) (double) obj->getProperty ("lfoFreeze"));

    /* 曲线：整条数组一次进来，不进参数表，直接交给引擎 */
    if (auto* arr = obj->getProperty ("curve").getArray())
    {
        const int n = juce::jlimit (0, kMaxCurve, arr->size());
        if (n > 1)
        {
            std::vector<float> db ((size_t) n, 0.0f);
            for (int i = 0; i < n; ++i)
                db[(size_t) i] = (float) (double) arr->getUnchecked (i);

            setCurveDb (db.data(), n);
        }
    }
}

void LucidVocoderProcessor::setABSlots (const juce::String& json)
{
    /* 不进参数表、不进 80ms 快照；作为 ValueTree 属性随 getStateInformation 存盘。
       空串表示前端还没放过 A/B，直接清掉。 */
    if (json.isNotEmpty())
        apvts.state.setProperty ("abSlots", json, nullptr);
    else
        apvts.state.removeProperty ("abSlots", nullptr);
}

void LucidVocoderProcessor::setPresetMeta (const juce::String& json)
{
    /* 预设身份（名字 / 类别 / 干净指纹）随工程存盘，重开界面还原，
       这样预设名不会退回 Init，改过的参数仍带 *。 */
    if (json.isNotEmpty())
        apvts.state.setProperty ("presetMeta", json, nullptr);
    else
        apvts.state.removeProperty ("presetMeta", nullptr);
}

juce::var LucidVocoderProcessor::makeSnapshot() const
{
    auto* obj = new juce::DynamicObject();
    obj->setProperty ("engine", (int) pEngine->load());
    obj->setProperty ("bands",  (int) pBands->load());
    obj->setProperty ("fft",    (int) pFft->load());
    obj->setProperty ("mix",    pMix->load());
    obj->setProperty ("freeze", pFreeze->load() > 0.5f ? 1 : 0);
    obj->setProperty ("bypass", pBypass->load() > 0.5f ? 1 : 0);
    obj->setProperty ("tilt",   pTilt->load());
    obj->setProperty ("levelTilt", pLvlTilt->load());
    obj->setProperty ("atk",    pAtk->load());
    obj->setProperty ("rel",    pRel->load());
    obj->setProperty ("lfoOn",  pLfoOn->load());
    obj->setProperty ("lfoShape", pLfoShp->load());
    obj->setProperty ("lfoRate",  pLfoRt->load());
    obj->setProperty ("lfoDep",   pLfoDep->load());
    obj->setProperty ("lfoSpread", pLfoSpr->load());
    obj->setProperty ("lfoPhase",  pLfoPhs->load());
    obj->setProperty ("lfoFreeze", pLfoFrz->load() > 0.5f ? 1 : 0);
    obj->setProperty ("carrierSrc",   (int) pCarSrc->load());
    obj->setProperty ("carrierIn",    (int) pCarIn->load());
    obj->setProperty ("resynth",      (int) pResyn->load());
    obj->setProperty ("enhance",      pEnh->load() > 0.5f ? 1 : 0);
    obj->setProperty ("lean",         pLean->load() > 0.5f ? 1 : 0);
    obj->setProperty ("carHP",        pCarHp->load());
    obj->setProperty ("carLP",        pCarLp->load());
    obj->setProperty ("carTrim",      pCarTr->load());
    obj->setProperty ("carTilt",      pCarTl->load());
    obj->setProperty ("noiseColor",   (int) pNCol->load());
    obj->setProperty ("crossMix",     pXmix->load());
    obj->setProperty ("phaseAmt",     pPhs->load());
    obj->setProperty ("formant",      pForm->load());
    obj->setProperty ("sineTrans",    pSTr->load());
    obj->setProperty ("sineSmooth",   pSSm->load());
    obj->setProperty ("modMode",      (int) pModMd->load());
    obj->setProperty ("modSrc",       (int) pModSrc->load());
    obj->setProperty ("modHP",        pModHp->load());
    obj->setProperty ("modLP",        pModLp->load());
    obj->setProperty ("modTrim",      pModTr->load());
    obj->setProperty ("modTilt",      pModTl->load());
    obj->setProperty ("modNoiseColor", (int) pMNCol->load());
    obj->setProperty ("solo",         (int) pSolo->load());

    obj->setProperty ("rangeLo",   pRngLo->load());
    obj->setProperty ("rangeHi",   pRngHi->load());
    obj->setProperty ("bandWidth", pBw->load());
    obj->setProperty ("depth", pDepth->load());
    obj->setProperty ("bandSpacing", (int) pSpacing->load());
    obj->setProperty ("vintage",   pVint->load() > 0.5f ? 1 : 0);
    obj->setProperty ("gateDb",    pGate->load());
    obj->setProperty ("gateSlope", pGSlp->load());
    obj->setProperty ("outputDb",  pOut->load());
    obj->setProperty ("unvAmount", pUnvAmt->load());
    obj->setProperty ("unvSpeed",  pUnvSpd->load());
    obj->setProperty ("unvSens",   pUnvSns->load());
    obj->setProperty ("unvDepth",  pUnvDep->load());
    obj->setProperty ("unvSource", pUnvSrc->load());

    obj->setProperty ("character",  (int) pChar->load());
    obj->setProperty ("separation", (int) pSep->load());
    obj->setProperty ("follow",     (int) pFlw->load());
    obj->setProperty ("align",      (int) pAln->load());

    /* 曲线整份带走，界面拿到就能把柱子重画回去 */
    {
        const juce::ScopedLock lock (curveLock);
        if (curveLen > 1)
        {
            juce::Array<juce::var> arr;
            arr.ensureStorageAllocated (curveLen);
            for (int i = 0; i < curveLen; ++i)
                arr.add ((double) curveCopy[(size_t) i]);

            obj->setProperty ("curveN", curveLen);
            obj->setProperty ("curve",  arr);
        }
    }

    /* A/B 两槽随工程回灌；没有存过时是空串，前端不会解析 */
    {
        const juce::String ab = apvts.state.getProperty ("abSlots").toString();
        if (ab.isNotEmpty())
            obj->setProperty ("abSlots", ab);
    }

    /* 预设身份 + 干净基线回灌；老工程没存过时前端保持 Init */
    {
        const juce::String pm = apvts.state.getProperty ("presetMeta").toString();
        if (pm.isNotEmpty())
            obj->setProperty ("presetMeta", pm);
    }

    return juce::var (obj);
}

void LucidVocoderProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();

    {
        const juce::ScopedLock lock (curveLock);
        if (curveLen > 1)
        {
            juce::MemoryBlock mb ((size_t) curveLen * sizeof (juce::int16));
            auto* dst = static_cast<juce::int16*> (mb.getData());

            for (int i = 0; i < curveLen; ++i)
                dst[i] = (juce::int16) juce::jlimit (-32767, 32767,
                            (int) std::lround (curveCopy[(size_t) i] * 100.0f));

            state.setProperty ("curveLen",  curveLen, nullptr);
            state.setProperty ("curveData", mb.toBase64Encoding(), nullptr);
        }
    }

    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void LucidVocoderProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
    {
        if (! xml->hasTagName (apvts.state.getType()))
            return;

        auto tree = juce::ValueTree::fromXml (*xml);

        if (tree.hasProperty ("curveData"))
        {
            juce::MemoryBlock mb;
            if (mb.fromBase64Encoding (tree.getProperty ("curveData").toString()))
            {
                const int n = (int) tree.getProperty ("curveLen", 0);
                if (n > 1 && (int) mb.getSize() >= n * (int) sizeof (juce::int16))
                {
                    auto* src = static_cast<const juce::int16*> (mb.getData());
                    std::vector<float> db ((size_t) n, 0.0f);
                    for (int i = 0; i < n; ++i)
                        db[(size_t) i] = (float) src[i] * 0.01f;

                    setCurveDb (db.data(), n);
                }
            }
        }

        apvts.replaceState (tree);
    }
}

juce::AudioProcessorEditor* LucidVocoderProcessor::createEditor()
{
    return new LucidVocoderEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new LucidVocoderProcessor();
}
