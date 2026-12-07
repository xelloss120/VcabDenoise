#include "Engine.h"

#include "Dsp/MathConstants.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vcab::denoise
{

namespace
{
constexpr double kCrossLowHz = 350, kCrossHighHz = 700; // 中くらいの側と短い側をつなぐ範囲

// 倍率を測るための白色雑音（毎回同じ並び）
struct WhiteNoise
{
    uint32_t state = 0x12345678u;
    float next() noexcept
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return (static_cast<float> (state) / 4294967296.0f * 2.0f - 1.0f) * 0.1f;
    }
};

// 区画ごとの値（count 個）を、区画の間の位置 pos で直線補間する（範囲の外は端の値）
double interpolate (const float* values, int count, double pos)
{
    const int last = count - 1;
    pos = std::clamp (pos, 0.0, static_cast<double> (last));
    const int i = std::min (static_cast<int> (pos), last - 1);
    const double t = pos - i;
    const double a = values[i], b = values[i + 1];
    return a + (b - a) * t;
}

double interpDb (const std::vector<float>& db, double pos)
{
    return interpolate (db.data(), static_cast<int> (db.size()), pos);
}

GainSettings gainSettings (const ParamValues& p)
{
    GainSettings s;
    s.maxReductionDb = p.get (P::maxReduction);
    s.strengthDb = p.get (P::strength);
    s.attackMs = p.get (P::attackMs);
    s.releaseMs = p.get (P::releaseMs);
    s.onsetProtect = p.on (P::onsetProtect);
    return s;
}

// 学習した値の曲線（Engine.h の形式）として読めるか。壊れた保存データで、範囲の外を読んだり NaN を広げたりしないように
bool isValidCurve (const std::vector<float>& curve)
{
    if (curve.size() < 6 || curve[0] != 1.0f)
        return false;
    const float points = curve[1];
    if (! (points >= 2.0f) || points > static_cast<float> ((curve.size() - 2) / 2))
        return false;
    return std::all_of (curve.begin(), curve.end(), [] (float v) { return std::isfinite (v); });
}

TonalSettings tonalSettings (const ParamValues& p)
{
    TonalSettings s;
    s.sensitivityDb = p.get (P::tonalSensitivity);
    s.count = p.index (P::tonalCount);
    s.maxDepthDb = p.get (P::tonalMaxDepth);
    s.activateSec = p.get (P::tonalActivateSec);
    return s;
}
} // namespace

Engine::Engine()
{
    for (auto& v : meters.noiseCurveDb)
        v.store (-200.0f);
}

double Engine::crossoverLow (double hz)
{
    if (hz <= kCrossLowHz)
        return 1.0;
    if (hz >= kCrossHighHz)
        return 0.0;
    // 対数の周波数で、なめらかに 1 → 0
    const double t = std::log (hz / kCrossLowHz) / std::log (kCrossHighHz / kCrossLowHz);
    return 0.5 + 0.5 * std::cos (kPi * t);
}

void Engine::FirPath::prepare (int taps, int block, int fade, int shadowCount)
{
    designer.prepare (2 * taps);
    fir.prepare (taps, block, fade);
    shadow.clear();
    for (int i = 0; i < shadowCount; ++i)
    {
        shadow.push_back (std::make_unique<FadingFir>());
        shadow.back()->prepare (taps, block, fade);
    }
    h.assign (static_cast<size_t> (taps), 0.0f);
    logMag.assign (static_cast<size_t> (taps + 1), 0.0);
    identity = true;
}

void Engine::FirPath::design()
{
    designer.design (logMag.data(), h.data(), static_cast<int> (h.size()));
    fir.setFilter (h.data());
    for (auto& f : shadow)
        f->setFilter (h.data());
    identity = false;
}

void Engine::FirPath::bypass()
{
    if (identity)
        return;
    fir.setIdentity();
    for (auto& f : shadow)
        f->setIdentity();
    identity = true;
}

void Engine::prepareStage (Stage& st, int size, bool lowSide)
{
    const int hop = size / 4;
    st.lowSide = lowSide;
    st.analyzer.prepare (size, hop, FrameAnalyzer::Window::recentHeavy);
    st.noise.prepare (size / 2 + 1, sr / hop, sr, size);
    st.rule.prepare (size, sr, hop);
    st.path.prepare (size, blockSize, hop, shadowCount);
    st.gainDb.assign (static_cast<size_t> (size / 2 + 1), 0.0f);
    st.weight.assign (static_cast<size_t> (size + 1), 0.0);
    for (int k = 0; k <= size; ++k)
    {
        const double hz = k * sr / (2.0 * size);
        st.weight[static_cast<size_t> (k)] = st.lowSide ? crossoverLow (hz) : 1.0 - crossoverLow (hz);
    }
}

