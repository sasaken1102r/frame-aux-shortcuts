// 視界のお知らせの中身の決め方。
#include "hud_message.h"

#include "eye_actions.h"
#include "i18n.h"
#include "media.h"
#include "osc.h"
#include "recenter.h"

std::string reasonText(Language language, const std::string& reason) {
    const UiText& t = uiText(language);
    if (reason == "no_steamvr") return t.reasonNoSteamVr;
    if (reason == "room_view_api") return t.reasonRoomViewApi;
    if (reason == "app_missing") return t.reasonPerfMissing;
    if (reason == "app_stopped") return t.reasonPerfStopped;
    if (reason == "no_command") return t.reasonNoCommand;
    if (reason == "no_pc") return t.reasonNoPc;
    if (reason == kReasonNoPlayer) return t.reasonNoPlayer;
    if (reason == kReasonMediaUnsupported) return t.reasonMediaUnsupported;
    if (reason == kReasonNotWorn) return t.reasonNotWorn;
    if (reason == kReasonNotTracking) return t.reasonNotTracking;
    if (reason == kReasonEyeMissing) return t.reasonEyeMissing;
    if (reason == kReasonEyeOutdated) return t.reasonEyeOutdated;
    if (reason == kReasonEyePanelStopped) return t.reasonEyePanelStopped;
    if (reason == kReasonEyeNoAnswer) return t.reasonEyeNoAnswer;
    if (reason == kReasonEyeNotFitted) return t.reasonEyeNotFitted;
    if (reason == kReasonEyeBusy) return t.reasonEyeBusy;
    if (reason == kReasonEyeRecenterBusy) return t.reasonEyeRecenterBusy;
    if (reason == kReasonEyeNotRunning) return t.reasonEyeNotRunning;
    if (reason == kReasonEyeNoCameras) return t.reasonEyeNoCameras;
    if (reason == kReasonEyeCamerasCalibrating) return t.reasonEyeCamerasCalibrating;
    if (reason == kReasonEyeCamerasNoVideo) return t.reasonEyeCamerasNoVideo;
    if (reason == kReasonEyeLocked) return t.reasonEyeLocked;
    return t.reasonFailed;
}

namespace {

/**
 * 組み込みの OSC の送信の結果か（値が "osc:<アドレス>"）。
 * @param press 押し方の結果
 * @param address そうならアドレスの書き込み先
 * @return そうなら true
 */
bool oscAddressOf(const PressRecord& press, std::string& address) {
    const std::string prefix = kOscValuePrefix;
    if (press.action != ActionType::Command || press.value.compare(0, prefix.size(), prefix) != 0) return false;
    address = press.value.substr(prefix.size());
    return true;
}

}  // namespace

