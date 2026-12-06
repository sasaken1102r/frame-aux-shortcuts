// 明るさの切り替えの計算の実装。
#include "brightness.h"

#include <algorithm>
#include <cmath>

double brightnessPercentToGain(double percent) {
    const double ratio = percent / 100.0;
    return percent < 100.0 ? std::pow(ratio, 2.2) : ratio;
}

double brightnessGainToPercent(double gain) {
    if (gain <= 0.0) return 0.0;
    return gain < 1.0 ? 100.0 * std::pow(gain, 1.0 / 2.2) : 100.0 * gain;
}

size_t nextBrightnessIndex(const std::vector<double>& levels, double currentGain) {
    if (levels.empty()) return 0;
    size_t nearest = 0;
    double best = INFINITY;
    for (size_t i = 0; i < levels.size(); ++i) {
        const double distance = std::fabs(brightnessPercentToGain(levels[i]) - currentGain);
        if (distance < best) {  // 同じ距離なら先の段（同じ % を 2 回書いたときも先のほうに合わせる）
            best = distance;
            nearest = i;
        }
    }
    return (nearest + 1) % levels.size();
}

BrightnessWakeWarning brightnessWakeWarning(double percent) {
    if (percent >= kBrightnessWakeSlowPct) return BrightnessWakeWarning::None;
    return percent >= kBrightnessWakeDarkPct ? BrightnessWakeWarning::Slow : BrightnessWakeWarning::Dark;
}

BrightnessWakeWarning brightnessWakeWarning(const std::vector<double>& levels) {
    if (levels.empty()) return BrightnessWakeWarning::None;
    return brightnessWakeWarning(*std::min_element(levels.begin(), levels.end()));
}

int brightnessWakeSeconds(double percent) {
    // { この % 以上なら, 秒 }（明るい順）
    static const struct {
        double percent;
        int seconds;
    } kTable[] = {{35, 1}, {30, 2}, {25, 3}, {20, 4}, {15, 7}};
    for (const auto& row : kTable) {
        if (percent >= row.percent) return row.seconds;
    }
    return 110;
}
