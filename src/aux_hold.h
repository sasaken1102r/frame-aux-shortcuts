// aux の元の動きの長押し（離すまで KEY_SELECT を押したままにして、SteamVR のドラッグ・スクロールに使う）の決め方。
// いつ押したままにするか・いつやめるかだけを決める純粋なクラスで、実機無しで試せる。
// 対応表の書き換えと KEY_SELECT の書き込みは keymap.h（keymap_guard::beginHold・endHold）が行う。
#pragma once

#include "config_types.h"
#include "press_detector.h"

#include <cstdint>

/**
 * 押したままにする長さの上限（ms）。本物の aux を離したのに、その離しがカーネルで捨てられた（押したままにし始める
 * 数 µs の間に離した）ときも、ここで必ずやめる（その前でも、もう一度 aux を押して離せばやめる）。
 */
constexpr int64_t kMaxAuxHoldMs = 120 * 1000;

/** 押したままをやめる理由（ログ用の文言は auxHoldEndText()）。 */
enum class AuxHoldEnd {
    None,           ///< やめない
    Released,       ///< 本物の aux を離した（KEY_SELECT の離しは、カーネルがそのまま SteamVR に届けた）
    TooLong,        ///< kMaxAuxHoldMs を超えた
    VrLost,         ///< SteamVR とのつながりが切れた
    ConfigChanged,  ///< 長押しの割り当てが aux の元の動きでなくなった
    ModeChanged,    ///< aux を SteamVR に返した・置き換えをやめた
    Shutdown,       ///< 本体が終わる
};

/**
 * 確定した押し方で、aux を押したままにし始めるか（長押しに aux の元の動きを割り当てたとき）。
 * 1〜5 回押しは、割り当てが aux の元の動きでも今までどおり 1 回押す（クリック）。
 * @param result 確定した押し方
 * @param longPressAction 長押しの割り当ての種類
 * @return 押したままにし始めるなら true
 */
bool startsAuxHold(const PressResult& result, ActionType longPressAction);

/**
 * やめる理由のログ用の文言。
 * @param end 理由
 * @return 文言（"離した" など）
 */
const char* auxHoldEndText(AuxHoldEnd end);

/**
 * 押したままの様子を追う。始めた時刻と、そのとき SteamVR につながっていたかを覚えて、やめどきを返す。
 * 呼び方: 始めたら start()、やめたら clear()。gpio-keys のキーのイベントは onKey()、それ以外のときは
 * nextDeadlineMs() までに onTick()、設定が変わったら onConfig() を呼ぶ。どれも、やめるべきなら理由を返す（自分では clear() しない）。
 */
class AuxHoldTracker {
public:
    /**
     * 押したままにし始めた。
     * @param nowMs 今の時刻（ms、単調増加）
     * @param vrConnected SteamVR につながっていれば true（つながっていたときだけ、切れたらやめる）
     */
    void start(int64_t nowMs, bool vrConnected) {
        holding_ = true;
        startMs_ = nowMs;
        heldWithVr_ = vrConnected;
    }

    /** 押したままをやめた（やめていた）。 */
    void clear() { holding_ = false; }

    /** @return 押したままにしている間なら true */
    bool holding() const { return holding_; }

    /**
     * gpio-keys のキーのイベント。押したままの間は対応表が 353 なので、本物の aux の離しは KEY_SELECT（353）の 0 で来る。
     * 自分で書いた 353 の押し（1）・オートリピート（2）・置き換え先（656）のイベントではやめない。
     * @param code キーコード
     * @param value 0 なら離す、1 なら押す、2 ならオートリピート
     * @return やめる理由（やめなければ None）
     */
    AuxHoldEnd onKey(unsigned code, int value) const;

    /**
     * 時間の経過と SteamVR のつながりを伝える。
     * @param nowMs 今の時刻（ms、単調増加）
     * @param vrConnected SteamVR につながっていれば true
     * @return やめる理由（やめなければ None）
     */
    AuxHoldEnd onTick(int64_t nowMs, bool vrConnected) const;

    /**
     * 設定が変わった。長押しの割り当てが aux の元の動きのままなら続ける（ほかの設定の保存では、ドラッグを切らない）。
     * @param longPressAction 新しい長押しの割り当ての種類
     * @return やめる理由（やめなければ None）
     */
    AuxHoldEnd onConfig(ActionType longPressAction) const;

    /**
     * 次に onTick() を呼ぶべき時刻（上限の時刻）。
     * @return 時刻（ms）。押したままでなければ -1
     */
    int64_t nextDeadlineMs() const { return holding_ ? startMs_ + kMaxAuxHoldMs : -1; }

private:
    bool holding_ = false;     ///< 押したままにしている
    bool heldWithVr_ = false;  ///< 始めたとき SteamVR につながっていた
    int64_t startMs_ = 0;      ///< 始めた時刻
};
