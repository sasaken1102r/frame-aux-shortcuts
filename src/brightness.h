// 明るさの切り替えの計算（スライダーの % と steamvr/analogGain の値の変換、次の段の選び方）。OpenVR を使わないので単体テストできる。
#pragma once

#include <cstddef>
#include <vector>

/**
 * 明るさのスライダーの % を steamvr/analogGain の値にする（SteamVR の設定画面と同じ式）。
 * 100% 未満は (%/100)^2.2、100% 以上は %/100。
 * @param percent スライダーの %
 * @return analogGain の値
 */
double brightnessPercentToGain(double percent);

/**
 * steamvr/analogGain の値をスライダーの % に戻す（brightnessPercentToGain の逆）。
 * 1 未満は 100 * 値^(1/2.2)、1 以上は 100 * 値。
 * @param gain analogGain の値
 * @return スライダーの %
 */
double brightnessGainToPercent(double gain);

/**
 * 今の analogGain に一番近い段の、次の段を選ぶ（最後の段の次は最初の段）。
 * @param levels 段の一覧（スライダーの %）。空でないこと
 * @param currentGain 今の analogGain
 * @return 次に書く段の index
 */
size_t nextBrightnessIndex(const std::vector<double>& levels, double currentGain);

/**
 * 明るさタブの注意書きの重さ。スタンバイから起きたあと、暗い段ほど画面がつくまでに時間がかかる
 * （Frame のバックライトの部品の作りによるもので、壊れるわけではない。明るさを切り替えるとすぐつく）。
 */
enum class BrightnessWakeWarning {
    None,  ///< 40% 以上（何も出さない）
    Slow,  ///< 15〜35%（黄色。画面がつくまで数秒長くかかる）
    Dark,  ///< 10%（赤。画面が 2 分ほど暗いままになることがある）
};

/** これより暗い段で、起きたあと画面がつくまでが長くなる（スライダーの %）。 */
constexpr double kBrightnessWakeSlowPct = 40.0;
/** これより暗い段で、起きたあと画面が 2 分ほど暗いままになることがある（スライダーの %）。 */
constexpr double kBrightnessWakeDarkPct = 15.0;

/**
 * 1 つの段の注意の重さ。
 * @param percent 段（スライダーの %）
 * @return 40% 以上は None、15〜35% は Slow、15% より下は Dark
 */
BrightnessWakeWarning brightnessWakeWarning(double percent);

/**
 * 段の一覧の注意の重さ（一番暗い段で決める）。
 * @param levels 段の一覧（スライダーの %）
 * @return 一番暗い段の重さ（空なら None）
 */
BrightnessWakeWarning brightnessWakeWarning(const std::vector<double>& levels);

/**
 * スタンバイから起きたあと、画面がつくまでのおよその秒数（koma-cute さんが測った値。
 * 35% 以上 約 1・30% 約 2・25% 約 3・20% 約 4・15% 約 7・10% 約 110 秒）。間の値は、暗い側の値にする。
 * @param percent 段（スライダーの %）
 * @return 秒
 */
int brightnessWakeSeconds(double percent);
