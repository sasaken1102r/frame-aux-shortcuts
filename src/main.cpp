// frame-aux-shortcuts: Steam Frame 本体の aux ボタン（電源ボタンの上）の長押し・1〜5 回押しに、アクションを割り当てる常駐アプリ。
//
// 仕組み: gpio-keys のキー対応表で aux（KEY_SELECT 353）を KEY_MACRO1（656）に置き換えて SteamVR に届かなくし、
// evdev を grab せずに読んで押し方を判定する。終わるとき（正常終了・SIGTERM・SIGINT・SIGHUP・SIGUSR2・SteamVR の終了・
// 致命的なシグナル）には必ず 656 → 353 に戻す。SIGKILL では戻らないので、そのときは --restore か再起動で戻す。
// 設定の run_in_background が false なら、設定パネル（frame-aux-shortcuts-panel）が動いている間だけ置き換える。
// 長押しに aux の元の動きを割り当てると、長押しが確定したときから本物の aux を離すまで、KEY_SELECT を押したままにして
// SteamVR に届ける（ドラッグ・スクロール。aux_hold.h・keymap.h の beginHold）。
// 設定の original_aux_on_head_pointer が true なら、SteamVR がヘッドセットのカーソルで操作している間（コントローラーが無い間）は
// 置き換えをやめて aux を SteamVR に返す（カーソルのクリックに使えるように）。
// aux をちょうど 10 回押すと、ショートカットを止める（置き換えをやめて aux を SteamVR に返す）・戻す。止めている間も
// gpio-keys を grab せずに読み続け、元のキーコード（353）で 10 回押しだけを数える。止めたことは覚えない（本体が終わるまで）。
// タップ（設定の actions.tap_2 / tap_3）に割り当てがあれば、ヘッドセットをかぶっている間だけ、ヘッドセットの姿勢を
// 250 Hz で読んで 2 回・3 回タップを判定する（tap_detector.h）。割り当てが無ければ姿勢は読まない（250 Hz で起きない）。
// 状態（最後の押し方・ミュート・明るさなど）は $XDG_RUNTIME_DIR/frame-aux-shortcuts/status.json に書き、設定パネルが読む。
// sudo は使わない（steamos は input グループなので /dev/input/event* を読み書きできる）。
#include "action_worker.h"
#include "actions.h"
#include "aux_hold.h"
#include "brightness.h"
#include "command.h"
#include "config.h"
#include "draw.h"
#include "head_pointer.h"
#include "hud_message.h"
#include "hud_overlay.h"
#include "hud_render.h"
#include "i18n.h"
#include "keymap.h"
#include "mic_monitor.h"
#include "osc.h"
#include "press_detector.h"
#include "room_view.h"
#include "runtime.h"
#include "sound.h"
#include "status.h"
#include "tap_detector.h"
#include "theme.h"
#include "vr_client.h"

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <memory>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

// バージョンは CMakeLists.txt の project(VERSION) から入る
#ifndef FRAME_AUX_SHORTCUTS_VERSION
#define FRAME_AUX_SHORTCUTS_VERSION "unknown"
#endif

