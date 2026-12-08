#include "TonalTracker.h"

#include <algorithm>
#include <cmath>

namespace vcab::denoise
{

namespace
{
constexpr int kFloorGap = 3;              // 山のすぐ隣は周りの平均に含めない（山の裾で平均が上がらないように）
constexpr int kMinFloorBins = 4;          // 探す範囲の下の端の近くで、周りの平均に使う後ろ側の区画の最小の数
constexpr double kHitRateSec = 0.5;       // 見えている割合を平均する時間
constexpr double kMinHitRate = 0.7;       // 削り始めるのに要る、見えている割合
constexpr double kForgetSeconds = 0.3;    // 削る前の山は、これだけ見えなければ忘れる
constexpr double kAttackSeconds = 0.2;    // 削り始めるときに、これだけかけて深くする
constexpr double kVoiceLowHz = 80;        // これより低い谷は太くする（声がないため）
constexpr double kMainsMaxHz = 2000;      // 電源の倍数とみなす上限（これより上は、倍数の間が狭くなりすぎる）
// 固定の値（2026-11-13 までは調整項目だった）
constexpr double kLowHz = 20, kHighHz = 16000; // 探す範囲
constexpr double kNeighborHz = 190;            // 周りの平均をとる範囲（前後）
constexpr double kReleaseSec = 2;              // 消えてから、これだけかけて外す
constexpr double kJumpSec = 0.5;               // 削っている山が消えて、これだけのうちに近くに新しい山が出たら、飛んだとみなす
constexpr double kJumpRange = 0.3;             // 「近く」とみなす範囲（消えた山の周波数に対する割合）
constexpr double kWidth2k = 70;                // 谷の幅（半値幅。2kHz のとき。周波数に比例）
constexpr double kLowWidth = 20;               // kVoiceLowHz より低い谷の幅
constexpr double kQuietDb = -96;               // これより小さい山は追いかけない（正弦波の振幅の dBFS）
constexpr double kSmoothSec = 0.1;             // 山を探す前に、区画の大きさ（dB）を時間でならす時定数（2026-11-18）
// 追いかけている山に当てはめる範囲（周波数の ±1.5%。ただし、区画の間を求める誤差やファンの回転の揺れの分として、少なくとも ±3Hz）。
// 前は「±1.5 区画か ±1.5% の広いほう」で、低い所では広すぎ（125Hz で ±14%）、削っている低い谷が声の基音に当てはまって追いかけていた（2026-12-08）
constexpr double kMatchRatio = 0.015, kMatchMinHz = 3;
// 声がある間も、削っている谷の周波数を追いかけるのは、これより上だけ（下は声の基音や低い倍音に引っぱられるため。2026-12-08）。
// 周波数が動く持続音（コイル鳴き 1.4〜2kHz など）は、これより上で、今までどおり追いかける
constexpr double kVoicedFollowHz = 1000;
// 声の倍音の列とみなすずれ（基音に対する割合）
constexpr double kHarmonicTolerance = 0.08;

// 電源の 50 / 60Hz のちょうど倍数か（ずれは 1.5Hz か 0.4% の広いほう。電源の周波数の揺れと、山の周波数の誤差の分）
bool isMainsHarmonic (double freq)
{
    if (freq > kMainsMaxHz)
        return false;
    const double tolerance = std::max (1.5, 0.004 * freq);
    for (const double base : { 50.0, 60.0 })
    {
        const double nearest = std::round (freq / base);
        if (nearest >= 1 && std::abs (freq - nearest * base) < tolerance)
            return true;
    }
    return false;
}

// freq が、基音 f0 の倍音（1 倍以上）に近いか
bool nearHarmonic (double freq, double f0)
{
    const double ratio = freq / f0;
    const double nearest = std::round (ratio);
    return nearest >= 1 && std::abs (ratio - nearest) < kHarmonicTolerance;
}
} // namespace

void TonalTracker::prepare (double sampleRate, int fftSize, double hop)
{
    sr = sampleRate;
    size = fftSize;
    hopSeconds = hop;
    binHz = sr / size;
    magDb.assign (static_cast<size_t> (size / 2 + 1), 0.0);
    smoothDb.assign (static_cast<size_t> (size / 2 + 1), 0.0);
    prefix.assign (static_cast<size_t> (size / 2 + 2), 0.0);
    rawDb.assign (static_cast<size_t> (size / 2 + 1), 0.0);
    rawPrefix.assign (static_cast<size_t> (size / 2 + 2), 0.0);
    candidates.reserve (256);
    rawCandidates.reserve (256);
    reset();
}

void TonalTracker::reset()
{
    for (auto& t : tracks)
        t = {};
    smoothFirst = true;
}

double TonalTracker::widthFor (double freq) const
{
    if (freq < kVoiceLowHz)
        return kLowWidth;
    // 2kHz での幅に比例。FIR（4096）で作れる細かさ（約 2 区画）より細くはしない
    return std::max (kWidth2k * freq / 2000.0, 2.0 * binHz);
}

void TonalTracker::findPeaks (const std::vector<double>& mag, std::vector<double>& pre, std::vector<Candidate>& out, double sensitivityDb) const
{
    const int half = size / 2;
    pre[0] = 0;
    for (int k = 0; k <= half; ++k)
        pre[static_cast<size_t> (k + 1)] = pre[static_cast<size_t> (k)] + mag[static_cast<size_t> (k)];

    const int kLow = std::max (3, static_cast<int> (kLowHz / binHz));
    const int kHigh = std::min (half - 3, static_cast<int> (std::min (kHighHz, sr * 0.45) / binHz));
    const int floorHalf = std::max (kFloorGap + 2, static_cast<int> (std::lround (kNeighborHz / binHz)));
    // 周りの平均は、前後を同じ数の区画でとる。前側が探す範囲の下の端（kLow）で足りないときは、後ろ側も同じ数に縮める（少なくとも kMinFloorBins）。
    // 前は 0Hz の区画まで入れていて、前側は直流やローカットで落ちた小さい値ばかり、後ろ側は普通の高さになり、40〜120Hz で平均が 5〜9dB 下がって
    // （感度 12dB が実質 3〜7dB）、ノイズの揺らぎの山を拾っていた（2026-12-08）。約 200Hz より上は前と同じ
    auto floorAt = [&] (int k)
    {
        const int a0 = std::max (kLow, k - floorHalf), a1 = std::max (a0, k - kFloorGap);
        const int nRight = std::min (std::max (a1 - a0, kMinFloorBins), floorHalf - kFloorGap); // clamp は下限が上限を超えると未定義なので使わない
        const int b0 = std::min (half + 1, k + kFloorGap + 1), b1 = std::min (half + 1, b0 + nRight);
        const double sum = (pre[static_cast<size_t> (a1)] - pre[static_cast<size_t> (a0)])
                         + (pre[static_cast<size_t> (b1)] - pre[static_cast<size_t> (b0)]);
        const int count = (a1 - a0) + (b1 - b0);
        return count > 0 ? sum / count : mag[static_cast<size_t> (k)];
    };

    out.clear();
    for (int k = kLow; k <= kHigh; ++k)
    {
        const double v = mag[static_cast<size_t> (k)];
        if (v < kQuietDb)
            continue; // 聞こえないほど小さい山は追いかけない
        bool isMax = true;
        for (int d = 1; d <= 2 && isMax; ++d)
            isMax = v >= mag[static_cast<size_t> (k - d)] && v > mag[static_cast<size_t> (k + d)];
        if (! isMax)
            continue;
        const double prominence = v - floorAt (k);
        if (prominence < sensitivityDb)
            continue;
        // 周波数を、区画の間まで細かく求める（3 点を通る放物線）
        const double a = mag[static_cast<size_t> (k - 1)], c = mag[static_cast<size_t> (k + 1)];
        const double den = a - 2 * v + c;
        const double off = std::abs (den) < 1.0e-12 ? 0.0 : std::clamp (0.5 * (a - c) / den, -0.5, 0.5);
        if (out.size() < 255)
            out.push_back ({ (k + off) * binHz, prominence, false, isMainsHarmonic ((k + off) * binHz) });
    }

}

void TonalTracker::analyze (const float* power, double toAmplitude, bool voiced, const TonalSettings& s)
{
    const int half = size / 2;
    const double ampDb = 20.0 * std::log10 (toAmplitude);
    // ---- 1. 声の倍音（等間隔に並んだ山）を、ならす前の大きさで見分ける ----
    for (int k = 0; k <= half; ++k)
        rawDb[static_cast<size_t> (k)] = 10.0 * std::log10 (static_cast<double> (power[k]) + 1.0e-24) + ampDb;
    findPeaks (rawDb, rawPrefix, rawCandidates, s.sensitivityDb);
    // VoiChanAlgoBox と同じ。
    // 電源の倍数でない山が 2 本以上ある列だけを声とみなす。ハムの列（100, 200, 300, 400Hz …）が「基音 100Hz の声」に
    // 見えないように。声の倍音がたまたま電源の倍数に重なっても（基音 130Hz の 650Hz など）、その山は倍音として守る
    double bestF0 = 0;
    int bestCount = 0;
    for (const auto& c : rawCandidates)
    {
        if (c.freq > 5000)
            break;
        for (int div = 1; div <= 6; ++div)
        {
            const double f0 = c.freq / div;
            if (f0 < 70)
                break; // div を増やすと f0 は下がる一方なので、この先は全部範囲の外
            if (f0 > 500)
                continue;
            int count = 0, notMains = 0;
            for (const auto& o : rawCandidates)
            {
                if (o.freq > 5000)
                    break;
                if (nearHarmonic (o.freq, f0))
                {
                    ++count;
                    if (! o.mains)
                        ++notMains;
                }
            }
            if (notMains >= 2 && count > bestCount)
            {
                bestCount = count;
                bestF0 = f0;
            }
        }
    }
    const bool harmonicVoice = bestCount >= 4;
    const bool voice = voiced || harmonicVoice;

    // ---- 2. 区画の大きさを、dB のまま時間でならしてから、削る山を探す ----
    // ノイズの揺らぎの山を低くし、揺らぎの山を持続音とみなしにくくする。大きさの 2 乗でならすと、周りの平均（dB の平均）が
    // 約 2.5dB 高く出て、持続音の突き出た量が減る。声がある間（RNNoise の判定か、倍音の判定）はならしを進めず、そのフレームの値を使う
    // （ならしの中に声の倍音が残り、声が止まった後に拾わないように。また、揺れる倍音をならすと止まった山に見え、持続音とみなすため。
    // 倍音の判定をならした大きさで行うと、RNNoise が見逃す高い歌声で倍音を削っていた。2026-11-19）
    const double smoothA = smoothFirst ? 0.0 : std::exp (-hopSeconds / kSmoothSec);
    for (int k = 0; k <= half; ++k)
    {
        const auto i = static_cast<size_t> (k);
        if (voice)
        {
            magDb[i] = rawDb[i];
            continue;
        }
        smoothDb[i] = smoothA * smoothDb[i] + (1.0 - smoothA) * rawDb[i];
        magDb[i] = smoothDb[i];
    }
    if (! voice)
        smoothFirst = false;
    findPeaks (magDb, prefix, candidates, s.sensitivityDb);
    if (harmonicVoice)
        for (auto& c : candidates)
            if (c.freq <= 5000 && nearHarmonic (c.freq, bestF0))
                c.harmonic = true;

    updateTracks (voice, s);
}

void TonalTracker::updateTracks (bool voiced, const TonalSettings& s)
{
    std::array<bool, kMaxTracks> matched {};

    for (const auto& c : candidates)
    {
        // 今追いかけている山に、近い候補（±1.5% か ±3Hz の広いほう）を当てはめる
        int best = -1;
        double bestDist = 1.0e9;
        for (int i = 0; i < static_cast<int> (tracks.size()); ++i)
        {
            const auto& t = tracks[static_cast<size_t> (i)];
            if (! t.used || (t.left && voiced))
                continue; // 飛んだ元の山は、声がある間は追いかけない（声の倍音に引っかかって残り続けないように）
            const double dist = std::abs (c.freq - t.freq);
            if (dist < std::max (kMatchMinHz, kMatchRatio * t.freq) && dist < bestDist)
            {
                bestDist = dist;
                best = i;
            }
        }
        if (best >= 0)
        {
            // 1 つの山に当てはめるのは、1 フレームに 1 つの候補だけ（近くに山が 2 つ見えたとき、居続けた時間を 2 回数えないように）
            if (matched[static_cast<size_t> (best)])
                continue;
            auto& t = tracks[static_cast<size_t> (best)];
            // 声の倍音と重なった候補でも、もう削っている山なら追いかけ続ける
            if (c.harmonic && ! t.active)
                continue;
            if (! voiced || (t.active && t.freq >= kVoicedFollowHz))
                t.freq += 0.3 * (c.freq - t.freq); // 山の動きに合わせて、ゆっくり動かす（まだ削っていない山と、削っている低い山は、声がある間は動かさない）
            if (! voiced)
                t.prominence += 0.3 * (c.prominence - t.prominence); // 声がある間は深さを固定する
            if (! voiced || t.active)
                t.presentSec += hopSeconds; // 声がある間は、まだ削っていない山の居続けた時間を数えない（声の倍音を拾わないように）
            t.missingSec = 0;
            t.left = false; // 声がないのにまた見えたなら、飛んでいなかった（一瞬見えなかっただけ）
            matched[static_cast<size_t> (best)] = true;
            continue;
        }
        if (voiced || c.harmonic)
            continue; // 新しい山は、声が出ていないフレームでだけ拾う

        for (int i = 0; i < static_cast<int> (tracks.size()); ++i)
        {
            auto& t = tracks[static_cast<size_t> (i)];
            if (! t.used)
            {
                t = {};
                t.used = true;
                t.freq = c.freq;
                t.prominence = c.prominence;
                t.presentSec = hopSeconds;
                matched[static_cast<size_t> (i)] = true;
                break;
            }
        }
    }

    // 見えている割合（声が出ていないフレームの、約 0.5 秒の移動平均）。とぎれとぎれの山（ノイズの揺らぎ）を持続音とみなさないように
    if (! voiced)
        for (int i = 0; i < static_cast<int> (tracks.size()); ++i)
        {
            auto& t = tracks[static_cast<size_t> (i)];
            if (t.used)
                t.hitRate += std::min (1.0, hopSeconds / kHitRateSec) * ((matched[static_cast<size_t> (i)] ? 1.0 : 0.0) - t.hitRate);
        }

    // 見えなかった山: 声が出ているフレームでは数えない（声に隠れて見えないだけ）
    for (int i = 0; i < static_cast<int> (tracks.size()); ++i)
    {
        auto& t = tracks[static_cast<size_t> (i)];
        if (! t.used || matched[static_cast<size_t> (i)])
            continue;
        if (! voiced)
            t.missingSec += hopSeconds;
        if (! t.active && t.fade <= 0 && t.missingSec > kForgetSeconds)
            t = {};
    }

    // 飛んだ先か: まだ削っていない、今見えている山の近くで、削っていた山が消えて間もないなら、同じ音が飛んだとみなしてすぐ削る。
    // 新しい山を見つけたときに 1 回だけ調べると、分析の窓（約 85ms）に飛ぶ前と後の両方が入るため、古い山がまだ見えていて
    // 判定できない（次のフレームからは、新しい山は追いかけている山になり、二度と調べない）。そのため、毎フレーム調べる
    if (! voiced)
        for (auto& n : tracks)
        {
            if (! n.used || n.missingSec > 0 || n.presentSec >= s.activateSec)
                continue;
            for (auto& t : tracks)
                if (&t != &n && t.used && t.fade >= 0.5 && ! t.jumpedFrom && t.missingSec > 0 && t.missingSec <= kJumpSec
                    && std::abs (n.freq - t.freq) <= kJumpRange * t.freq)
                {
                    n.presentSec = s.activateSec;
                    n.hitRate = 1;
                    t.jumpedFrom = true;
                    t.left = true;
                    break;
                }
        }

    // 削る山を選ぶ: 持続判定時間以上居続け、解除時間以上見えなくなっていないもののうち、突き出た量の大きい順に「本数」まで
    std::array<int, kMaxTracks> order {};
    int numEligible = 0;
    for (int i = 0; i < static_cast<int> (tracks.size()); ++i)
    {
        auto& t = tracks[static_cast<size_t> (i)];
        if (t.used && t.presentSec >= s.activateSec && t.hitRate >= kMinHitRate)
            t.confirmed = true;
        if (t.used && t.confirmed && ! t.left && t.missingSec < kReleaseSec)
            order[static_cast<size_t> (numEligible++)] = i;
    }
    std::sort (order.begin(), order.begin() + numEligible, [&] (int x, int y)
               { return tracks[static_cast<size_t> (x)].prominence > tracks[static_cast<size_t> (y)].prominence; });
    for (auto& t : tracks)
        t.active = false;
    for (int j = 0; j < std::min (numEligible, std::clamp (s.count, 1, kMaxNotches)); ++j)
        tracks[static_cast<size_t> (order[static_cast<size_t> (j)])].active = true;

    // 効き: 削る山は 0.2 秒で深く、外す山（消えた・選ばれなくなった）は「解除時間」で浅くする
    for (auto& t : tracks)
    {
        if (! t.used)
            continue;
        if (t.active && t.missingSec == 0)
            t.fade = std::min (1.0, t.fade + hopSeconds / kAttackSeconds);
        else
            t.fade = std::max (0.0, t.fade - hopSeconds / (t.left ? kAttackSeconds : kReleaseSec)); // 飛んだ元は、音がもうないので速く外す
        if (! t.active && t.fade <= 0 && t.missingSec >= kReleaseSec)
            t = {};
    }
}

int TonalTracker::notches (Notch* out, const TonalSettings& s) const
{
    std::array<Notch, kMaxTracks> all {};
    int count = 0;
    for (const auto& t : tracks)
    {
        if (! t.used || t.fade <= 0.0)
            continue;
        const double depth = std::min (t.prominence, s.maxDepthDb) * t.fade;
        if (depth <= 0.01)
            continue;
        all[static_cast<size_t> (count++)] = { static_cast<float> (t.freq), static_cast<float> (depth), static_cast<float> (widthFor (t.freq)) };
    }
    // 外している途中の谷が重なって上限を超えたときは、深い順に残す（追いかけている順に切ると、削っている最中の深い谷が落ちることがある）。
    // 超えないときは、並びを変えない
    if (count > kMaxNotches)
    {
        std::partial_sort (all.begin(), all.begin() + kMaxNotches, all.begin() + count,
                           [] (const Notch& a, const Notch& b) { return a.depthDb > b.depthDb; });
        count = kMaxNotches;
    }
    std::copy (all.begin(), all.begin() + count, out);
    return count;
}

void TonalTracker::addShape (const Notch* n, int count, const double* freqs, int points, double* db)
{
    // 谷は dB でガウス形（半値幅 = 幅）
    for (int j = 0; j < count; ++j)
    {
        const double sigma = n[j].widthHz / 2.3548;
        const double lo = n[j].freq - 4.0 * sigma, hi = n[j].freq + 4.0 * sigma;
        for (int i = 0; i < points; ++i)
        {
            const double f = freqs[i];
            if (f < lo || f > hi)
                continue;
            const double d = (f - n[j].freq) / sigma;
            db[i] -= n[j].depthDb * std::exp (-0.5 * d * d);
        }
    }
}

} // namespace vcab::denoise
