// aux の元の動きの長押しの決め方の実装。
#include "aux_hold.h"

#include "keymap.h"

bool startsAuxHold(const PressResult& result, ActionType longPressAction) {
    return result.kind == PressResult::Kind::LongPress && longPressAction == ActionType::OriginalAux;
}

const char* auxHoldEndText(AuxHoldEnd end) {
    switch (end) {
        case AuxHoldEnd::None: return "続けます";
        case AuxHoldEnd::Released: return "aux を離した";
        case AuxHoldEnd::TooLong: return "上限の時間を超えた";
        case AuxHoldEnd::VrLost: return "SteamVR とのつながりが切れた";
        case AuxHoldEnd::ConfigChanged: return "長押しの割り当てが変わった";
        case AuxHoldEnd::ModeChanged: return "aux の扱いが変わった";
        case AuxHoldEnd::Shutdown: return "終わる";
    }
    return "";
}

AuxHoldEnd AuxHoldTracker::onKey(unsigned code, int value) const {
    if (!holding_) return AuxHoldEnd::None;
    return code == kAuxOriginalCode && value == 0 ? AuxHoldEnd::Released : AuxHoldEnd::None;
}

AuxHoldEnd AuxHoldTracker::onTick(int64_t nowMs, bool vrConnected) const {
    if (!holding_) return AuxHoldEnd::None;
    if (heldWithVr_ && !vrConnected) return AuxHoldEnd::VrLost;
    if (nowMs - startMs_ >= kMaxAuxHoldMs) return AuxHoldEnd::TooLong;
    return AuxHoldEnd::None;
}

AuxHoldEnd AuxHoldTracker::onConfig(ActionType longPressAction) const {
    if (!holding_) return AuxHoldEnd::None;
    return longPressAction == ActionType::OriginalAux ? AuxHoldEnd::None : AuxHoldEnd::ConfigChanged;
}
