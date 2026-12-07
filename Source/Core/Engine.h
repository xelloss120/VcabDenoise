// 全体の処理。分析は FFT、音には最小位相の FIR をかける（音は FFT に通さない。遅延 0）。
//
//   入力 ─┬→ [長い FIR 4096] ─┬────→ [中くらいの FIR 2048] ──→ [短い FIR 512] → 出力
//         │      ↑ 狭帯域ノイズの谷   │            ↑ 500Hz より下          ↑ 500Hz より上
//         │                     ├→ [FFT 2048] ─┐
//         └→ [FFT 4096]         ├→ [FFT 512] ──┴→ ノイズ推定 → 下げる量
//            狭帯域ノイズを探す       └→ RNNoise の声の判定
//
// - 先に長い FIR で狭帯域ノイズを消し、消した後の音を短い側・中くらいの側で分析する（同じ場所を二重に削らないように）。
// - 中くらいの側と短い側は、受け持つ帯域を分ける（350〜700Hz で、下げる量 dB を周波数に応じた割合で分け合う）。
//   512 点の区画（約 94Hz）では、200Hz より下で、ファンの低い音と声の基本の周波数を分けられないため。
// - 分析と FIR は、同じ大きさで対にする（48kHz で 512 / 2048 / 4096。88.2・96kHz では 2 倍、176.4・192kHz では 4 倍）。
//   分析の間隔は大きさの 1/4、FIR を作り直す間隔とクロスフェードの長さも同じ。FIR の塊の長さは 128（同じ倍率）。
// - 抑制ノイズ試聴: 3 段を合わせた残す割合 G から、削った分の大きさ √(1 − G²) を特性にした FIR を作り、入力にかける
//   （入力 − 出力 にすると、最小位相の FIR の位相のずれの分が、削っていない声として聞こえてしまうため）。
// - バイパスと抑制ノイズ試聴の切り替えは、10ms でなめらかに移る。中の分析は、バイパスの間も続ける。
// - 抑制量上限が 0dB で学習中でないときは、狭帯域抑制だけを使うとみなし、中くらいの側と短い側の分析・ノイズ推定・
//   下げる量の計算を止めて、2 つの FIR を素通しにする（軽くするため）。声の判定は狭帯域抑制が使うので続ける。
//   止めるときに自動追従の見積もりを消し、0dB から戻したときは起動直後と同じ状態から始める（古い見積もりで抑制しないように。
//   学習した値は残す）。止めている間は、モニターのノイズ推定の線を出さない。
#pragma once

#include "Params.h"
#include "Dsp/FadingFir.h"
#include "Dsp/FrameAnalyzer.h"
#include "Dsp/GainRule.h"
#include "Dsp/MinPhase.h"
#include "Dsp/NoiseEstimator.h"
#include "Dsp/TonalTracker.h"
#include "Dsp/VoiceDetector.h"

#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

namespace vcab::denoise
{

// 画面に出す値（音の処理のスレッドが書き、画面のスレッドが読む）
struct EngineMeters
{
    std::atomic<float> inputDb { -120 }, outputDb { -120 }, reductionDb { 0 };
    std::atomic<bool> voice { false }, learning { false }, learned { false };
    std::atomic<int> notchCount { 0 };
    std::array<std::atomic<float>, TonalTracker::kMaxNotches> notchHz {}, notchDepthDb {}, notchWidthHz {};

    // ノイズ推定（白色雑音に直したときの 1 サンプルあたりの 2 乗を dB で）。20Hz〜20kHz の対数の等間隔
    static constexpr int kNoiseCurvePoints = 160;
    static float noiseCurveHz (int i) { return 20.0f * std::pow (1000.0f, static_cast<float> (i) / (kNoiseCurvePoints - 1)); }
    std::array<std::atomic<float>, kNoiseCurvePoints> noiseCurveDb {};
    std::atomic<bool> noiseCurveValid { false };
    // 抑制量（3 段を合わせた下げる量、dB、0 以下）。点の周波数はノイズ推定と同じ
    std::array<std::atomic<float>, kNoiseCurvePoints> gainCurveDb {};
};

class Engine
{
public:
    Engine();

    void prepare (double sampleRate, int maxBlockSize);
    // shadow: 開発用（評価ツール）。入力と同じ FIR の列に、同じ時刻の作り直し・クロスフェードのまま、別の音を通す
    // （setShadowCount の数だけ。その場で書き換える）。FIR は線形なので、声だけ・ノイズだけを通せば、出力をそれぞれの分に
    // 正確に分けられる。バイパスと抑制ノイズ試聴は反映しない。本体は使わない（nullptr）
    void process (float* data, int n, const ParamValues& p, float* const* shadow = nullptr);
    void setShadowCount (int count); // prepare の前に呼ぶ（メモリを確保する）
    void setRealtime (bool isRealtime) noexcept { vad.setRealtime (isRealtime); }