void Engine::prepare (double sampleRate, int maxBlockSize)
{
    sr = sampleRate;
    scale = sr >= 176400.0 ? 4 : (sr >= 88200.0 ? 2 : 1);
    blockSize = 128 * scale;

    prepareStage (shortSide, 512 * scale, false);
    prepareStage (midSide, 2048 * scale, true);

    const int tonalSize = 4096 * scale;
    tonalAnalyzer.prepare (tonalSize, tonalSize / 4, FrameAnalyzer::Window::hann);
    tonal.prepare (sr, tonalSize, (tonalSize / 4) / sr);
    tonalPath.prepare (tonalSize, blockSize, tonalSize / 4, shadowCount);
    shadowChunk.assign (static_cast<size_t> (shadowCount), std::vector<float> (static_cast<size_t> (blockSize), 0.0f));
    tonalFreqs.assign (static_cast<size_t> (tonalSize + 1), 0.0);
    for (int k = 0; k <= tonalSize; ++k)
        tonalFreqs[static_cast<size_t> (k)] = k * sr / (2.0 * tonalSize);
    notchCount = 0;

    // 分析（と FIR の作り直し）の時期を段ごとにずらす。短い側は毎塊、中くらいの側は 4 塊ごと、長い側は 8 塊ごとなので、
    // そのままだと 8 塊に 1 回、3 段の重い処理が同じ塊に重なる。中くらいの側を 2 塊、長い側を 4 塊早めて、
    // 中くらいの側は 1・5 番目、長い側は 3 番目の塊に分ける（1 塊の処理が一番重いときを軽くする。平均の負荷は変わらない）
    midSide.analyzer.setFirstHopEarlier (2 * blockSize);
    tonalAnalyzer.setFirstHopEarlier (4 * blockSize);

    monitorPath.prepare (tonalSize, blockSize, tonalSize / 4, 0);
    monitorOn = false;

    vad.prepare (sr, std::max (maxBlockSize, blockSize));
    voicedQuiet = static_cast<int> (0.05 * sr);
    chunkIn.assign (static_cast<size_t> (blockSize), 0.0f);
    chunkTonal.assign (static_cast<size_t> (blockSize), 0.0f);
    mixStep = static_cast<float> (1.0 / (0.01 * sr));
    meterCoef = 1.0 - std::exp (-1.0 / (0.3 * sr));

    calibrateNoise();

    // 学習した値の曲線を作る場所（区画の数から大きさが決まる）
    {
        std::lock_guard<std::mutex> lock (curveMutex);
        const size_t points = static_cast<size_t> (midSide.analyzer.bins() + shortSide.analyzer.bins());
        curveScratch.reserve (2 + points * 2);
        learnedCurve.reserve (2 + points * 2);
        if (! learnedCurve.empty())
            applyLearnedCurve (learnedCurve); // サンプルレートが変わっても、覚えた値を使い続ける
        // ロックの中で消す（外で消すと、その間に importLearned が立てた印まで消してしまう）
        hasPendingCurve.store (false);
    }

    broadbandActive = true;
    phase = 0;
    bypassMix = noiseOnlyMix = 0;
    inPower = outPower = 0;
    // 画面の値も、前の音の分を消す（狭帯域の谷と抑制量は、次の分析まで前のものが残るため）
    meters.noiseCurveValid.store (false);
    meters.notchCount.store (0);
    updateGainCurve();
}