bool makeHudToast(const PressRecord& press, Language language, HudToast& toast) {
    const int slot = press.slot();
    if (slot < 0 || press.action == ActionType::None) return false;
    const UiText& t = uiText(language);
    HudToast out;
    out.sub = slotLabel(language, slot);
    std::string oscAddress;
    if (oscAddressOf(press, oscAddress)) {
        const bool voice = oscAddress == kVrchatVoiceAddress;
        if (!press.ok) {
            out.error = true;
            out.tone = HudToast::Tone::Danger;
            out.title = voice ? t.failVrcVoice : t.failOsc;
            out.sub += t.subSep + reasonText(language, press.reason);
        } else {
            out.icon = voice ? Icon::Mic : Icon::Terminal;
            out.tone = HudToast::Tone::Neutral;
            out.title = voice ? std::string(t.hudVrcVoice) : formatText(t.hudOscFormat, oscAddress);
        }
        toast = out;
        return true;
    }
    if (!press.ok) {
        out.error = true;
        out.tone = HudToast::Tone::Danger;
        switch (press.action) {
            case ActionType::MicMuteToggle: out.title = t.failMic; break;
            case ActionType::BrightnessCycle: out.title = t.failBright; break;
            case ActionType::RoomViewToggle: out.title = t.failPass; break;
            case ActionType::Screenshot: out.title = t.failShot; break;
            case ActionType::PerfOverlayToggle: out.title = t.failPerf; break;
            case ActionType::DashboardOpen: out.title = t.failDash; break;
            case ActionType::Recenter: out.title = t.failRecenter; break;
            case ActionType::OriginalAux: out.title = t.failOriginal; break;
            case ActionType::MediaPlayPause: out.title = t.failMediaPlayPause; break;
            case ActionType::MediaNext: out.title = t.failMediaNext; break;
            case ActionType::MediaPrevious: out.title = t.failMediaPrevious; break;
            case ActionType::EyeRecenter: out.title = t.failEyeRecenter; break;
            case ActionType::EyeFit: out.title = press.value == kEyeStopped ? t.failEyeStop : t.failEyeFit; break;
            case ActionType::EyeRelearn: out.title = t.failEyeRelearn; break;
            case ActionType::Command: out.title = t.failCmd; break;
            case ActionType::None: return false;
        }
        out.sub += t.subSep + reasonText(language, press.reason);
        toast = out;
        return true;
    }
    switch (press.action) {
        case ActionType::MicMuteToggle:
            if (press.value == "muted") {
                out.icon = Icon::MicOff;
                out.tone = HudToast::Tone::Danger;
                out.title = t.hudMicMuted;
            } else if (press.value == "unmuted") {
                out.icon = Icon::Mic;
                out.tone = HudToast::Tone::Success;
                out.title = t.hudMicOn;
            } else {
                out.icon = Icon::Mic;
                out.tone = HudToast::Tone::Neutral;
                out.title = t.hudMicToggled;
            }
            break;
        case ActionType::BrightnessCycle:
            out.icon = Icon::Sun;
            out.tone = HudToast::Tone::Accent;
            out.title = formatText(t.hudBrightFormat, press.value);
            break;
        case ActionType::RoomViewToggle:
            out.icon = Icon::Eye;
            out.tone = press.value == "on" ? HudToast::Tone::Accent : HudToast::Tone::Neutral;
            out.title = press.value == "on" ? t.hudPassOn : t.hudPassOff;
            break;
        case ActionType::Screenshot:
            out.icon = Icon::Camera;
            out.tone = HudToast::Tone::Accent;
            out.title = t.hudShot;
            break;
        case ActionType::PerfOverlayToggle:
            out.icon = Icon::Chart;
            out.tone = press.value == "hidden" ? HudToast::Tone::Neutral : HudToast::Tone::Accent;
            out.title = press.value == "shown" ? t.hudPerfShown : (press.value == "hidden" ? t.hudPerfHidden : t.hudPerfToggled);
            break;
        case ActionType::DashboardOpen: return false;  // 開いたダッシュボードが手応えになる
        case ActionType::Recenter:
            // 1 秒以内の 2 回目（し直さなかった）も、向きは今リセットしたところなので同じお知らせ
            out.icon = Icon::Recenter;
            out.tone = HudToast::Tone::Accent;
            out.title = t.hudRecenter;
            break;
        case ActionType::OriginalAux: return false;  // 開く・クリックした結果が手応えになる（失敗だけ出す）
        case ActionType::MediaPlayPause:
        case ActionType::MediaNext:
        case ActionType::MediaPrevious:
            // 1 行目は何をしたか、2 行目は曲名（分からなければ押し方のまま）
            if (press.value == kMediaPlaying) {
                out.icon = Icon::Play;
                out.tone = HudToast::Tone::Accent;
                out.title = t.hudMediaPlaying;
            } else if (press.value == kMediaPaused) {
                out.icon = Icon::Pause;
                out.tone = HudToast::Tone::Neutral;
                out.title = t.hudMediaPaused;
            } else {
                const bool next = press.action == ActionType::MediaNext;
                out.icon = next ? Icon::SkipNext : Icon::SkipPrevious;
                out.tone = HudToast::Tone::Accent;
                out.title = next ? t.hudMediaNext : t.hudMediaPrevious;
            }
            if (!press.track.empty()) out.sub = press.track;
            break;
        case ActionType::EyeRecenter:
        case ActionType::EyeFit:
            // 始めたときは出さない（frameeyeosc がすぐ正面に点を出すので、視界の下のお知らせで目をそらさせない）。
            // 途中のフィットを止めたときだけ出す
            if (press.value != kEyeStopped) return false;
            out.icon = Icon::EyeFit;
            out.tone = HudToast::Tone::Neutral;
            out.title = t.hudEyeStopped;
            break;
        case ActionType::EyeRelearn:
            // 点を見る必要は無いので、始めたことを出す（ほかに手応えが無い。30 秒かかることも伝える）
            out.icon = Icon::EyeRelearn;
            out.tone = HudToast::Tone::Accent;
            out.title = t.hudEyeRelearning;
            out.sub += t.subSep + std::string(t.hudEyeRelearnSub);
            break;
        case ActionType::Command:
            out.icon = Icon::Terminal;
            out.tone = HudToast::Tone::Neutral;
            out.title = press.value.empty() ? t.hudCmd : press.value;  // 実行したコマンドの名前
            out.sub += t.subSep + std::string(t.hudCmd);
            break;
        case ActionType::None: return false;
    }
    toast = out;
    return true;
}

HudToast makeHandBackToast(bool handedBack, Language language) {
    const UiText& t = uiText(language);
    HudToast out;
    out.icon = Icon::Pointer;
    if (handedBack) {
        out.tone = HudToast::Tone::Accent;
        out.title = t.hudHandBack;
        out.sub = t.hudHandBackSub;
    } else {
        // 戻したわけ（コントローラーがつながった・設定をオフにした）が 2 つあるので、2 行目は書かない
        out.tone = HudToast::Tone::Neutral;
        out.title = t.hudShortcutsBack;
    }
    return out;
}

HudToast makePauseToast(bool paused, bool handedBack, Language language) {
    const UiText& t = uiText(language);
    HudToast out;
    if (paused) {
        // 灰色の一時停止（2 本の棒）。2 行目は戻し方（止めている間はパネルの見出しにしか出ないので、ここで伝える）
        out.icon = Icon::Pause;
        out.tone = HudToast::Tone::Neutral;
        out.title = t.hudPaused;
        out.sub = t.hudPausedSub;
    } else {
        out.icon = Icon::Play;
        out.tone = HudToast::Tone::Accent;
        out.title = t.hudResumed;
        // コントローラーが無い間は aux がまだ元の動きなので、そのことを書く
        if (handedBack) out.sub = t.hudResumedHandBackSub;
    }
    return out;
}
