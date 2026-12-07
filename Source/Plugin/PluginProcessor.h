#pragma once

#include "Engine.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <array>
#include <functional>

// 画面に送る音（モニター用）。オーディオのスレッドが書き、画面のスレッドが読む。VoiChanAlgoBox と同じ。
class AnalysisFifo
{
public:
    explicit AnalysisFifo (int size = 1 << 15) : fifo (size), buffer (static_cast<size_t> (size)) {}

    void push (const float* data, int n) noexcept
    {
        const auto scope = fifo.write (n);
        if (scope.blockSize1 > 0) std::copy (data, data + scope.blockSize1, buffer.begin() + scope.startIndex1);
        if (scope.blockSize2 > 0) std::copy (data + scope.blockSize1, data + scope.blockSize1 + scope.blockSize2, buffer.begin() + scope.startIndex2);
    }

    // 溜まっている分を全部取り出す
    int pull (std::vector<float>& out)
    {
        const int ready = fifo.getNumReady();
        out.resize (static_cast<size_t> (ready));
        const auto scope = fifo.read (ready);
        if (scope.blockSize1 > 0) std::copy (buffer.begin() + scope.startIndex1, buffer.begin() + scope.startIndex1 + scope.blockSize1, out.begin());
        if (scope.blockSize2 > 0) std::copy (buffer.begin() + scope.startIndex2, buffer.begin() + scope.startIndex2 + scope.blockSize2, out.begin() + scope.blockSize1);
        return ready;
    }

private:
    juce::AbstractFifo fifo;
    std::vector<float> buffer;
};

class VcabDenoiseProcessor : public juce::AudioProcessor
{
public:
    VcabDenoiseProcessor();
    ~VcabDenoiseProcessor() override = default;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    // 入力が止まった後も、FIR（長い側 4096 タップ。どのサンプルレートでも約 85ms）の残りが出る。書き出しの最後が切れないように
    double getTailLengthSeconds() const override { return 0.1; }
    // ホストのバイパスを、画面の「バイパス」と同じものにする（ホスト側で切っても、中の分析が続き、10ms でなめらかに移る。
    // 返さないと、ホストのバイパスの間は processBlock が呼ばれず、分析が止まる）
    juce::AudioProcessorParameter* getBypassParameter() const override { return bypassParam; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState& state() { return apvts; }
    void resetAllParameters(); // すべての設定値を初期値に戻す（入力チャンネルは戻さない）
    vcab::denoise::ParamValues currentParams() const;

    // 画面用
    vcab::denoise::EngineMeters& meters() { return engine.meters; }
    void requestLearning (bool start) { engine.requestLearning (start); }
    void requestClearLearned() { engine.requestClearLearned(); }
    AnalysisFifo inputAnalysis, outputAnalysis;
    std::atomic<double> currentSampleRate { 48000 };
    std::atomic<int> usedInputChannel { 0 }; // 自動のときに使っている入力チャンネル（0 = 1ch、1 = 2ch）

    // EXE 版のオーディオの設定画面を開く（EXE 版の起動部分が設定する。VST3 では空のまま）
    std::function<void()> openAudioSettings;

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    void mixToMono (const juce::AudioBuffer<float>& buffer, int start, int n, int choice); // 入力チャンネルの設定に従って mono に書く

    juce::AudioProcessorValueTreeState apvts;
    std::array<std::atomic<float>*, vcab::denoise::kNumParams> raw {};
    juce::RangedAudioParameter* bypassParam = nullptr;

    vcab::denoise::Engine engine;
    std::vector<float> mono;

    // 入力チャンネルの自動選択（VcabShift と同じ形）
    static constexpr double kAutoSmoothSeconds = 0.3;  // 各チャンネルの音量のならし
    static constexpr double kAutoSwitchSeconds = 2.0;  // もう片方が大きい状態がこれだけ続いたら切り替える
    static constexpr float kAutoSwitchRatio = 3.98f;   // 6dB（パワー）
    static constexpr double kAutoFadeSeconds = 0.010;  // 切り替えのつなぎ
    float autoPower[2] { 0.0f, 0.0f };
    int autoChannel = 0, autoPrev = 0;
    int otherLouderFor = 0;
    float autoFade = 1.0f; // 前のチャンネルから今のチャンネルへのつなぎ（1 で今だけ）

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (VcabDenoiseProcessor)
};