void Engine::calibrateNoise()
{
    // 最小値の見積もりを本来の大きさに戻す倍率を、白色雑音で測る（6 秒）。
    // 白色雑音は毎回同じ並びで、倍率は段の構成（サンプルレートで決まる）だけで決まるので、一度測ったサンプルレートでは
    // 前の値を使う（prepare のたびの約 0.1 秒の計算を省く。ほかのインスタンスとも分け合う。値は測り直したときと同じ）
    struct Cached
    {
        double rate;
        float shortBias, midBias;
    };
    static std::mutex cacheMutex;
    static std::vector<Cached> cache;
    std::lock_guard<std::mutex> lock (cacheMutex);
    for (const auto& c : cache)
        if (c.rate == sr)
        {
            shortSide.noise.setCalibrationBias (c.shortBias);
            midSide.noise.setCalibrationBias (c.midBias);
            return;
        }

    WhiteNoise noise;
    for (auto* st : { &shortSide, &midSide })
        st->noise.beginCalibration();
    const int total = static_cast<int> (6.0 * sr);
    for (int i = 0; i < total; ++i)
    {
        const float x = noise.next();
        for (auto* st : { &shortSide, &midSide })
            if (st->analyzer.push (x))
                st->noise.push (st->analyzer.powers(), 0);
    }
    for (auto* st : { &shortSide, &midSide })
    {
        st->noise.finishCalibration();
        st->analyzer.reset();
    }
    cache.push_back ({ sr, shortSide.noise.calibrationBias(), midSide.noise.calibrationBias() });
}

void Engine::pushRequest (LearnRequest r) noexcept
{
    const unsigned w = requestWrite.load (std::memory_order_relaxed);
    if (w - requestRead.load (std::memory_order_acquire) >= kRequestSlots)
        return; // 音の処理が止まっている間に 16 回より多く押された。起こらない回数なので捨てる
    requests[w % kRequestSlots].store (r, std::memory_order_relaxed);
    requestWrite.store (w + 1, std::memory_order_release);
}

void Engine::handleRequests()
{
    const unsigned end = requestWrite.load (std::memory_order_acquire);
    for (unsigned r = requestRead.load (std::memory_order_relaxed); r != end; ++r)
    {
        switch (requests[r % kRequestSlots].load (std::memory_order_relaxed))
        {
            case LearnRequest::start:
                shortSide.noise.startLearning();
                midSide.noise.startLearning();
                break;
            case LearnRequest::stop:
                shortSide.noise.stopLearning();
                midSide.noise.stopLearning();
                curveDirty.store (true);
                break;
            case LearnRequest::clear:
                shortSide.noise.clearLearned();
                midSide.noise.clearLearned();
                curveDirty.store (true);
                break;
            case LearnRequest::none:
                break;
        }
        requestRead.store (r + 1, std::memory_order_release);
    }

    // 画面のスレッドとは try_lock だけで受け渡す（音の処理のスレッドを待たせない。取れなければ次の塊で）
    if (hasPendingCurve.load() || curveDirty.load())
    {
        std::unique_lock<std::mutex> lock (curveMutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            if (hasPendingCurve.exchange (false))
                applyLearnedCurve (pendingCurve);
            if (curveDirty.exchange (false))
                storeLearnedCurve();
        }
    }

    meters.learning.store (shortSide.noise.learning());
    meters.learned.store (shortSide.noise.hasLearned());
}

void Engine::storeLearnedCurve()
{
    // 中くらいの側の 1kHz まで、その上は短い側の区画を、周波数と「白色雑音に直した大きさ」の組にする
    curveScratch.clear();
    if (shortSide.noise.hasLearned() && midSide.noise.hasLearned())
    {
        curveScratch.push_back (1.0f);
        curveScratch.push_back (0.0f);
        int points = 0;
        auto add = [&] (Stage& st, double fromHz, double toHz)
        {
            const double binHz = sr / st.analyzer.fftSize();
            const auto& v = st.noise.learnedValues();
            for (int k = 0; k < st.analyzer.bins(); ++k)
            {
                const double hz = k * binHz;
                if (hz < fromHz || hz >= toHz)
                    continue;
                curveScratch.push_back (static_cast<float> (hz));
                curveScratch.push_back (static_cast<float> (10.0 * std::log10 (v[static_cast<size_t> (k)] * st.analyzer.toDensity() + 1.0e-30)));
                ++points;
            }
        };
        add (midSide, 0.0, 1000.0);
        add (shortSide, 1000.0, 1.0e9);
        curveScratch[1] = static_cast<float> (points);
    }
    std::swap (curveScratch, learnedCurve);
}