    // 画面から（1 つのスレッドから呼ぶ。音の処理のスレッドが次の塊で、押された順に受け取る）
    void requestLearning (bool start) noexcept { pushRequest (start ? LearnRequest::start : LearnRequest::stop); }
    void requestClearLearned() noexcept { pushRequest (LearnRequest::clear); }

    // 学習した値の書き出しと読み込み（保存のため）。形式: 版（1）、点の数、（周波数 Hz、白色雑音に直した大きさ dB）× 点の数
    // 空や読めない曲線を読み込むと、覚えた値を消す（学習した値のない設定を読み込んだとき、前の値が残らないように）
    std::vector<float> exportLearned();
    void importLearned (std::vector<float> curve);

    EngineMeters meters;

private:
    enum class LearnRequest
    {
        none,
        start,
        stop,
        clear
    };

    // 特性（大きさの自然対数）から最小位相の FIR を作り、音にかける一式。影（開発用）にも同じ FIR をかける
    struct FirPath
    {
        MinPhaseDesigner designer;
        FadingFir fir;
        std::vector<std::unique_ptr<FadingFir>> shadow;
        std::vector<float> h;
        std::vector<double> logMag; // 0Hz〜ナイキストの taps + 1 個（design の前に書く）
        bool identity = true;

        void prepare (int taps, int block, int fade, int shadowCount);
        void design(); // logMag から FIR を作って替える（クロスフェード）
        void bypass(); // 素通しに替える（もう素通しなら何もしない）
    };

    struct Stage
    {
        FrameAnalyzer analyzer;
        NoiseEstimator noise;
        GainRule rule;
        FirPath path;
        bool lowSide = false;       // 中くらいの側（500Hz より下を受け持つ）
        std::vector<float> gainDb; // 区画ごとの残す割合（dB、0 以下）
        std::vector<double> weight; // 設計の区画ごとの、この段が受け持つ割合（クロスオーバー）
    };

    void prepareStage (Stage& st, int size, bool lowSide);
    void calibrateNoise(); // ノイズ推定の最小値の倍率を、白色雑音で測る（prepare の中で）
    void stopBroadband();
    void onBroadbandFrame (Stage& st, const ParamValues& p, bool useLearned);
    void onTonalFrame (const ParamValues& p);
    void updateMonitor();
    void updateNoiseCurve (bool useLearned);
    void updateGainCurve();
    void updateLevelMeters (int n, double sumIn, double sumOut);
    void handleRequests();
    void storeLearnedCurve();
    void applyLearnedCurve (const std::vector<float>& curve);
    double totalGainDb (double hz) const; // 3 段を合わせた下げる量（dB、0 以下）
    static double crossoverLow (double hz); // 中くらいの側が受け持つ割合（350Hz 以下で 1、700Hz 以上で 0）

    double sr = 48000;
    int scale = 1, blockSize = 128, phase = 0;
    Stage shortSide, midSide;
    bool broadbandActive = true; // 広い帯域の分析を動かしているか（抑制量上限 0dB で、学習中でないときは止める）

    // 狭帯域ノイズ
    FrameAnalyzer tonalAnalyzer;
    TonalTracker tonal;
    FirPath tonalPath;
    std::vector<double> tonalFreqs; // tonalPath.logMag の各点の周波数
    std::array<TonalTracker::Notch, TonalTracker::kMaxNotches> notchList {};
    int notchCount = 0;
    int shadowCount = 0;
    std::vector<std::vector<float>> shadowChunk; // 影の、長い FIR を通した後の音

    // 抑制ノイズ試聴（影は持たない。点の周波数は tonalFreqs と同じ）
    FirPath monitorPath;
    bool monitorOn = false;

    VoiceDetector vad;
    int voicedQuiet = 2400, quietNow = 0;
    bool voiced = false;
    std::vector<float> chunkIn, chunkTonal;

    // 切り替えのなめらかさ
    float bypassMix = 0, noiseOnlyMix = 0, mixStep = 0.002f;
    // メーター
    double inPower = 0, outPower = 0, meterCoef = 0.001;

    // 学習の要求（画面のスレッドが書き、音の処理のスレッドが読む、一方向のリング。
    // 前は 1 つの値だったので、音の処理のスレッドが受け取る前に次の要求が来ると、前の要求が消えていた）
    void pushRequest (LearnRequest r) noexcept;
    static constexpr unsigned kRequestSlots = 16;
    std::array<std::atomic<LearnRequest>, kRequestSlots> requests {};
    std::atomic<unsigned> requestWrite { 0 }, requestRead { 0 };
    std::mutex curveMutex;          // learnedCurve（音の処理のスレッドは try_lock だけ）
    std::vector<float> learnedCurve; // 最後に覚えた値（周波数の曲線）。サンプルレートが変わっても使えるように、この形で持つ
    std::vector<float> curveScratch; // 音の処理のスレッドで曲線を作る場所（learnedCurve と入れ替える。prepare で大きさを確保しておく）
    std::vector<float> pendingCurve;
    std::atomic<bool> hasPendingCurve { false }, curveDirty { false };
};

} // namespace vcab::denoise