namespace {

/** 止める知らせ（SIGTERM・SIGINT・SIGHUP・SIGUSR2）を受けたら、そのシグナルの番号が入る。 */
volatile std::sig_atomic_t gStopSignal = 0;

/** 終了コード: 引数の誤り。 */
constexpr int kExitCodeUsage = 2;
/**
 * 終了コード: 起動し直しても動けない（すでに常駐している・gpio-keys や aux ボタンが無い・開けない）か、
 * 設定パネルの「終了」（SIGUSR2）で終わった。systemd の RestartPreventExitStatus= と SuccessExitStatus= に書く。
 */
constexpr int kExitCodeNoRestart = 3;

constexpr int64_t kVrRetryMs = 3000;      ///< SteamVR につながらないとき、もう一度試す間隔
constexpr int64_t kVrPollMs = 250;        ///< SteamVR のイベント（終了の知らせ・room view）を読む間隔
constexpr int64_t kVrShotPollMs = 30;     ///< スクリーンショットの結果を待っている間、SteamVR のイベントを読む間隔
constexpr int64_t kConfigCheckMs = 1000;  ///< 設定ファイルの変更を確かめる間隔
constexpr int64_t kPanelCheckMs = 500;    ///< 設定パネルが動いているかを確かめる間隔（run_in_background が false のとき）
constexpr int64_t kSampleMs = 1000;       ///< 明るさ・パススルーを読む間隔
constexpr int64_t kAppsCheckMs = 2000;    ///< frame-perf-overlay の状態を読む間隔
constexpr int64_t kPointerPollMs = 500;   ///< カーソルの判定に使う値（コントローラーの数など）・ヘッドセットをかぶっているかを読む間隔
constexpr int64_t kTapSampleMs = kTapSamplePeriodUs / 1000;  ///< タップの判定のために姿勢を読む間隔（かぶっていて、タップを使う間だけ）
constexpr int64_t kTapMaxReadUs = 1000;  ///< タップの判定のために姿勢を読むのにこれより長くかかったら、その読み取りは使わない（µs）
constexpr int kMicFastMs = 1000;          ///< ミュートを読む間隔（ミュート中の表示か設定パネルが要るとき）
constexpr int kMicSlowMs = 5000;          ///< ミュートを読む間隔（それ以外）
/**
 * 元の動きのまま 10 回押して止めた・戻したあと、パススルーを押す前の状態に戻すまで待つ時間（SteamVR の 2 回押しの
 * 切り替えが終わるのを待つ。確定は最後に離してから回数の区切りの時間のあとなので、最後の押しからはもっと空く）。
 */
constexpr int64_t kRoomViewSettleMs = 1500;

/** aux の扱いが変わったときの、視界のお知らせ。 */
enum class AuxNotice {
    None,           ///< 出さない
    HandBack,       ///< カーソルの間なので aux を SteamVR に返した
    ShortcutsBack,  ///< 返していたのをショートカットに戻した
    Paused,         ///< 10 回押しでショートカットを止めた
    Resumed,        ///< 10 回押しでショートカットに戻した
};

/** コマンドラインの内容。 */
struct Options {
    enum class Mode { Run, Restore, ShowKeymap, TestAction, SendOsc, DumpHud, Help, Version };
    Mode mode = Mode::Run;
    std::string configPath;
    std::string testAction;  ///< --test-action の種類の名前
    std::string oscTarget;   ///< --send-osc の送り先（auto:9000 / <IPv4>:<ポート>）
    std::string oscAddress;  ///< --send-osc の OSC のアドレス
    std::string dumpDir;     ///< --dump-hud-png の書き出し先
    bool shotKeepBadge = false;  ///< --shot-keep-badge: 確かめ用。--test-action screenshot でミュート中の表示を隠さずに撮る
    bool noVr = false;       ///< --no-vr: SteamVR につながない（確かめ用）
};

/**
 * 止める知らせを受けたら、止める印をつける。
 * @param signal 受けたシグナル
 */
void onStopSignal(int signal) {
    gStopSignal = signal;
}

/** 止める知らせのハンドラーを入れ、SIGPIPE は無視する（room view の送信で相手が閉じていても落ちない）。 */
void installSignalHandlers() {
    struct sigaction action {};
    action.sa_handler = onStopSignal;
    sigemptyset(&action.sa_mask);
    for (const int s : {SIGTERM, SIGINT, SIGHUP, SIGUSR2}) sigaction(s, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

/**
 * 単調増加の時計で今の時刻を ms で返す。
 * @return ms
 */
int64_t nowMs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

/**
 * 単調増加の時計で今の時刻を µs で返す（タップの判定の角加速度に使う。ms では 4 ms おきの差が粗すぎる）。
 * @return µs
 */
int64_t nowUs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

/** 使い方を表示する。 */
void printUsage() {
    std::printf(
        "使い方: frame-aux-shortcuts [オプション]\n"
        "  （なし）             常駐する。aux ボタンを置き換えて、押し方ごとのアクションを動かす\n"
        "  --restore            キー対応表を元に戻す（656 → 353。押されたままの KEY_SELECT は離す）だけをして終わる\n"
        "  --show-keymap        キー対応表を読んで表示するだけで終わる（書き換えない）\n"
        "  --test-action TYPE   アクションを 1 回だけ実行して終わる（キー対応表は触らない）\n"
        "                       TYPE: mic_mute_toggle / brightness_cycle / room_view_toggle / screenshot /\n"
        "                             perf_overlay_toggle / dashboard_open / recenter / original_aux /\n"
        "                             media_play_pause / media_next / media_previous / eye_recenter / eye_fit /\n"
        "                             eye_relearn / command / none\n"
        "                       （command は設定の割り当てのうち最初のもののコマンドを使う）\n"
        "                       （recenter はヘッドセットをかぶっていなければ何もせずに失敗する）\n"
        "                       （eye_recenter / eye_fit / eye_relearn は frameeyeosc-panel --action に頼む。\n"
        "                         eye_fit はフィットの途中なら止める。eye_relearn は目のカメラが約 30 秒で覚え直す）\n"
        "  --send-osc TARGET ADDRESS  OSC の ADDRESS に 1 を送り、0.15 秒後に 0 を送って終わる（ボタンを押して離す）。\n"
        "                       TARGET: auto:9000（Steam Link でつないでいる PC）か <IPv4>:<ポート>。\n"
        "                       例: --send-osc auto:9000 /input/Voice（VRChat のミュートの切り替え）\n"
        "  --dump-hud-png DIR   OpenVR なしで、視界の表示（お知らせ・ミュート中の表示）を日英で PNG に書き出して終わる\n"
        "  --no-vr              確かめ用: SteamVR につながない（視界の表示も出さない）\n"
        "  --shot-keep-badge    確かめ用: --test-action screenshot で、ミュート中の表示を隠さずに撮る（写るかを比べる）\n"
        "  --config PATH        設定ファイル（既定 ~/.config/frame-aux-shortcuts/config.json）\n"
        "  --version            バージョンを表示して終わる\n");
}

/**
 * コマンドラインを読む。
 * @param argc 引数の数
 * @param argv 引数
 * @param options 書き込み先
 * @return 正しく読めたら true
 */
bool parseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasNext = i + 1 < argc;
        if (arg == "--restore") {
            options.mode = Options::Mode::Restore;
        } else if (arg == "--show-keymap") {
            options.mode = Options::Mode::ShowKeymap;
        } else if (arg == "--test-action" && hasNext) {
            options.mode = Options::Mode::TestAction;
            options.testAction = argv[++i];
        } else if (arg == kSendOscFlag && i + 2 < argc) {
            options.mode = Options::Mode::SendOsc;
            options.oscTarget = argv[++i];
            options.oscAddress = argv[++i];
        } else if (arg == "--dump-hud-png" && hasNext) {
            options.mode = Options::Mode::DumpHud;
            options.dumpDir = argv[++i];
        } else if (arg == "--shot-keep-badge") {
            options.shotKeepBadge = true;
        } else if (arg == "--no-vr") {
            options.noVr = true;
        } else if (arg == "--config" && hasNext) {
            options.configPath = argv[++i];
        } else if (arg == "--version") {
            options.mode = Options::Mode::Version;
        } else if (arg == "--help" || arg == "-h") {
            options.mode = Options::Mode::Help;
        } else {
            std::fprintf(stderr, "知らない引数です: %s\n", arg.c_str());
            return false;
        }
    }
    if (options.configPath.empty()) options.configPath = defaultConfigPath();
    return true;
}

/**
 * 常駐のロックを取る。取れたら自分の PID を書いて、ファイルを開いたままにする（終われば OS がロックを外す）。
 * 2 つ同時に動くと、片方が終わるときに対応表を戻してしまうので、1 つだけにする。
 * @param lockFd 取れたときのファイル（開いたままにする）の書き込み先
 * @param holderPid 取れなかったときの、常駐側の PID の書き込み先（読めなければ 0）
 * @return ロックを取れた（またはロックを使えないので、そのまま起動してよい）なら true
 */
bool acquireInstanceLock(int& lockFd, pid_t& holderPid) {
    lockFd = -1;
    holderPid = 0;
    std::string reason;
    const int fd = openLockFile(kDaemonName, reason);
    if (fd < 0) {
        std::fprintf(stderr, "[起動] ロックを取れません（%s）。二重起動の確認をせずに起動します\n", reason.c_str());
        return true;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
        const std::string pid = std::to_string(::getpid()) + "\n";
        if (::ftruncate(fd, 0) != 0 || ::pwrite(fd, pid.data(), pid.size(), 0) < 0) {
            std::fprintf(stderr, "[起動] ロックファイルに PID を書けませんでした\n");
        }
        lockFd = fd;
        return true;
    }
    char buffer[32] = {};
    if (::pread(fd, buffer, sizeof(buffer) - 1, 0) > 0) holderPid = static_cast<pid_t>(std::atol(buffer));
    ::close(fd);
    return false;
}

/**
 * --show-keymap: 対応表を読んで表示する（書き換えない）。
 * @return 終了コード
 */
int runShowKeymap() {
    const std::string device = findGpioKeysDevice();
    if (device.empty()) {
        std::fprintf(stderr, "gpio-keys が見つかりません\n");
        return 1;
    }
    const int fd = ::open(device.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        std::fprintf(stderr, "%s を開けません: %s\n", device.c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("%s %s\n", device.c_str(), formatKeymap(readKeymap(fd)).c_str());
    ::close(fd);
    return 0;
}

/**
 * --restore: 対応表を元に戻す（656 → 353）だけをする。
 * @return 終了コード
 */
int runRestore() {
    int lockFd = -1;
    pid_t holderPid = 0;
    if (!acquireInstanceLock(lockFd, holderPid)) {
        std::fprintf(stderr, "[戻す] 常駐しているもの（PID %d）がいます。戻すと、そちらは押し方を読めなくなります\n",
                     static_cast<int>(holderPid));
    }
    if (lockFd >= 0) ::close(lockFd);  // 確かめただけなので、すぐ離す
    const std::string device = findGpioKeysDevice();
    if (device.empty()) {
        std::fprintf(stderr, "[戻す] gpio-keys が見つかりません\n");
        return 1;
    }
    const int fd = ::open(device.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        std::fprintf(stderr, "[戻す] %s を開けません: %s\n", device.c_str(), std::strerror(errno));
        return 1;
    }
    const std::string before = formatKeymap(readKeymap(fd));
    const int restored = swapKeycode(fd, kAuxStandInCode, kAuxOriginalCode);
    const int restoreErr = errno;
    const std::string after = formatKeymap(readKeymap(fd));
    // 本体が aux の元の動きの長押しの途中で止まっていたら、KEY_SELECT が押されたまま残っていることがあるので離す
    const int released = restored < 0 ? 0 : releaseStuckOriginal(fd);
    ::close(fd);
    if (restored < 0) {
        std::fprintf(stderr, "[戻す] %s の対応表を書き換えられません: %s\n", device.c_str(), std::strerror(restoreErr));
        return 1;
    }
    std::printf("%s %s → %s（%d 項目を戻しました）%s\n", device.c_str(), before.c_str(), after.c_str(), restored,
                released > 0    ? "。押されたままの KEY_SELECT を離しました"
                : released < 0 ? "。KEY_SELECT が押されたままかを確かめられませんでした"
                               : "");
    return 0;
}

/**
 * Config から音の設定を取り出す。
 * @param config 設定
 * @return 音の設定
 */
SoundSettings soundSettingsOf(const Config& config) {
    SoundSettings sound;
    sound.enabled = config.soundEnabled;
    sound.success = config.successSound;
    sound.failure = config.failureSound;
    return sound;
}

/**
 * --test-action: アクションを 1 回だけ実行する（キー対応表は触らない）。
 * @param options コマンドライン
 * @return 成功なら 0、失敗なら 1、種類が分からなければ 2
 */
int runTestAction(const Options& options) {
    ActionType type = ActionType::None;
    if (!parseActionType(options.testAction, type)) {
        std::fprintf(stderr, "知らないアクションの種類です: %s\n", options.testAction.c_str());
        return kExitCodeUsage;
    }
    ConfigWatcher watcher(options.configPath);
    const Config config = watcher.loadInitial();
    Action action;
    action.type = type;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (config.slot(slot).type == type) {
            action = config.slot(slot);
            break;
        }
    }
    if (action.type == ActionType::Command && action.commandId.empty()) {
        std::fprintf(stderr, "[試し] command を割り当てた押し方がありません\n");
        return 1;
    }

    VrClient vr;
    if (actionNeedsVr(type)) {
        std::string message;
        if (vr.connect(message) != VrClient::ConnectResult::Ok) {
            std::fprintf(stderr, "[VR] 接続できません: %s\n", message.c_str());
        }
    }
    // スクリーンショット: 常駐と同じく、ミュート中の表示を出していれば隠して待ってから頼み、終わったら出し直す。
    // --test-action は別のプロセスなので、ミュート中ならこのプロセスでも表示を出して（常駐と同じ見え方にして）から試す
    FontSet fonts;
    std::unique_ptr<HudRenderer> renderer;
    HudOverlay overlay(".test." + std::to_string(::getpid()));
    bool badge = false;
    if (type == ActionType::Screenshot && vr.connected() && config.muteBadge) {
        const CommandResult volume = runCommand({"wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@"});
        bool muted = false;
        if (volume.ok() && parseWpctlMuted(volume.out, muted) && muted) {
            fonts.load(kFontRegular, kFontBold);
            renderer = std::make_unique<HudRenderer>(fonts);
            badge = overlay.setBadge(&renderer->renderBadge(config.language));
            std::fprintf(stderr, "[試し] ミュート中なので、ミュート中の表示を%s\n",
                         !badge ? "出せませんでした" : (options.shotKeepBadge ? "出しました（隠さずに撮ります）" : "出しました（撮る前に隠します）"));
            ::usleep(1000 * 1000);  // 表示が出るのを待つ
            if (badge && !options.shotKeepBadge) {
                overlay.setBadge(nullptr);
                ::usleep(kBadgeHideWaitMs * 1000);
            }
        }
    }
    PreparedAction prepared = prepareAction(action, config, vr);
    ActionOutcome outcome;
    if (prepared.screenshot) {
        // 結果は SteamVR のイベント（VREvent_ScreenshotTaken / Failed）で来る。5 秒まで待つ
        const int64_t deadline = nowMs() + static_cast<int64_t>(kScreenshotTimeoutSec * 1000);
        bool ok = false;
        bool arrived = false;
        while (!arrived && nowMs() < deadline && !gStopSignal) {
            vr.pollEvents();
            arrived = vr.screenshotResult(prepared.shot.handle, ok);
            if (!arrived) ::usleep(50 * 1000);
        }
        outcome = arrived ? finishScreenshot(vr, prepared.shot, ok, config.screenshotToSteam)
                          : screenshotTimedOut(prepared.shot);
    } else {
        outcome = prepared.done ? prepared.outcome : prepared.deferred();
    }
    if (badge) {
        overlay.setBadge(&renderer->renderBadge(config.language));  // 出し直す（すぐ終わるので見えるのは一瞬）
        overlay.releaseOverlays();
    }
    std::fprintf(stderr, "[試し] %s: %s %s\n", actionTypeName(type), outcome.ok ? "成功" : "失敗", outcome.detail.c_str());
    if (type != ActionType::None) playFeedbackSound(soundSettingsOf(config), outcome.ok);
    vr.shutdown();
    overlay.releaseVulkan();
    return outcome.ok ? 0 : 1;
}

/**
 * --send-osc: OSC を 1 回だけ送る（設定パネルで登録したプリセットと同じ動き。キー対応表は触らない）。
 * 出力には送り先の IP を出さない（FRAME_AUX_DEBUG=1 のときだけ出す）。
 * @param options コマンドライン
 * @return 送れたら 0、送れなければ 1、書き方が違えば 2
 */
int runSendOsc(const Options& options) {
    SendOscCommand command;
    if (!parseSendOscCommand({kSendOscProgram, kSendOscFlag, options.oscTarget, options.oscAddress}, command)) {
        std::fprintf(stderr, "送り先（auto:9000 / <IPv4>:<ポート>）かアドレス（/ で始まる）の書き方が違います\n");
        return kExitCodeUsage;
    }
    const SendOscResult result = sendOscPress(command);
    if (!result.ok) {
        std::fprintf(stderr, "[OSC] %s を送れません: %s\n", command.address.c_str(), result.error.c_str());
        return 1;
    }
    std::fprintf(stderr, "[OSC] %s に 1 → 0 を送りました%s\n", command.address.c_str(),
                 commandDebugEnabled() ? (" ［" + result.host + ":" + std::to_string(command.port) + "］").c_str() : "");
    return 0;
}

/**
 * --dump-hud-png: 視界の表示を日英・主な種類で PNG に書き出す（OpenVR なし）。
 * @param options コマンドライン
 * @return 終了コード
 */
int runDumpHud(const Options& options) {
    FontSet fonts;
    fonts.load(kFontRegular, kFontBold);
    HudRenderer renderer(fonts);
    struct Sample {
        const char* name;
        int count;  ///< 0 なら長押し
        ActionType action;
        bool ok;
        const char* value;
        const char* reason;
        bool tap = false;  ///< ヘッドセットのタップ（count に回数）
        const char* track = "";  ///< 音楽の操作の曲名
    };
    const Sample samples[] = {
        {"mic-muted", 1, ActionType::MicMuteToggle, true, "muted", ""},
        {"mic-on", 1, ActionType::MicMuteToggle, true, "unmuted", ""},
        {"brightness", 2, ActionType::BrightnessCycle, true, "60", ""},
        {"passthrough-on", 3, ActionType::RoomViewToggle, true, "on", ""},
        {"passthrough-failed", 3, ActionType::RoomViewToggle, false, "on", "room_view_api"},
        {"screenshot", 4, ActionType::Screenshot, true, "/tmp/x.png", ""},
        {"screenshot-failed", 4, ActionType::Screenshot, false, "", "failed"},
        {"perf-shown", 5, ActionType::PerfOverlayToggle, true, "shown", ""},
        {"perf-missing", 5, ActionType::PerfOverlayToggle, false, "", "app_missing"},
        {"dashboard-failed", 0, ActionType::DashboardOpen, false, "", "no_steamvr"},
        {"original-aux-failed", 1, ActionType::OriginalAux, false, "", "failed"},
        {"vrchat-mute", 2, ActionType::Command, true, "osc:/input/Voice", ""},
        {"vrchat-mute-nopc", 2, ActionType::Command, false, "osc:/input/Voice", "no_pc"},
        {"tap2-passthrough-on", 2, ActionType::RoomViewToggle, true, "on", "", true},
        {"tap3-screenshot", 3, ActionType::Screenshot, true, "/tmp/x.png", "", true},
        {"media-paused", 1, ActionType::MediaPlayPause, true, "paused", "", false, "アトラクトライト / *Luna - Covered by しほ"},
        {"media-playing", 1, ActionType::MediaPlayPause, true, "playing", "", false, "Never Gonna Give You Up"},
        {"media-next", 2, ActionType::MediaNext, true, "next", "", false,
         "【歌ってみた】とても長い曲名のときに視界のお知らせの幅を超えたら末尾を省略できるかを確かめるための曲名 / 歌い手の名前 - Official Music Video"},
        {"media-next-notitle", 2, ActionType::MediaNext, true, "next", "", false, ""},
        {"media-previous-tap", 2, ActionType::MediaPrevious, true, "previous", "", true, "Bohemian Rhapsody (Remastered 2011)"},
        {"media-noplayer", 1, ActionType::MediaPlayPause, false, "", "no_player", false, ""},
        {"media-unsupported", 0, ActionType::MediaNext, false, "", "media_unsupported", false, ""},
        {"recenter", 0, ActionType::Recenter, true, "recentered", ""},
        {"recenter-tap", 2, ActionType::Recenter, true, "recentered", "", true},
        {"recenter-notworn", 0, ActionType::Recenter, false, "", "not_worn"},
        {"recenter-nottracking", 1, ActionType::Recenter, false, "", "not_tracking"},
        {"eye-fit-stopped", 0, ActionType::EyeFit, true, "stopped", ""},
        {"eye-fit-stop-failed", 0, ActionType::EyeFit, false, "stopped", "eye_no_answer"},
        {"eye-fit-panel-stopped", 0, ActionType::EyeFit, false, "", "eye_panel_stopped"},
        {"eye-fit-not-running", 0, ActionType::EyeFit, false, "", "eye_not_running"},
        {"eye-fit-not-worn", 0, ActionType::EyeFit, false, "", "not_worn"},
        {"eye-fit-recentering", 0, ActionType::EyeFit, false, "", "eye_recenter_busy"},
        {"eye-recenter-recentering", 1, ActionType::EyeRecenter, false, "", "eye_recenter_busy"},
        {"eye-fit-missing", 0, ActionType::EyeFit, false, "", "eye_missing"},
        {"eye-recenter-not-fitted", 1, ActionType::EyeRecenter, false, "", "eye_not_fitted"},
        {"eye-recenter-busy", 1, ActionType::EyeRecenter, false, "", "eye_busy"},
        {"eye-recenter-outdated", 1, ActionType::EyeRecenter, false, "", "eye_outdated"},
        {"eye-recenter-tap", 2, ActionType::EyeRecenter, false, "", "eye_no_answer", true},
        {"eye-fit-locked", 0, ActionType::EyeFit, false, "", "eye_locked"},
        {"eye-relearn", 2, ActionType::EyeRelearn, true, "relearning", "", true},
        {"eye-relearn-no-cameras", 2, ActionType::EyeRelearn, false, "", "eye_no_cameras", true},
        {"eye-relearn-calibrating", 3, ActionType::EyeRelearn, false, "", "eye_cameras_calibrating"},
        {"eye-relearn-no-video", 3, ActionType::EyeRelearn, false, "", "eye_cameras_no_video"},
    };
    int written = 0;
    for (const Language lang : {Language::Ja, Language::En}) {
        const std::string suffix = lang == Language::Ja ? "ja" : "en";
        for (const Sample& sample : samples) {
            PressRecord press;
            press.kind = sample.tap           ? PressRecord::Kind::Tap
                         : sample.count == 0 ? PressRecord::Kind::Long
                                             : PressRecord::Kind::Count;
            press.count = sample.count;
            press.action = sample.action;
            press.ok = sample.ok;
            press.value = sample.value;
            press.reason = sample.reason;
            press.track = sample.track;
            HudToast toast;
            if (!makeHudToast(press, lang, toast)) continue;
            renderer.renderToast(toast);
            const std::string path = options.dumpDir + "/hud-" + suffix + "-" + sample.name + ".png";
            if (!renderer.writeToastPng(path)) {
                std::fprintf(stderr, "PNG を書き出せませんでした: %s\n", path.c_str());
                return 1;
            }
            ++written;
        }
        // 10 回押しで止めた・戻した（コントローラーが無いので、戻してもまだ従来の aux）
        const struct {
            const char* name;
            bool paused;
            bool handedBack;
        } pauses[] = {{"paused", true, false}, {"resumed", false, false}, {"resumed-hand-back", false, true}};
        for (const auto& pause : pauses) {
            renderer.renderToast(makePauseToast(pause.paused, pause.handedBack, lang));
            const std::string path = options.dumpDir + "/hud-" + suffix + "-" + pause.name + ".png";
            if (!renderer.writeToastPng(path)) {
                std::fprintf(stderr, "PNG を書き出せませんでした: %s\n", path.c_str());
                return 1;
            }
            ++written;
        }
        for (const bool handedBack : {true, false}) {
            renderer.renderToast(makeHandBackToast(handedBack, lang));
            const std::string path = options.dumpDir + "/hud-" + suffix + (handedBack ? "-hand-back" : "-shortcuts-back") + ".png";
            if (!renderer.writeToastPng(path)) {
                std::fprintf(stderr, "PNG を書き出せませんでした: %s\n", path.c_str());
                return 1;
            }
            ++written;
        }
        renderer.renderBadge(lang);
        const std::string badgePath = options.dumpDir + "/hud-" + suffix + "-mute-badge.png";
        if (!renderer.writeBadgePng(badgePath)) {
            std::fprintf(stderr, "PNG を書き出せませんでした: %s\n", badgePath.c_str());
            return 1;
        }
        ++written;
    }
    std::printf("視界の表示を %d 枚書き出しました: %s\n", written, options.dumpDir.c_str());
    return 0;
}

/**
 * 設定の時間を判定に渡す形にする。
 * @param config 設定
 * @return 判定の時間と回数
 */
PressDetector::Params detectorParams(const Config& config) {
    PressDetector::Params params;
    params.longPressMs = config.longPressMs;
    params.multiPressGapMs = config.multiPressGapMs;
    params.maxCount = kMaxPressCount;
    params.toggleCount = kPauseToggleCount;
    return params;
}

/**
 * 常駐の中身（押し方の判定・アクション・視界の表示・状態ファイル）。
 */
class Daemon {
public:
    /**
     * @param config 最初の設定
     * @param wakeFd 作業用スレッド・ミュートの見張りが書くパイプ
     */
    Daemon(const Config& config, int wakeFd) : config_(config), detector_(detectorParams(config)), hud_(fonts_) {
        fonts_.load(kFontRegular, kFontBold);
        tap_.setFireDoubleImmediately(config_.tap[1].type == ActionType::None);
        status_.version = FRAME_AUX_SHORTCUTS_VERSION;
        status_.pid = static_cast<int>(::getpid());
        worker_.start(wakeFd);
        mic_.start(wakeFd);
    }

    /** 片付ける（作業用スレッド・見張りを止め、視界の表示を消して SteamVR から離れる）。 */
    void shutdown() {
        worker_.stop();
        mic_.stop();
        overlay_.releaseOverlays();
        vr_.shutdown();
        overlay_.releaseVulkan();
        status_.active = false;
        status_.vrConnected = false;
        writeStatus(true);
    }

    /** @return 押し方の判定 */
    PressDetector& detector() { return detector_; }
    /** @return ヘッドセットのタップの判定 */
    TapDetector& tapDetector() { return tap_; }
    /** @return 今の設定 */
    Config& config() { return config_; }
    /** @return SteamVR とのつながり */
    VrClient& vr() { return vr_; }

    /**
     * aux を置き換えているか（ショートカットが効くか）を状態に入れる。
     * @param active 置き換えていれば true
     */
    void setActive(bool active) {
        status_.active = active;
        if (!active) detector_.reset();
        updateBadge();
        writeStatus();
    }

    /**
     * aux の扱いが変わったときに呼ぶ（置き換えているか・カーソルの間なので返しているか・止めているので返しているか）。
     * 返している間も、ミュート中の表示は出したままにする。押し方を数えるキーコードもここで変わる（auxPressCode()）。
     * @param mode 扱い
     * @param paused 10 回押しで止めている（状態ファイル用。ショートカットを使わない間も覚えている）
     * @param notice 視界のお知らせ（止めた・戻したときは音も鳴らす）
     */
    void setAuxState(AuxMode mode, bool paused, AuxNotice notice) {
        const bool modeChanged = mode != mode_;
        mode_ = mode;
        status_.handedBack = mode == AuxMode::HandedBack;
        status_.paused = paused;
        if (modeChanged) detector_.reset();  // 数えるキーコードが変わるので、途中の回数を捨てる
        setActive(mode == AuxMode::Shortcuts);
        if (notice == AuxNotice::None) return;
        if (notice == AuxNotice::Paused || notice == AuxNotice::Resumed) playFeedbackSound(soundSettingsOf(config_), true);
        if (!config_.hudEnabled || !vr_.connected()) return;
        const HudToast toast = notice == AuxNotice::HandBack        ? makeHandBackToast(true, config_.language)
                               : notice == AuxNotice::ShortcutsBack ? makeHandBackToast(false, config_.language)
                                                                    : makePauseToast(notice == AuxNotice::Paused,
                                                                                     mode == AuxMode::HandedBack,
                                                                                     config_.language);
        overlay_.showToast(hud_.renderToast(toast), static_cast<double>(nowMs()) / 1000.0);
    }

    /** @return 押し方を数える gpio-keys のキーコード（数えないなら 0） */
    unsigned pressCode() const { return auxPressCode(mode_); }

    /**
     * 数えているキーコードの押し・離しを判定に渡し、確定した押し方を使う。
     * SteamVR に返している間の一連の最初の押しでは、パススルーの状態を覚える（10 回押しで止める・戻すとき、
     * 元の動きの 2 回押しで変わったパススルーを、あとで戻すため）。
     * @param down 押したら true、離したら false
     * @param at その時刻（ms、単調増加）
     */
    void onAuxKey(bool down, int64_t at) {
        if (down) {
            roomViewRestoreAt_ = -1;  // 新しく押したら、前の 10 回押しのあとの戻しはやめる（押した人の操作を優先する）
            if (detector_.isFirstPress(at)) roomViewBefore_ = mode_ == AuxMode::Shortcuts ? -1 : readRoomView();
        }
        handlePress(detector_.onKey(down, at));
    }

    /**
     * 10 回押しで止める・戻すが確定したかを返して、忘れる（メインループが止める・戻すを切り替える）。
     * @return 確定していれば true
     */
    bool takePauseToggle() {
        const bool requested = pauseToggleRequested_;
        pauseToggleRequested_ = false;
        return requested;
    }

    /**
     * 元の動きのまま 10 回押したあと、パススルーが押す前と違っていれば戻す（待つ時間が過ぎていれば）。
     * 送るのは作業用スレッド（結果はログと状態ファイルだけ。音・お知らせは出さない）。
     * @param now 今の時刻（ms、単調増加）
     */
    void tickRoomViewRestore(int64_t now) {
        if (roomViewRestoreAt_ < 0 || now < roomViewRestoreAt_) return;
        roomViewRestoreAt_ = -1;
        const int current = readRoomView();
        if (current < 0 || current == roomViewRestoreTo_) {
            std::fprintf(stderr, "[パススルー] 10 回押しのあと: %s\n",
                         current < 0 ? "今の状態を読めないので、そのままにします" : "押す前と同じなので、そのままにします");
            return;
        }
        const bool target = roomViewRestoreTo_ == 1;
        std::fprintf(stderr, "[パススルー] 10 回押しで切り替わったので、押す前の%sに戻します\n", target ? "オン" : "オフ");
        PressRecord record;  // kind が None: 押し方の結果ではない（collectFinished() で音・お知らせを出さない）
        record.action = ActionType::RoomViewToggle;
        worker_.post("10 回押しのあとのパススルーの戻し", record, [target]() {
            std::string error;
            ActionOutcome result;
            result.ok = sendRoomViewEnabled(target, error);
            result.value = target ? "on" : "off";
            result.detail = result.ok ? "送りました" : "送れません: " + error;
            return result;
        });
    }

    /** @return 次に tickRoomViewRestore() を呼ぶ時刻（ms、単調増加。予定がなければ -1） */
    int64_t nextRoomViewRestoreMs() const { return roomViewRestoreAt_; }

    /**
     * カーソルの判定を最初から（カーソルでない状態）にする。SteamVR につないだときに呼ぶ。
     * @param now 今の時刻（ms、単調増加）
     */
    void resetPointer(int64_t now) {
        pointer_.reset(now);
        lastRawPointer_ = false;
    }

    /**
     * カーソルの判定に使う値を SteamVR から読み、落ち着いた状態を返す。
     * @param now 今の時刻（ms、単調増加）
     * @return カーソルで操作している（落ち着いた状態）なら true。つながっていなければ false
     */
    bool samplePointer(int64_t now) {
        PointerSample sample;
        if (!vr_.readPointer(sample)) return false;
        const bool raw = isHeadPointer(sample);
        if (raw != lastRawPointer_) {
            std::fprintf(stderr, "[カーソル] %s（コントローラー %d 本・ダッシュボード%s・ポインターの機器 %d）\n",
                         raw ? "ヘッドセットのカーソルになりました" : "コントローラーで操作する状態になりました",
                         sample.controllers, sample.dashboardVisible ? "を表示中" : "は閉じている",
                         sample.dashboardPointer == kNoTrackedDevice ? -1 : static_cast<int>(sample.dashboardPointer));
            lastRawPointer_ = raw;
        }
        return pointer_.update(raw, now);
    }

    /**
     * 設定パネルが動いているかを知らせる（動いている間はミュートを細かく読む）。
     * @param running 動いていれば true
     */
    void setPanelRunning(bool running) { panelRunning_ = running; }

    /** 設定が変わったときに呼ぶ（判定の時間・ミュート中の表示の言語やオン・オフ・長押しの割り当て）。 */
    void onConfigChanged() {
        // 長押しの割り当てが aux の元の動きでなくなったら、押したままをやめる
        const AuxHoldEnd end = hold_.onConfig(config_.longPress.type);
        if (end != AuxHoldEnd::None) endHold(end);
        detector_.setParams(detectorParams(config_));
        // 3 回タップに何も割り当てていなければ、2 回目のタップでその場で 2 回タップにする（3 回目を待たない）
        tap_.setFireDoubleImmediately(config_.tap[1].type == ActionType::None);
        badgeLanguage_ = -1;  // 言語が変わっていれば描き直す
        updateBadge();
    }

    /**
     * 確定した押し方に割り当てたアクションを動かす。
     * @param result 確定した押し方
     */
    void handlePress(const PressResult& result) {
        if (!result.decided()) return;
        const PressUse use = pressUseFor(mode_, result);
        if (use == PressUse::TogglePause) {
            std::fprintf(stderr, "[押し方] %d 回押し: aux のショートカットを%s\n", result.count,
                         mode_ == AuxMode::Paused ? "戻します" : "止めます");
            pauseToggleRequested_ = true;
            // 元の動きのまま押した（SteamVR にも届いた）なら、2 回押しで変わったパススルーをあとで戻す
            if (roomViewBefore_ >= 0) {
                roomViewRestoreTo_ = roomViewBefore_;
                roomViewRestoreAt_ = nowMs() + kRoomViewSettleMs;
            }
            roomViewBefore_ = -1;
            return;
        }
        if (use == PressUse::Ignore) {
            // SteamVR に返している間の押し方（押しは SteamVR が受け取っている）。止めている間は長押しの押したままも始めない
            std::fprintf(stderr, "[押し方] %s（SteamVR に返している間なので、ショートカットにしません）\n",
                         result.kind == PressResult::Kind::LongPress ? "長押し"
                                                                     : (std::to_string(result.count) + " 回押し").c_str());
            return;
        }
        PressRecord record;
        record.at = static_cast<long long>(std::time(nullptr));
        record.count = result.count;
        if (result.kind == PressResult::Kind::TooMany) {
            std::fprintf(stderr, "[押し方] %d 回押し: 1〜%d 回押しでも %d 回押しでもないので何もしません\n", result.count,
                         kMaxPressCount, kPauseToggleCount);
            record.kind = PressRecord::Kind::TooMany;
            status_.lastPress = record;
            writeStatus();
            return;
        }
        const bool longPress = result.kind == PressResult::Kind::LongPress;
        record.kind = longPress ? PressRecord::Kind::Long : PressRecord::Kind::Count;
        const Action& action = longPress ? config_.longPress : config_.press[result.count - 1];
        const std::string name = longPress ? std::string("長押し") : std::to_string(result.count) + " 回押し";
        if (startsAuxHold(result, config_.longPress.type) && startHold(name, record)) return;
        runAssigned("押し方", name, action, record);
    }

    /** @return aux の元の動きの長押しで、KEY_SELECT を押したままにしている間なら true */
    bool holding() const { return hold_.holding(); }

    /**
     * 押したままの間に gpio-keys から読んだキーのイベントを伝える（本物の aux を離したらやめる）。
     * @param code キーコード
     * @param value 0 なら離す、1 なら押す、2 ならオートリピート
     */
    void onHoldKey(unsigned code, int value) {
        const AuxHoldEnd end = hold_.onKey(code, value);
        if (end != AuxHoldEnd::None) endHold(end);
    }

    /**
     * 押したままの上限の時間と、SteamVR のつながりを確かめる。
     * @param now 今の時刻（ms、単調増加）
     */
    void tickHold(int64_t now) {
        const AuxHoldEnd end = hold_.onTick(now, vr_.connected());
        if (end != AuxHoldEnd::None) endHold(end);
    }

    /** @return 次に tickHold() を呼ぶ時刻（ms、単調増加。押したままでなければ -1） */
    int64_t nextHoldDeadlineMs() const { return hold_.nextDeadlineMs(); }

    /**
     * 押したままをやめる（KEY_SELECT を離して 656 に置き直す）。押したままでなければ何もしない。
     * 置き直せなかったときは keymap_guard::takeRemapLost() で、メインループが置き換えをやり直す。
     * @param why やめる理由
     */
    void endHold(AuxHoldEnd why) {
        if (!hold_.holding() && !keymap_guard::holding()) return;
        hold_.clear();
        std::string message;
        const bool ok = keymap_guard::endHold(why == AuxHoldEnd::Released, message);
        std::fprintf(stderr, "[長押し] aux の押したままをやめます（%s）: %s%s\n", auxHoldEndText(why), message.c_str(),
                     ok ? "" : "（失敗）");
    }

    /**
     * 確定したヘッドセットのタップに割り当てたアクションを動かす。
     * @param result 判定の結果（2 回・3 回でなければ、ログに出すだけ）
     */
    void handleTap(const TapResult& result) {
        if (result.taps == 0) return;
        if (mode_ == AuxMode::Paused) {
            // 止めた直後（姿勢を読むのをやめるまでの 0.5 秒ほど）に確定したタップ。止めている間はタップも使わない
            std::fprintf(stderr, "[タップ] %d 回（ショートカットを止めているので何もしません）\n", result.taps);
            return;
        }
        if (!result.fired()) {
            std::fprintf(stderr, "[タップ] %d 回（2 回・3 回でないので何もしません）\n", result.taps);
            return;
        }
        roomViewRestoreAt_ = -1;  // タップで何かしたら、10 回押しのあとのパススルーの戻しはやめる
        PressRecord record;
        record.at = static_cast<long long>(std::time(nullptr));
        record.kind = PressRecord::Kind::Tap;
        record.count = result.taps;
        runAssigned("タップ", std::to_string(result.taps) + " 回タップ", config_.tap[result.taps - 2], record);
    }

    /** 作業用スレッドで終わったアクションの結果を受け取る。 */
    void collectFinished() {
        // スクリーンショット: 撮れた・失敗のイベントが来たもの、時間切れのもの
        const int64_t now = nowMs();
        bool shotFinished = false;
        for (auto it = pendingShots_.begin(); it != pendingShots_.end();) {
            bool ok = false;
            ActionOutcome outcome;
            if (vr_.screenshotResult(it->shot.handle, ok)) {
                outcome = finishScreenshot(vr_, it->shot, ok, config_.screenshotToSteam);
            } else if (now >= it->deadline) {
                outcome = screenshotTimedOut(it->shot);
            } else {
                ++it;
                continue;
            }
            const std::string label = it->label;
            const PressRecord record = it->record;
            it = pendingShots_.erase(it);
            shotFinished = true;
            finish(label, record, outcome);
        }
        // 撮れた・失敗・時間切れのどれでも、ミュート中ならすぐ出し直す
        if (shotFinished) updateBadge();
        for (const FinishedAction& done : worker_.takeFinished()) {
            if (done.record.kind == PressRecord::Kind::None) {
                // 10 回押しのあとのパススルーの戻し（押し方の結果ではないので、ログと状態ファイルだけ）
                std::fprintf(stderr, "[パススルー] %s: %s\n", done.label.c_str(), done.outcome.detail.c_str());
                if (done.outcome.ok) {
                    status_.roomView = done.outcome.value == "on" ? 1 : 0;
                    vr_.rememberRoomView(done.outcome.value == "on");
                    writeStatus();
                }
                continue;
            }
            finish(done.label, done.record, done.outcome);
        }
    }

    /**
     * ミュートの見張りの値を取り込み、読む間隔を決める。
     */
    void pollMic() {
        const unsigned generation = mic_.generation();
        if (generation != micGeneration_) {
            micGeneration_ = generation;
            const int muted = mic_.muted();
            if (muted != status_.micMuted) {
                if (muted >= 0 && status_.micMuted >= 0) {
                    std::fprintf(stderr, "[マイク] %s\n", muted ? "ミュートになりました" : "ミュートが解除されました");
                }
                status_.micMuted = muted;
                updateBadge();
                writeStatus();
            }
        }
        const bool needFast = (config_.muteBadge && mode_ != AuxMode::Original) || panelRunning_;
        mic_.setIntervalMs(needFast ? kMicFastMs : kMicSlowMs);
    }

    /** 明るさ・パススルーを SteamVR から読む。 */
    void sampleVr() {
        int brightness = -1;
        if (vr_.connected()) {
            float gain = 0.0f;
            std::string error;
            if (vr_.getFloat("steamvr", "analogGain", gain, error)) {
                brightness = static_cast<int>(std::lround(brightnessGainToPercent(gain)));
            }
        }
        const int roomView = readRoomView();
        if (brightness != status_.brightnessPercent || roomView != status_.roomView ||
            vr_.connected() != status_.vrConnected) {
            status_.brightnessPercent = brightness;
            status_.roomView = roomView;
            status_.vrConnected = vr_.connected();
            updateBadge();
            writeStatus();
        }
    }

    /** frame-perf-overlay の状態を読む。 */
    void sampleApps() {
        const pid_t pid = runningPid(kPerfOverlayName);
        const AppState state = pid > 0 ? AppState::Running
                                       : (isInstalled(kPerfOverlayName) ? AppState::Stopped : AppState::Missing);
        const int visible = state == AppState::Missing ? -1 : readPerfOverlayVisible();
        if (state != status_.perfOverlay || visible != status_.perfVisible) {
            status_.perfOverlay = state;
            status_.perfVisible = visible;
            writeStatus();
        }
    }

    /**
     * 視界の表示の時間を進める。
     * @param nowSec 今の時刻（秒）
     */
    void tickHud(double nowSec) { overlay_.tick(nowSec); }

    /** @return スクリーンショットの結果を待っているか（待っている間は SteamVR のイベントを細かく読む） */
    bool waitingForScreenshot() const { return !pendingShots_.empty(); }

    /** @return 次に視界の表示を進める時刻（ms、単調増加。予定がなければ -1） */
    int64_t nextHudTickMs() const {
        const double at = overlay_.nextTickAt();
        return std::isfinite(at) ? static_cast<int64_t>(at * 1000.0) : -1;
    }

    /**
     * 状態ファイルを書く（変わったときだけ）。
     * @param force 変わっていなくても書く
     */
    void writeStatus(bool force = false) {
        Status copy = status_;
        copy.updatedAt = 0;
        const std::string body = statusToJson(copy);
        if (!force && body == lastStatusBody_) return;
        lastStatusBody_ = body;
        copy.updatedAt = static_cast<long long>(std::time(nullptr));
        std::string error;
        if (!writeFileAtomically(statusFilePath(), statusToJson(copy), error) && error != lastStatusError_) {
            std::fprintf(stderr, "[状態] 書けません: %s\n", error.c_str());
            lastStatusError_ = error;
        }
    }

private:
    /**
     * パススルー（room view）の今の状態を SteamVR から読む。アプリ（ゲーム）が動いていればイベントで覚えた状態、
     * そうでなければ設定 camera/enableConstructRoomView（パススルーの切り替えのアクションと同じ読み方）。
     * @return 1（オン）/ 0（オフ）/ -1（つながっていない・読めない）
     */
    int readRoomView() {
        if (!vr_.connected()) return -1;
        bool shown = false;
        if (vr_.sceneProcessId() != 0 && vr_.knownRoomView(shown)) return shown ? 1 : 0;
        std::string error;
        if (vr_.getBool("camera", "enableConstructRoomView", shown, error)) return shown ? 1 : 0;
        return -1;
    }

    /**
     * 長押しに割り当てた aux の元の動きを、離すまで押したままにし始める（結果は音・状態ファイルに出す）。
     * 本物の aux がもう離されていたら、今までどおり 1 回押す（クリック）ことにして false を返す。
     * @param name ログ用の押し方の名前（"長押し"）
     * @param record 押し方（種類・時刻を入れたもの）
     * @return 押したままにし始めた・始められなかった（結果を出した）なら true。1 回押しにするなら false
     */
    bool startHold(const std::string& name, PressRecord record) {
        record.action = ActionType::OriginalAux;
        const std::string label = name + " → " + actionTypeName(ActionType::OriginalAux);
        bool notPressed = false;
        std::string message;
        const bool started = keymap_guard::beginHold(notPressed, message);
        if (notPressed) {
            std::fprintf(stderr, "[押し方] %s: %s。1 回押しにします\n", label.c_str(), message.c_str());
            return false;
        }
        std::fprintf(stderr, "[押し方] %s（離すまで押したまま）\n", label.c_str());
        if (started) hold_.start(nowMs(), vr_.connected());
        ActionOutcome outcome;
        outcome.ok = started;
        if (!started) outcome.reason = "failed";
        outcome.detail = "aux の元の動き（長押し）: " + message;
        finish(label, record, outcome);
        return true;
    }

    /**
     * 押し方・タップに割り当てたアクションを動かす（結果は音・視界の表示・状態ファイルに出す）。
     * @param tag ログの見出し（"押し方" / "タップ"）
     * @param name ログ用の押し方の名前（"2 回押し" など）
     * @param action 割り当て
     * @param record 押し方（種類・回数・時刻を入れたもの）
     */
    void runAssigned(const char* tag, const std::string& name, const Action& action, PressRecord record) {
        record.action = action.type;
        const std::string label = name + " → " + actionTypeName(action.type);
        if (action.type == ActionType::None) {
            std::fprintf(stderr, "[%s] %s（何もしません）\n", tag, label.c_str());
            status_.lastPress = record;
            writeStatus();
            return;
        }
        std::fprintf(stderr, "[%s] %s\n", tag, label.c_str());
        if (action.type == ActionType::Screenshot) {
            // お知らせとミュート中の表示を写さない: 隠して、コンポジターが隠した画面を出すまで待ってから頼む
            overlay_.hideToast();
            if (badgeShown_) {
                overlay_.setBadge(nullptr);
                badgeShown_ = false;
                ::usleep(kBadgeHideWaitMs * 1000);
            }
            takingScreenshot_ = true;
        }
        PreparedAction prepared = prepareAction(action, config_, vr_);
        takingScreenshot_ = false;
        if (prepared.screenshot) {
            // 結果（音・お知らせ・状態ファイル）は、撮れたイベントが来てから出す（お知らせが写り込まないように）
            pendingShots_.push_back(
                {label, record, prepared.shot, nowMs() + static_cast<int64_t>(kScreenshotTimeoutSec * 1000)});
            return;
        }
        if (!prepared.done) {
            worker_.post(label, record, std::move(prepared.deferred));
            return;
        }
        finish(label, record, prepared.outcome);
        updateBadge();  // 頼めずに終わったスクリーンショットのあと、ミュート中なら出し直す
    }

    /**
     * アクションの結果を反映する（ログ・音・視界の表示・状態ファイル）。
     * @param label ログ用の名前
     * @param record 押し方
     * @param outcome 結果
     */
    void finish(const std::string& label, PressRecord record, const ActionOutcome& outcome) {
        std::fprintf(stderr, "[アクション] %s: %s %s\n", label.c_str(), outcome.ok ? "成功" : "失敗",
                     outcome.detail.c_str());
        playFeedbackSound(soundSettingsOf(config_), outcome.ok);
        record.ok = outcome.ok;
        record.value = outcome.value;
        record.reason = outcome.reason;
        record.detail = outcome.detail;
        record.track = outcome.track;
        status_.lastPress = record;
        if (outcome.ok) {
            // 結果で分かった状態はすぐ反映する（見張りの次の読み取りを待たない）
            if (record.action == ActionType::MicMuteToggle && !outcome.value.empty()) {
                status_.micMuted = outcome.value == "muted" ? 1 : 0;
                updateBadge();
            } else if (record.action == ActionType::BrightnessCycle) {
                status_.brightnessPercent = std::atoi(outcome.value.c_str());
            } else if (record.action == ActionType::RoomViewToggle) {
                status_.roomView = outcome.value == "on" ? 1 : 0;
                vr_.rememberRoomView(outcome.value == "on");
            } else if (record.action == ActionType::PerfOverlayToggle && !outcome.value.empty()) {
                status_.perfVisible = outcome.value == "shown" ? 1 : 0;
            }
        }
        writeStatus();
        HudToast toast;
        if (config_.hudEnabled && vr_.connected() && makeHudToast(record, config_.language, toast)) {
            overlay_.showToast(hud_.renderToast(toast), static_cast<double>(nowMs()) / 1000.0);
        }
    }

    /** ミュート中の表示を、今の状態に合わせて出す・消す。 */
    void updateBadge() {
        // スクリーンショットを撮っている間（頼む前から結果が来るまで）は出さない
        const bool want = config_.muteBadge && mode_ != AuxMode::Original && status_.micMuted == 1 && vr_.connected() &&
                          pendingShots_.empty() && !takingScreenshot_;
        const int language = static_cast<int>(config_.language);
        if (want == badgeShown_ && (!want || language == badgeLanguage_)) return;
        if (want) {
            if (overlay_.setBadge(&hud_.renderBadge(config_.language))) {
                badgeShown_ = true;
                badgeLanguage_ = language;
            }
        } else {
            overlay_.setBadge(nullptr);
            badgeShown_ = false;
        }
    }

    Config config_;
    PressDetector detector_;
    AuxHoldTracker hold_;  ///< aux の元の動きの長押し（押したまま）の様子
    TapDetector tap_;  ///< ヘッドセットのタップの判定
    FontSet fonts_;
    HudRenderer hud_;
    HudOverlay overlay_;
    VrClient vr_;
    ActionWorker worker_;
    /** 結果を待っているスクリーンショット。 */
    struct PendingShot {
        std::string label;
        PressRecord record;
        PendingScreenshot shot;
        int64_t deadline;  ///< これを過ぎたら失敗（ms、単調増加）
    };
    std::vector<PendingShot> pendingShots_;
    MicMonitor mic_;
    HeadPointerTracker pointer_;  ///< カーソルの判定（落ち着かせたもの）
    Status status_;
    unsigned micGeneration_ = 0;
    bool panelRunning_ = false;
    AuxMode mode_ = AuxMode::Original;  ///< aux の扱い（押し方をどのキーコードで数えて、どう使うか）
    bool pauseToggleRequested_ = false;  ///< 10 回押しで止める・戻すが確定した（メインループが takePauseToggle() で受け取る）
    int roomViewBefore_ = -1;            ///< SteamVR に返している間の、一連の押し方の前のパススルー（1 / 0 / -1）
    int roomViewRestoreTo_ = -1;         ///< 10 回押しのあとに戻すパススルー（1 / 0）
    int64_t roomViewRestoreAt_ = -1;     ///< パススルーを戻すか確かめる時刻（ms、単調増加。予定がなければ -1）
    bool lastRawPointer_ = false;  ///< 前に読んだカーソルの判定（ログ用）
    bool takingScreenshot_ = false;  ///< スクリーンショットを頼んでいる最中（ミュート中の表示を出さない）
    bool badgeShown_ = false;
    int badgeLanguage_ = -1;
    std::string lastStatusBody_;
    std::string lastStatusError_;
};

/**
 * evdev から読めるだけ読んで、aux の押し・離しを判定に渡す（置き換えている間は 656、SteamVR に返している間は 353。
 * Daemon::pressCode()）。
 * @param fd gpio-keys
 * @param monotonicEvents イベントの時刻が CLOCK_MONOTONIC なら true（違えば読んだ時刻を使う）
 * @param daemon 常駐の中身
 * @return デバイスがまだ使えるなら true
 */
bool readKeyEvents(int fd, bool monotonicEvents, Daemon& daemon) {
    static bool dropping = false;  // SYN_DROPPED の後、次の SYN_REPORT までは捨てる
    input_event events[64];
    while (true) {
        const ssize_t n = ::read(fd, events, sizeof(events));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            std::fprintf(stderr, "[入力] 読めません: %s\n", std::strerror(errno));
            return false;
        }
        if (n == 0) return false;
        const size_t count = static_cast<size_t>(n) / sizeof(input_event);
        for (size_t i = 0; i < count; ++i) {
            const input_event& event = events[i];
            if (event.type == EV_SYN) {
                if (event.code == SYN_DROPPED) {
                    std::fprintf(stderr, "[入力] イベントを取りこぼしたので、途中の押し方を捨てます\n");
                    daemon.detector().reset();
                    dropping = true;
                } else if (event.code == SYN_REPORT) {
                    dropping = false;
                }
                continue;
            }
            // aux の元の動きの長押しで押したままの間は、本物の aux の離しが KEY_SELECT（353）で来る。取りこぼしの後でも見る
            if (event.type == EV_KEY && daemon.holding()) daemon.onHoldKey(event.code, event.value);
            const unsigned pressCode = daemon.pressCode();
            if (dropping || event.type != EV_KEY || pressCode == 0 || event.code != pressCode) continue;
            if (event.value != 0 && event.value != 1) continue;  // 2 はオートリピート
            const int64_t at = monotonicEvents ? static_cast<int64_t>(event.input_event_sec) * 1000 +
                                                     static_cast<int64_t>(event.input_event_usec) / 1000
                                               : nowMs();
            daemon.onAuxKey(event.value == 1, at);
        }
    }
}

/**
 * 常駐する。aux を置き換え、押し方を判定してアクションを動かし、終わるときに必ず元に戻す。
 * @param options コマンドライン
 * @return 終了コード
 */
int runDaemon(const Options& options) {
    int lockFd = -1;
    pid_t holderPid = 0;
    if (!acquireInstanceLock(lockFd, holderPid)) {
        std::fprintf(stderr, "[起動] すでに常駐しています（PID %d）。終わります\n", static_cast<int>(holderPid));
        return kExitCodeNoRestart;
    }

    ConfigWatcher watcher(options.configPath);
    const Config initialConfig = watcher.loadInitial();

    // 止める知らせは、待っている間（ppoll）にだけ受ける。作業用スレッドもこのマスクを引き継ぐので、
    // 知らせは必ずメインスレッドに届く
    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    for (const int s : {SIGTERM, SIGINT, SIGHUP, SIGUSR2}) sigaddset(&stopSignals, s);
    sigset_t waitMask;
    sigprocmask(SIG_BLOCK, &stopSignals, &waitMask);
    for (const int s : {SIGTERM, SIGINT, SIGHUP, SIGUSR2}) sigdelset(&waitMask, s);

    const std::string device = findGpioKeysDevice();
    if (device.empty()) {
        std::fprintf(stderr, "[起動] gpio-keys が見つかりません\n");
        ::close(lockFd);
        return kExitCodeNoRestart;
    }
    std::string message;
    const int fd = keymap_guard::attach(device, message);
    if (fd < 0) {
        std::fprintf(stderr, "[起動] %s\n", message.c_str());
        ::close(lockFd);
        return kExitCodeNoRestart;
    }
    std::fprintf(stderr, "[対応表] %s\n", message.c_str());

    // 自分の読み取り口（このプロセスの fd）だけ、イベントの時刻を単調増加の時計にする（デバイスには影響しない）
    int clockId = CLOCK_MONOTONIC;
    const bool monotonicEvents = ::ioctl(fd, EVIOCSCLOCKID, &clockId) == 0;

    // 作業用スレッド・ミュートの見張りがメインスレッドを起こすためのパイプ
    int wakePipe[2] = {-1, -1};
    if (::pipe2(wakePipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        std::fprintf(stderr, "[起動] pipe を作れません: %s\n", std::strerror(errno));
        ::close(lockFd);
        return 1;
    }

    Daemon daemon(initialConfig, wakePipe[1]);
    // 置き換えるのは、run_in_background か、設定パネルが動いているとき。
    // ただし 10 回押しで止めている間と、original_aux_on_head_pointer でカーソルで操作している間は置き換えない（SteamVR に返す）
    bool active = false;       // aux を置き換えている
    bool handedBack = false;   // カーソルの間なので SteamVR に返している
    bool headPointer = false;  // カーソルで操作している（落ち着いた状態）
    bool paused = false;       // 10 回押しで止めている（本体が終わるまで覚える。設定ファイルには書かない）
    AuxMode current = AuxMode::Original;  // 今の扱い
    bool panelRunning = runningPid(kPanelName) > 0;
    daemon.setPanelRunning(panelRunning);
    /**
     * 置き換える・戻すを、設定・パネルの有無・止めているか・カーソルの状態に合わせる。
     * @param pauseToggled 10 回押しで止める・戻すを切り替えたところなら true（扱いが同じでも、お知らせと音を出す）
     * @return 失敗したら false
     */
    const auto applyActive = [&](bool pauseToggled = false) {
        const AuxMode mode = decideAuxMode(daemon.config().runInBackground || panelRunning,
                                           daemon.config().originalAuxOnHeadPointer, headPointer, paused);
        const bool want = mode == AuxMode::Shortcuts;
        const bool wantHandedBack = mode == AuxMode::HandedBack;
        if (want == active && mode == current && !pauseToggled) return true;
        if (want != active) {
            // 長押しの押したままを先にやめる（戻すときは restore() も離すが、様子をそろえる）
            daemon.endHold(AuxHoldEnd::ModeChanged);
            std::string result;
            const bool ok = want ? keymap_guard::activate(result) : keymap_guard::deactivate(result);
            std::fprintf(stderr, "[対応表] %s: %s\n",
                         want                       ? "aux を置き換えます"
                         : mode == AuxMode::Paused ? "aux を元の動きに戻します（10 回押しでショートカットを止めた）"
                         : wantHandedBack           ? "aux を元の動きに戻します（ヘッドセットのカーソルで操作している間）"
                                                    : "aux を元の動きに戻します（パネルを閉じたら戻す設定）",
                         result.c_str());
            if (!ok) return false;
        }
        // お知らせは、10 回押しで止めた・戻したときと、カーソルのために返したとき・返していたのをショートカットに戻したとき。
        // カーソルの方は、対応表を実際に変えたときに限る（返している間にパネルを閉じて元の動きのままになったとき・
        // その状態でパネルを開き直して返している状態に戻ったときは、aux の動きが変わらないので出さない。
        // 止めている間は want が false なので、止めた・戻したときにカーソルの方のお知らせは重ならない）
        AuxNotice notice = AuxNotice::None;
        if (pauseToggled) {
            notice = paused ? AuxNotice::Paused : AuxNotice::Resumed;
        } else if (want != active && wantHandedBack != handedBack && (wantHandedBack || want)) {
            notice = wantHandedBack ? AuxNotice::HandBack : AuxNotice::ShortcutsBack;
        }
        active = want;
        handedBack = wantHandedBack;
        current = mode;
        daemon.setAuxState(mode, paused, notice);
        return true;
    };
    /**
     * 10 回押しの確定を受け取って、止める・戻すを切り替える（押し方を数えたあとに呼ぶ）。
     * @return 失敗したら false
     */
    const auto applyPauseToggle = [&]() {
        if (!daemon.takePauseToggle()) return true;
        if (current == AuxMode::Original) {
            // 数えている間にパネルが閉じて、ショートカットを使わなくなった
            std::fprintf(stderr, "[押し方] ショートカットを使っていないので、止める・戻すは切り替えません\n");
            return true;
        }
        paused = !paused;
        return applyActive(true);
    };
    if (!daemon.config().runInBackground && !panelRunning) {
        // 前回の置き換えが残っていれば戻してから待つ
        std::string result;
        keymap_guard::deactivate(result);
        std::fprintf(stderr, "[対応表] 設定パネルが動くまで aux は元の動きのままにします: %s\n", result.c_str());
        daemon.setActive(false);
    }
    int exitCode = 0;
    if (!applyActive()) {
        daemon.shutdown();
        keymap_guard::restore();
        ::close(lockFd);
        return kExitCodeNoRestart;
    }

    std::string lastVrMessage;
    int64_t nextVrTry = 0;
    int64_t nextVrPoll = 0;
    int64_t nextConfigCheck = nowMs() + kConfigCheckMs;
    int64_t nextPanelCheck = nowMs() + kPanelCheckMs;
    int64_t nextSample = 0;
    int64_t nextApps = 0;
    int64_t nextPointer = 0;
    // タップ: 割り当てがあり、ショートカットを使っていて、ヘッドセットをかぶっている間だけ姿勢を読む（kTapSampleMs おき）
    bool tapPolling = false;
    int64_t nextTapSample = 0;
    /** 姿勢を読むか（タップの判定をするか）を、割り当て・aux の扱い・かぶっているかに合わせる。 */
    const auto updateTapPolling = [&]() {
        // 割り当てが無ければ OpenVR にも聞かない（タップを使わない人には何も増えない）
        const char* reason = !daemon.config().tapsAssigned() ? "タップに割り当てが無い"
                             : !(active || handedBack)       ? "ショートカットを使っていない"
                             : !daemon.vr().hmdInUse()        ? "ヘッドセットをかぶっていない"
                                                              : nullptr;
        const bool want = reason == nullptr;
        if (want == tapPolling) return;
        tapPolling = want;
        daemon.tapDetector().reset();
        nextTapSample = nowMs();
        if (want) {
            std::fprintf(stderr, "[タップ] ヘッドセットの姿勢を読み始めます（%lld ms おき）\n", static_cast<long long>(kTapSampleMs));
        } else {
            std::fprintf(stderr, "[タップ] ヘッドセットの姿勢を読むのをやめます（%s）\n", reason);
        }
    };
    std::fprintf(stderr, "[起動] aux ボタンを待ちます（長押し %d ms・回数の区切り %d ms）\n", daemon.config().longPressMs,
                 daemon.config().multiPressGapMs);

    while (!gStopSignal) {
        int64_t now = nowMs();
        VrClient& vr = daemon.vr();
        // SteamVR: つながっていなければ数秒おきに試す（SteamVR を起動はしない）
        if (!options.noVr && !vr.connected() && now >= nextVrTry) {
            const VrClient::ConnectResult result = vr.connect(message);
            if (result == VrClient::ConnectResult::Ok) {
                std::fprintf(stderr, "[VR] SteamVR につながりました\n");
                lastVrMessage.clear();
                nextSample = now;
                daemon.resetPointer(now);
                nextPointer = now;
            } else if (message != lastVrMessage) {
                std::fprintf(stderr, "[VR] %s（3 秒おきに再試行。SteamVR を使うアクションは失敗の音になります）\n",
                             result == VrClient::ConnectResult::NotRunning ? "SteamVR が起動していないので待ちます"
                                                                           : ("接続に失敗: " + message).c_str());
                lastVrMessage = message;
            }
            nextVrTry = now + kVrRetryMs;
        }
        if (vr.connected() && now >= nextVrPoll) {
            vr.pollEvents();
            if (vr.quitRequested()) {
                daemon.endHold(AuxHoldEnd::VrLost);
                break;
            }
            nextVrPoll = now + (daemon.waitingForScreenshot() ? kVrShotPollMs : kVrPollMs);
        }
        if (now >= nextConfigCheck) {
            if (watcher.reloadIfChanged(daemon.config())) {
                daemon.onConfigChanged();
                if (!applyActive()) {
                    exitCode = 1;
                    break;
                }
            }
            nextConfigCheck = now + kConfigCheckMs;
        }
        if (now >= nextPanelCheck) {
            panelRunning = runningPid(kPanelName) > 0;
            daemon.setPanelRunning(panelRunning);
            if (!applyActive()) {
                exitCode = 1;
                break;
            }
            nextPanelCheck = now + kPanelCheckMs;
        }
        if (keymap_guard::takeRemapLost()) {
            // aux の元の動きのあと置き直せなかった。置き換えていないことにして、置き換えをやり直す
            std::fprintf(stderr, "[対応表] aux の元の動きのあと置き直せなかったので、置き換えをやり直します\n");
            active = false;
            if (!applyActive()) {
                exitCode = 1;
                break;
            }
        }
        if (vr.connected() && now >= nextPointer) {
            // カーソルの判定は、設定がオフでも読んでおく（オンにしたとき、すぐ今の状態で決められるように）
            const bool pointer = daemon.samplePointer(now);
            if (pointer != headPointer) {
                headPointer = pointer;
                std::fprintf(stderr, "[カーソル] %s\n", headPointer ? "ヘッドセットのカーソルで操作しています（落ち着いた）"
                                                                     : "コントローラーで操作しています（落ち着いた）");
                if (!applyActive()) {
                    exitCode = 1;
                    break;
                }
            }
            updateTapPolling();
            nextPointer = now + kPointerPollMs;
        }
        if (tapPolling && now >= nextTapSample) {
            // 読めない（追跡が外れた）ときは飛ばす。間が空いたことは判定の側で分かる。
            // 読むのに時間がかかったとき（ときどき 2 ms ほどかかる）は、いつの姿勢か分からず角加速度がずれるので使わない
            double w[3] = {0, 0, 0};
            const int64_t readStart = nowUs();
            const bool read = vr.readHmdAngularVelocity(w);
            const int64_t readEnd = nowUs();
            if (read && readEnd - readStart <= kTapMaxReadUs) {
                daemon.handleTap(daemon.tapDetector().onSample(readEnd, w[0], w[1], w[2]));
            }
            nextTapSample += kTapSampleMs;
            // 遅れたら、読み終えた今から数え直す（読む前の時刻で比べると、遅れたあとすぐもう一度読んでしまう）
            const int64_t afterRead = nowMs();
            if (nextTapSample <= afterRead) nextTapSample = afterRead + kTapSampleMs;
        }
        if (now >= nextSample) {
            daemon.sampleVr();
            nextSample = now + kSampleMs;
        }
        if (now >= nextApps) {
            daemon.sampleApps();
            nextApps = now + kAppsCheckMs;
        }
        // 作業用スレッド・ミュートの見張りからの知らせ
        char drain[64];
        while (::read(wakePipe[0], drain, sizeof(drain)) > 0) {
        }
        daemon.collectFinished();
        daemon.pollMic();
        daemon.handlePress(daemon.detector().onTick(now));
        if (!applyPauseToggle()) {
            exitCode = 1;
            break;
        }
        daemon.tickRoomViewRestore(now);
        daemon.tickHold(now);
        daemon.tickHud(static_cast<double>(now) / 1000.0);

        // 次に起きる時刻まで、入力・知らせ・止める知らせを待つ
        now = nowMs();
        int64_t wakeAt = std::min({nextConfigCheck, nextPanelCheck, nextSample, nextApps});
        if (!options.noVr) wakeAt = std::min(wakeAt, vr.connected() ? std::min(nextVrPoll, nextPointer) : nextVrTry);
        const int64_t deadline = daemon.detector().nextDeadlineMs();
        if (deadline >= 0) wakeAt = std::min(wakeAt, deadline);
        const int64_t holdAt = daemon.nextHoldDeadlineMs();
        if (holdAt >= 0) wakeAt = std::min(wakeAt, holdAt);
        const int64_t restoreAt = daemon.nextRoomViewRestoreMs();
        if (restoreAt >= 0) wakeAt = std::min(wakeAt, restoreAt);
        const int64_t hudAt = daemon.nextHudTickMs();
        if (hudAt >= 0) wakeAt = std::min(wakeAt, hudAt);
        if (tapPolling) wakeAt = std::min(wakeAt, nextTapSample);
        const int64_t waitMs = std::max<int64_t>(0, wakeAt - now);
        struct timespec timeout {};
        timeout.tv_sec = static_cast<time_t>(waitMs / 1000);
        timeout.tv_nsec = static_cast<long>((waitMs % 1000) * 1000000);
        pollfd pfds[2] = {{fd, POLLIN, 0}, {wakePipe[0], POLLIN, 0}};
        const int ready = ::ppoll(pfds, 2, &timeout, &waitMask);
        if (ready < 0) {
            if (errno == EINTR) continue;
            std::fprintf(stderr, "[入力] ppoll: %s\n", std::strerror(errno));
            exitCode = 1;
            break;
        }
        if (ready > 0 && pfds[0].revents != 0) {
            if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 || !readKeyEvents(fd, monotonicEvents, daemon)) {
                std::fprintf(stderr, "[入力] gpio-keys が使えなくなりました\n");
                exitCode = 1;
                break;
            }
            // 遅れて届いた押しで 10 回押しが確定していれば、すぐ切り替える（ふつうは次の周の締め切りで確定する）
            if (!applyPauseToggle()) {
                exitCode = 1;
                break;
            }
        }
    }
    if (gStopSignal) {
        std::fprintf(stderr, "[終了] シグナル %d（%s）を受けました%s\n", static_cast<int>(gStopSignal),
                     strsignal(gStopSignal), gStopSignal == SIGUSR2 ? "（設定パネルの「終了」）" : "");
    }

    // 何より先に、長押しの押したままをやめて対応表を戻す（後の片付けで止まっても、aux が効かないままにならないように）
    daemon.endHold(AuxHoldEnd::Shutdown);
    const int restored = keymap_guard::restore();
    std::fprintf(stderr, "[対応表] %d 項目を戻しました: %s\n", restored, formatKeymap(readKeymap(fd)).c_str());
    daemon.shutdown();
    std::fprintf(stderr, "[終了] 終わりました\n");
    // fd は閉じない（atexit の戻しでも使う。プロセスの終わりで OS が閉じる）
    if (lockFd >= 0) ::close(lockFd);
    // 設定パネルの「終了」はユーザーが止めたので、systemd（Restart=always）に起動し直させない
    if (gStopSignal == SIGUSR2) return kExitCodeNoRestart;
    return exitCode;
}

}  // namespace

/**
 * エントリーポイント。
 * @param argc 引数の数
 * @param argv 引数
 * @return 終了コード
 */
int main(int argc, char** argv) {
    // journald でも行ごとにすぐ出るようにする
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    installSignalHandlers();
    keymap_guard::installCrashHandlers();

    Options options;
    if (!parseOptions(argc, argv, options)) {
        printUsage();
        return kExitCodeUsage;
    }
    switch (options.mode) {
        case Options::Mode::Help: printUsage(); return 0;
        case Options::Mode::Version: std::printf("frame-aux-shortcuts %s\n", FRAME_AUX_SHORTCUTS_VERSION); return 0;
        case Options::Mode::Restore: return runRestore();
        case Options::Mode::ShowKeymap: return runShowKeymap();
        case Options::Mode::TestAction: return runTestAction(options);
        case Options::Mode::SendOsc: return runSendOsc(options);
        case Options::Mode::DumpHud: return runDumpHud(options);
        case Options::Mode::Run: break;
    }
    return runDaemon(options);
}