void Engine::applyLearnedCurve (const std::vector<float>& curve)
{
    if (! isValidCurve (curve))
    {
        // 空（学習した値のない設定を読み込んだ）か、読めない曲線: 覚えた値を使わない状態に戻す
        for (auto* st : { &shortSide, &midSide })
            st->noise.setLearned (false);
        return;
    }
    const int points = static_cast<int> (curve[1]);
    auto hzAt = [&] (int i) { return static_cast<double> (curve[static_cast<size_t> (2 + i * 2)]); };
    auto dbAt = [&] (int i) { return static_cast<double> (curve[static_cast<size_t> (3 + i * 2)]); };
    for (auto* st : { &shortSide, &midSide })
    {
        const double binHz = sr / st->analyzer.fftSize();
        auto& v = st->noise.learnedValues();
        int j = 0;
        for (int k = 0; k < st->analyzer.bins(); ++k)
        {
            const double hz = k * binHz;
            while (j + 2 < points && hzAt (j + 1) < hz)
                ++j;
            const double h0 = hzAt (j), h1 = hzAt (j + 1);
            const double t = h1 > h0 ? std::clamp ((hz - h0) / (h1 - h0), 0.0, 1.0) : 0.0;
            const double db = dbAt (j) + (dbAt (j + 1) - dbAt (j)) * t;
            v[static_cast<size_t> (k)] = static_cast<float> (std::pow (10.0, db / 10.0) / st->analyzer.toDensity());
        }
        st->noise.setLearned (true);
    }
}

std::vector<float> Engine::exportLearned()
{
    std::lock_guard<std::mutex> lock (curveMutex);
    return learnedCurve;
}

void Engine::importLearned (std::vector<float> curve)
{
    std::lock_guard<std::mutex> lock (curveMutex);
    if (! isValidCurve (curve))
        curve.clear(); // 読めない曲線は「学習した値なし」として扱う（そのまま持つと、次の保存でまた書き出してしまう）
    learnedCurve = curve;
    learnedCurve.reserve (curveScratch.capacity()); // 音の処理のスレッドで入れ替えた後も、作り直しで確保が起きないように
    pendingCurve = std::move (curve);
    hasPendingCurve.store (true);
}

double Engine::totalGainDb (double hz) const
{
    double db = 0;
    TonalTracker::addShape (notchList.data(), notchCount, &hz, 1, &db);
    const double w = crossoverLow (hz);
    if (w > 0)
        db += w * interpDb (midSide.gainDb, hz / (sr / midSide.analyzer.fftSize()));
    if (w < 1)
        db += (1.0 - w) * interpDb (shortSide.gainDb, hz / (sr / shortSide.analyzer.fftSize()));
    return db;
}

void Engine::onBroadbandFrame (Stage& st, const ParamValues& p, bool useLearned)
{
    st.noise.push (st.analyzer.powers(), quietNow);
    auto gs = gainSettings (p);
    gs.bands = ! st.lowSide; // 帯域でまとめるのは短い側だけ（低い帯域は、声の基音とファンの音を分ける細かさが要る）
    st.rule.compute (st.analyzer.powers(), st.noise.estimate (useLearned), gs, st.gainDb.data());

    // 設計の区画は、分析の区画の 2 倍の細かさ（区画の間は dB で直線補間）。受け持たない帯域は 0dB（素通し）
    auto& logMag = st.path.logMag;
    double largest = 0;
    for (size_t k = 0; k < logMag.size(); ++k)
    {
        const double w = st.weight[k];
        const double db = w > 0 ? w * interpDb (st.gainDb, static_cast<double> (k) * 0.5) : 0.0;
        logMag[k] = db * kDbToLn;
        largest = std::max (largest, -db);
    }
    if (largest < 0.01)
        st.path.bypass();
    else
        st.path.design();

    // 画面の線は、遅いほうの段（中くらいの側）の分析ごとに作り直す
    if (st.lowSide)
    {
        updateNoiseCurve (useLearned);
        updateGainCurve();
    }
}

void Engine::stopBroadband()
{
    for (auto* st : { &shortSide, &midSide })
    {
        st->analyzer.reset();
        st->noise.reset(); // 自動追従の見積もりだけ消す（学習した値は残る）
        st->rule.reset();
        std::fill (st->gainDb.begin(), st->gainDb.end(), 0.0f);
        st->path.bypass();
    }
    meters.noiseCurveValid.store (false);
    if (monitorOn)
        updateMonitor(); // 抑制ノイズ試聴を、狭帯域の分だけにする
    updateGainCurve();
}

