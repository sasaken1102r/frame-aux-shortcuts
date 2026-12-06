// カーソルの判定と、aux の扱いの決め方の実装。
#include "head_pointer.h"

#include "keymap.h"

#include <algorithm>

bool isHeadPointer(const PointerSample& sample) {
    return sample.controllers <= 0;
}

AuxMode decideAuxMode(bool shortcutsOn, bool handBackOption, bool headPointer, bool paused) {
    if (!shortcutsOn) return AuxMode::Original;
    if (paused) return AuxMode::Paused;
    return handBackOption && headPointer ? AuxMode::HandedBack : AuxMode::Shortcuts;
}

unsigned auxPressCode(AuxMode mode) {
    switch (mode) {
        case AuxMode::Shortcuts: return kAuxStandInCode;
        case AuxMode::HandedBack:
        case AuxMode::Paused: return kAuxOriginalCode;
        case AuxMode::Original: return 0;
    }
    return 0;
}

PressUse pressUseFor(AuxMode mode, const PressResult& result) {
    if (!result.decided() || mode == AuxMode::Original) return PressUse::Ignore;
    if (result.kind == PressResult::Kind::Toggle) return PressUse::TogglePause;
    return mode == AuxMode::Shortcuts ? PressUse::Shortcut : PressUse::Ignore;
}

void HeadPointerTracker::reset(int64_t nowMs) {
    stable_ = false;
    waiting_ = false;
    since_ = nowMs;
    graceUntil_ = nowMs + params_.startGraceMs;
}

bool HeadPointerTracker::update(bool headPointer, int64_t nowMs) {
    if (headPointer == stable_) {
        waiting_ = false;
        return stable_;
    }
    if (!waiting_) {
        waiting_ = true;
        since_ = nowMs;
    }
    int64_t at = since_ + (headPointer ? params_.enterMs : params_.leaveMs);
    if (headPointer) at = std::max(at, graceUntil_);
    if (nowMs >= at) {
        stable_ = headPointer;
        waiting_ = false;
    }
    return stable_;
}
