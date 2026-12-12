#pragma once

#include <atomic>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_extra/juce_gui_extra.h>

class LucidVocoderProcessor;

class LucidVocoderEditor : public juce::AudioProcessorEditor,
                           private juce::Timer
{
public:
    explicit LucidVocoderEditor (LucidVocoderProcessor&);
    ~LucidVocoderEditor() override = default;

    void paint (juce::Graphics&) override;
    void resized() override;
    void timerCallback() override;

private:
    static std::optional<juce::WebBrowserComponent::Resource> provideResource (const juce::String& path);
    void emitPresetFiles();
    void guardKeyboardFocus();

    LucidVocoderProcessor& proc;
    juce::WebBrowserComponent web;
    float meterScratch[128] {};
    std::atomic<bool> wantKeys { false };   /* 前端是否在文本输入框打字 */

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LucidVocoderEditor)
};