void Engine::onTonalFrame (const ParamValues& p)
{
    const auto s = tonalSettings (p);
    if (p.on (P::tonalOn))
    {
        // 分析の窓（85ms）に声が残っている間も「声あり」とみなす（声が止まった直後に、窓の中の声の倍音を、狭帯域ノイズとして拾わないように）
        const bool voicedInWindow = quietNow < voicedQuiet + tonalAnalyzer.fftSize();
        tonal.analyze (tonalAnalyzer.powers(), tonalAnalyzer.toAmplitude(), voicedInWindow, s);
        notchCount = tonal.notches (notchList.data(), s);
    }
    else
    {
        tonal.reset();
        notchCount = 0;
    }
    // 谷の値を書いてから数を書く（数が増えたとき、画面が書く前の古い値の谷を一瞬描かないように）
    for (int i = 0; i < notchCount; ++i)
    {
        meters.notchHz[static_cast<size_t> (i)].store (notchList[static_cast<size_t> (i)].freq);
        meters.notchDepthDb[static_cast<size_t> (i)].store (notchList[static_cast<size_t> (i)].depthDb);
        meters.notchWidthHz[static_cast<size_t> (i)].store (notchList[static_cast<size_t> (i)].widthHz);
    }
    meters.notchCount.store (notchCount);

    if (notchCount == 0)
    {
        tonalPath.bypass();
    }
    else
    {
        auto& db = tonalPath.logMag;
        std::fill (db.begin(), db.end(), 0.0);
        TonalTracker::addShape (notchList.data(), notchCount, tonalFreqs.data(), static_cast<int> (tonalFreqs.size()), db.data());
        for (auto& v : db)
            v *= kDbToLn;
        tonalPath.design();
    }

    if (monitorOn)
        updateMonitor();
    updateGainCurve();
}

void Engine::updateGainCurve()
{
    // 画面の抑制量の線（中くらいの側の区切りと狭帯域の区切りごと。160 点なので軽い）
    for (int i = 0; i < EngineMeters::kNoiseCurvePoints; ++i)
        meters.gainCurveDb[static_cast<size_t> (i)].store (static_cast<float> (totalGainDb (EngineMeters::noiseCurveHz (i))));
}

void Engine::updateMonitor()
{
    // 削った分の大きさ √(1 − G²)（G は 3 段を合わせた残す割合）
    auto& logMag = monitorPath.logMag;
    for (size_t k = 0; k < logMag.size(); ++k)
    {
        const double g = std::pow (10.0, totalGainDb (tonalFreqs[k]) / 20.0);
        logMag[k] = 0.5 * std::log (std::max (1.0 - g * g, 1.0e-6));
    }
    monitorPath.design();
}

void Engine::updateNoiseCurve (bool useLearned)
{
    // 2 つの段の受け持ちが半々になる所（約 500Hz）より下は中くらいの側、上は短い側の見積もり
    for (int i = 0; i < EngineMeters::kNoiseCurvePoints; ++i)
    {
        const double hz = EngineMeters::noiseCurveHz (i);
        const Stage& st = crossoverLow (hz) >= 0.5 ? midSide : shortSide;
        const double v = interpolate (st.noise.estimate (useLearned), st.analyzer.bins(), hz / (sr / st.analyzer.fftSize()));
        meters.noiseCurveDb[static_cast<size_t> (i)].store (static_cast<float> (10.0 * std::log10 (v * st.analyzer.toDensity() + 1.0e-30)));
    }
    meters.noiseCurveValid.store (true);
}

void Engine::setShadowCount (int count)
{
    shadowCount = std::max (0, count);
}

void Engine::process (float* data, int n, const ParamValues& p, float* const* shadow)
{
    if (shadow == nullptr || shadowCount == 0)
        shadow = nullptr;
    handleRequests();
    vad.setThreshold (p.get (P::rnnThreshold) * 0.01f);
    const bool useLearned = p.learnedMode();

    // 抑制ノイズ試聴: 入れたらすぐ（次の塊から）特性を作る。切ったら素通しに戻す
    if (p.on (P::noiseOnly) != monitorOn)
    {
        monitorOn = p.on (P::noiseOnly);
        if (monitorOn)
            updateMonitor();
        else
            monitorPath.bypass();
    }
    // 抑制量上限 0dB（学習中を除く）では、広い帯域の側を止める
    const bool broadbandOn = p.get (P::maxReduction) > 0.0 || shortSide.noise.learning();

    const float bypassTarget = p.on (P::bypass) ? 1.0f : 0.0f;
    const float noiseOnlyTarget = p.on (P::noiseOnly) ? 1.0f : 0.0f;

    double sumIn = 0, sumOut = 0;
    for (int done = 0; done < n;)
    {
        // FIR の塊と分析の間隔（どちらも blockSize の倍数）にそろえて、区切って処理する
        const int len = std::min (n - done, blockSize - phase);

        // 広い帯域の側の入り切りは、塊の頭でだけ行う。止めるときに分析の時期を数え直すので、塊の途中で行うと
        // （ホストの塊が blockSize の倍数でないとき）、戻した後の分析が FIR の塊の境目からずれ、FIR の作り直しが 1 塊遅れる
        if (phase == 0 && broadbandOn != broadbandActive)
        {
            if (! broadbandOn)
                stopBroadband();
            broadbandActive = broadbandOn;
        }

        // 1. 長い FIR（狭帯域ノイズ）と、その分析（入力で）
        for (int i = 0; i < len; ++i)
        {
            const float x = data[done + i];
            chunkIn[static_cast<size_t> (i)] = x;
            chunkTonal[static_cast<size_t> (i)] = tonalPath.fir.process (x);
            if (shadow != nullptr)
                for (int c = 0; c < shadowCount; ++c)
                    shadowChunk[static_cast<size_t> (c)][static_cast<size_t> (i)] = tonalPath.shadow[static_cast<size_t> (c)]->process (shadow[c][done + i]);
            if (tonalAnalyzer.push (x))
                onTonalFrame (p);
        }

        // 2. 声の判定（狭帯域ノイズを消した後の音で）
        vad.process (chunkTonal.data(), len);
        quietNow = vad.quietSamples();
        voiced = quietNow < voicedQuiet;

        // 3. 中くらいの FIR と短い FIR、それぞれの分析（狭帯域ノイズを消した後の音で）
        for (int i = 0; i < len; ++i)
        {
            const float x = chunkIn[static_cast<size_t> (i)];
            const float y1 = chunkTonal[static_cast<size_t> (i)];
            const float y2 = midSide.path.fir.process (y1);
            const float y3 = shortSide.path.fir.process (y2);
            const float removed = monitorPath.fir.process (x);
            if (shadow != nullptr)
                for (int c = 0; c < shadowCount; ++c)
                {
                    const auto ci = static_cast<size_t> (c);
                    shadow[c][done + i] = shortSide.path.shadow[ci]->process (midSide.path.shadow[ci]->process (shadowChunk[ci][static_cast<size_t> (i)]));
                }

            if (broadbandActive)
                for (auto* st : { &midSide, &shortSide })
                {
                    st->noise.observe (y1);
                    if (st->analyzer.push (y1))
                        onBroadbandFrame (*st, p, useLearned);
                }

            noiseOnlyMix += std::clamp (noiseOnlyTarget - noiseOnlyMix, -mixStep, mixStep);
            bypassMix += std::clamp (bypassTarget - bypassMix, -mixStep, mixStep);
            float out = y3 + (removed - y3) * noiseOnlyMix;
            out += (x - out) * bypassMix;
            data[done + i] = out;

            inPower += meterCoef * (static_cast<double> (x) * x - inPower);
            outPower += meterCoef * (static_cast<double> (y3) * y3 - outPower);
            sumIn += static_cast<double> (x) * x;
            sumOut += static_cast<double> (out) * out;
        }

        done += len;
        phase = (phase + len) % blockSize;
    }

    updateLevelMeters (n, sumIn, sumOut);
}

void Engine::updateLevelMeters (int n, double sumIn, double sumOut)
{
    meters.voice.store (voiced);
    meters.reductionDb.store (static_cast<float> (std::max (0.0, 10.0 * std::log10 ((inPower + 1.0e-20) / (outPower + 1.0e-20)))));
    if (n <= 0)
        return;
    // 入出力の音量は、塊の RMS を約 0.3 秒でならす（画面のメーター用）
    const float a = static_cast<float> (1.0 - std::exp (-n / (0.3 * sr)));
    auto smooth = [a] (std::atomic<float>& meter, double power)
    {
        const float db = static_cast<float> (10.0 * std::log10 (power + 1.0e-12));
        meter.store (meter.load() + a * (db - meter.load()));
    };
    smooth (meters.inputDb, sumIn / n);
    smooth (meters.outputDb, sumOut / n);
}

} // namespace vcab::denoise
