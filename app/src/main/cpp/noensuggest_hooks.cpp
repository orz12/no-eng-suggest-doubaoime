#include "noensuggest_hooks.h"

#include <android/log.h>
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "shadowhook.h"

#define LOG_TAG "DoubaoNoEnSuggest"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char *kFileLogPath = "/sdcard/Download/DoubaoNoEnSuggest.log";
constexpr int kBehaviorNormal = 1;
/** 长按气泡滑选。收起前不得改回 1，也不得提前 CommitString。 */
constexpr int kBehaviorLongPress = 5;
/** 上滑符号。与长按一样由原手势状态机收尾。 */
constexpr int kBehaviorSwipe = 6;
/** ButtonEnglishChar 上 commit 字符串成员默认偏移；安装时会从 OnButtonUp 扫描覆盖。 */
constexpr size_t kCommitStrOffsetFallback = 0x630;
/** 仅用于扫描失败时记录；实际写入必须从 GetKeyboardBehavior 指令解出。 */
constexpr size_t kBehaviorOffsetKnown141 = 0x4b0;

std::atomic<bool> g_ready{false};
std::atomic<bool> g_installing{false};
std::atomic<bool> g_logging_enabled{false};
/** startInputView 之后才允许 FinishPreedit discard，避免 InitWindow NPE。 */
std::atomic<bool> g_input_ready{false};
std::atomic<int> g_assoc_bypass{0};
std::atomic<int> g_block_commit{0};
thread_local int64_t g_lower_direct_at_ms = 0;
/** Impl::Input 直提后转调原函数时的重入深度。 */
thread_local int g_impl_input_depth = 0;
/** 原函数回声提交同一个字母时丢掉，避免和直提重复上屏。 */
thread_local int g_suppress_engine_letter = 0;
/**
 * Impl::Input 会异步调用 UpdateEnglishDirectInput。回调还在队列里时
 * InputModel::Clear 会把 function<void()> 释放掉，随后 operator() 跳到坏地址。
 */
std::atomic<int> g_english_direct_pending{0};
std::atomic<int64_t> g_english_direct_pending_at{0};
std::atomic<int> g_last_direct_ascii{0};
std::atomic<int64_t> g_last_direct_ascii_at_ms{0};
/** unique-mode 源头拦截后的异常 preedit 次数，仅用于日志诊断。 */
std::atomic<int> g_native_leak_rescue_count{0};
/** 仅我们主动 CommitString（直上屏/长按/剪贴板）时放行；其它英文 alnum 提交一律拦。 */
std::atomic<int> g_allow_direct_commit{0};
/**
 * 诊断闩锁：仅打日志，不参与逻辑判断（0.4.2 用它拦联想会误伤中文）。
 */
std::atomic<bool> g_diag_last_board_was_english{false};
size_t g_commit_str_off = kCommitStrOffsetFallback;
size_t g_behavior_off = 0;
int g_hook_total_count = 0;
int g_hook_ok_count = 0;
int g_hook_fail_count = 0;
int g_hook_skip_count = 0;
char g_hook_fail_names[384] = {0};
char g_hook_skip_names[384] = {0};
char g_hook_status_map[4096] = {0};

static void append_hook_named_list(char *buf, size_t cap, const char *name) {
    if (name == nullptr || name[0] == '\0' || cap == 0) {
        return;
    }
    size_t used = strnlen(buf, cap);
    size_t nlen = strnlen(name, 120);
    if (used + nlen + 2 >= cap) {
        return;
    }
    if (used > 0) {
        buf[used++] = ',';
        buf[used] = '\0';
    }
    memcpy(buf + used, name, nlen);
    buf[used + nlen] = '\0';
}

static void append_hook_status(const char *name, const char *status) {
    if (name == nullptr || status == nullptr) {
        return;
    }
    size_t used = strnlen(g_hook_status_map, sizeof(g_hook_status_map));
    size_t nlen = strnlen(name, 120);
    size_t slen = strnlen(status, 16);
    // name=status;
    if (used + nlen + slen + 3 >= sizeof(g_hook_status_map)) {
        return;
    }
    memcpy(g_hook_status_map + used, name, nlen);
    used += nlen;
    g_hook_status_map[used++] = '=';
    memcpy(g_hook_status_map + used, status, slen);
    used += slen;
    g_hook_status_map[used++] = ';';
    g_hook_status_map[used] = '\0';
}


static void append_hook_fail_name(const char *name) {
    append_hook_named_list(g_hook_fail_names, sizeof(g_hook_fail_names), name);
}

pthread_mutex_t g_file_mu = PTHREAD_MUTEX_INITIALIZER;

using FnInputModelGetInstance = void *(*)();
using FnInputModelGetInputMode = int (*)(void *);
using FnInputModelMarkSkip = void (*)(void *);
/** 1.5.8：Clear(bool, bool, MainEngineOperation*)。空操作指针有独立分支，可以传 nullptr。 */
using FnInputModelClear = void (*)(void *, int, int, void *);
using FnWindowBoardGetInstance = void *(*)();
using FnGetKeyboardBehavior = int (*)(void *);
using FnBoardControllerGetInstance = void *(*)();
using FnBoardCommitString = void (*)(void *, const void *);
/** 1.5.8 末尾追加 function<void(MainEngineOperation*, function<void()>)> const&。 */
using FnBoardCommitAppendSymbol = void (*)(void *, const void *, int, const void *);
using FnBoardCommitSymbol = void (*)(void *, const void *, int, const void *);
using FnBoardFinishPreedit = void (*)(void *, int, int);
using FnBoardUpdatePreedit = void (*)(void *, const void *);
using FnHideTipBubble = void (*)(void *);
using FnReleaseInputPermit = void (*)(void *, const void *);
using FnOnButtonUp = void (*)(void *, uint64_t);
/** 1.5.8：CommitInput(tagPOINT, function<void(MainEngineOperation*, function<void()>)> const&)。 */
using FnCommitInput = void (*)(void *, uint64_t, const void *);
using FnClicked = void (*)(void *);
using FnVoidSelf = void (*)(void *);
/** 1.5.8：Associate(bool, string const&, bool, MainEngineOperation*, MainEngineOperation*, function<void()>). */
using FnAssociateOuter = void (*)(void *, int, const void *, int, void *, void *, const void *);
/** 1.5.8：OnAssociate(bool, bool, bool, MainEngineOperation*, MainEngineOperation*, function<void()>). */
using FnOnAssociate = void (*)(void *, int, int, int, void *, void *, const void *);
using FnBoardAssociate = void (*)(void *);
/**
 * 1.5.9：CommitToJava 返回 24 字节非平凡结构体 keyboard::CommitOutcome
 *（+0x00 status, +0x08 shared_ptr<string>::ptr, +0x10 ctrl_block），
 * AAPCS64 / Itanium C++ ABI 通过 x8（sret）传递返回缓冲区地址。
 * 若声明为 void，代理函数会破坏 x8，导致调用方栈上 CommitOutcome 未初始化而崩溃。
 */
struct CommitOutcomeAbi {
    uint64_t status;
    uint64_t ptr;
    uint64_t ctrl;
    ~CommitOutcomeAbi();
};
CommitOutcomeAbi::~CommitOutcomeAbi() {}

using FnDoCommit = CommitOutcomeAbi (*)(void *, const void *, int, const void *, const void *,
                                        const void *, int64_t);
using FnCommitClipboardCand = void (*)(void *, const void *);
using FnInputBoxGetInstance = void *(*)();
using FnInputBoxSetPassword = void (*)(void *, int);
using FnInputBoxIsPassword = int (*)(void *);
using FnGetBoardType = int (*)(void *);
/**
 * 1.5.8：SetInputMode(InputMode, bool, bool, MainEngineOperation*,
 * function<CommitOutcome(long)> const&, MainEngineOperation*, function<void()>, function<void()>).
 * 非平凡 function / shared_ptr 按 AAPCS64 以指针传递。
 */
using FnSetInputMode3 = void (*)(void *, int, int, int, void *, const void *, void *, const void *,
                                 const void *);
/** 1.5.8：SetBoardType(InputMode, bool, MainEngineOperation*, function<void()>). */
using FnSetBoardTypeMode = void (*)(void *, int, int, void *, const void *);
using FnSetKeepComposition = void (*)(void *, int);
/** 1.5.8：UpdateCandidateDisplay(bool, bool, bool, MainEngineOperation*, function<void()>, shared_ptr). */
using FnCandUpdateDisplay = void (*)(void *, int, int, int, void *, const void *, const void *);
/** 1.5.8：UpdateCandidate(bool, bool, MainEngineOperation*, function<void()>, shared_ptr). */
using FnCandUpdateCandidate = void (*)(void *, int, int, void *, const void *, const void *);
using FnCandOnAssociated = void (*)(void *, int, int, int);
/**
 * 1.5.8：UpdateComposition/UpdateComp(bool, bool, MainEngineOperation*, bool,
 * MainEngineOperation*, function<void()>, shared_ptr).
 */
using FnCandUpdateComposition =
        void (*)(void *, int, int, void *, int, void *, const void *, const void *);
/** BoardController::PushCommitKeycode 在 1.5.8 签名未变。 */
using FnInputCommitKeycode = void (*)(void *, int, const void *, int, uint64_t, const void *);
/** 1.5.8：CommitKeycode 末尾追加两个 function const&。 */
using FnCommitKeycodeEx = void (*)(void *, int, const void *, int, uint64_t, const void *,
                                   const void *, const void *);
/** 1.5.8：PushCommitKeycode 在原 bool 后追加三个 function const&，后两个在栈上。 */
using FnInputPushCommitKeycode = void (*)(void *, int, const void *, int, uint64_t, const void *,
                                          int, const void *, const void *, const void *);
/**
 * 1.5.9：callback 的第二个参数从 function 换成 EngineExecutor::MainCall，仍是一个 function 对象。
 * 后面仍是 MainEngineOperation*、结果回调、bool 和三个 shared_ptr。少转发栈上的参数，中文按键会吃到垃圾。
 */
using FnImplInput = void (*)(void *, int, const void *, int, uint64_t, const void *, const void *,
                             void *, const void *, int, const void *, const void *, const void *);
/** 1.5.9：CommitStringAsync 末尾是两个引擎指针、function<void(bool)> 和两个 bool。 */
using FnImplCommitString = void (*)(void *, const void *, int, int, const void *, const void *,
                                    const void *, int, void *, void *, const void *, int, int);
/**
 * 1.5.11：AssociateSelectText 在 after 后再加一个 string const&。
 * 前 8 个参数在寄存器，栈上依次是这段字符串、MainEngineOperation*、function<void()>。
 */
using FnAssociateSelectText = void (*)(void *, const void *, const void *, const void *, int, int,
                                       const void *, const void *, const void *, void *,
                                       const void *);
/**
 * 1.5.11：Impl::AssociateSelectTextAsync 同样在 after 后追加 string const&。
 * 栈上依次是这段字符串、引擎指针、function<void()> 和 function<bool()>。
 */
using FnImplAssociateSelectText = void (*)(void *, const void *, const void *, const void *, int,
                                           int, const void *, const void *, const void *, void *,
                                           const void *, const void *);
/** 字符串在前的 AssociateAsync。栈上是两个引擎指针和 function<void(bool)>。 */
using FnImplAssociateAsync1 = void (*)(void *, const void *, int, int, const void *, int,
                                       const void *, int, void *, void *, const void *);
/** 1.5.9：整数在前的 AssociateAsync。引擎指针之后是 function<void(bool)>，末尾再多一个 bool。 */
using FnImplAssociateAsync2 = void (*)(void *, int, int, const void *, int, const void *, int,
                                       void *, void *, const void *, int);
using FnUpdateEnglishDirect = void (*)(void *, const void *, void *, const void *);
using FnEnglishDirectOnCommit = void (*)(void *, const void *, const void *);
/**
 * 1.5.8 按下和抬起都会进入这条链路。最后一个参数是 InputIdentity*，在 x7。
 * 按 int 转发会把指针截成 32 位，翻译和中文按下时在 [x7,#8] 崩溃。
 */
using FnRunCharKey = int (*)(void *, int, int, const void *, uint64_t, int, int, const void *);
/**
 * 上滑/长按气泡的提交入口。CharSymbol 按非平凡结构体间接传递，首成员是气泡文本。
 * 回调是 function<void()>，只负责把 behavior 清回 0 并收起气泡。
 */
using FnCommitCharSymbol = void (*)(void *, const void *, const void *);
/** 1.5.8：NotifyRefreshListener(int, MainEngineOperation*, function<void()>). */
using FnNotifyInt = void (*)(void *, int, void *, const void *);
/**
 * 1.5.9：快照末尾追加 AssociateShowEventInfo（按值，非平凡，实际传入指针）。
 * Itanium 由调用方析构。英文提前返回时不要在这里析构。
 */
using FnCandidateSnapshot = void (*)(void *, const void *, const void *, int, int, int, int, int,
                                     int, int, void *, const void *, const void *, int,
                                     const void *);
using FnJniDoUpClearAction = void (*)(void *, void *, int, unsigned char);
using FnTranslateGetInstance = void *(*)();
using FnTranslateGetActivation = bool (*)(void *);
using FnTranslateDelayRefresh = void (*)(void *);
using FnTranslateBoxGetInstance = void *(*)();
using FnTranslateBoxIsEnabled = bool (*)(void *);

FnInputModelGetInstance InputModel_GetInstance = nullptr;
FnInputModelGetInputMode InputModel_GetInputMode = nullptr;
FnInputModelGetInputMode InputModel_IsTyping = nullptr;
FnInputModelMarkSkip InputModel_MarkSkip = nullptr;
FnInputModelClear InputModel_Clear = nullptr;
FnWindowBoardGetInstance WindowBoardView_GetInstance = nullptr;
FnGetKeyboardBehavior WindowBoardView_GetKeyboardBehavior = nullptr;
FnGetBoardType WindowBoardView_GetBoardType = nullptr;
FnBoardControllerGetInstance BoardController_GetInstance = nullptr;
FnHideTipBubble ButtonChar_HideTipBubble = nullptr;
FnReleaseInputPermit MainEngine_ReleaseInputPermit = nullptr;
FnVoidSelf CandidateRefresh_Clear = nullptr;
FnVoidSelf CorrectionManager_ClearCorrections = nullptr;
FnInputModelGetInstance CandidateRefresh_GetInstance = nullptr;
FnInputModelGetInstance CorrectionManager_GetInstance = nullptr;
FnInputBoxGetInstance InputBoxScreenModel_GetInstance = nullptr;
FnInputBoxGetInstance InputBoxModelManager_GetCurrent = nullptr;
FnInputBoxSetPassword InputBoxScreenModel_SetPasswordBox = nullptr;
FnInputBoxIsPassword InputBoxScreenModel_IsPasswordBox = nullptr;

void *sym_EngChar_OnButtonUp = nullptr;
void *sym_BtnChar_OnButtonUp = nullptr;
void *sym_BtnChar_CommitInput = nullptr;
void *sym_Board_CommitKeycode = nullptr;
void *sym_Board_PushCommitKeycode = nullptr;
void *sym_InputModel_CommitKeycode = nullptr;
void *sym_InputModel_PushCommitKeycode = nullptr;
void *sym_Impl_Input = nullptr;
void *sym_Impl_CommitString = nullptr;
void *sym_OuterUpdateEnglishDirect = nullptr;
void *sym_UpdateEnglishDirect = nullptr;
void *sym_EnglishDirect_OnCommit = nullptr;
void *sym_RunCharKey = nullptr;
void *sym_CommitCharSymbol = nullptr;
void *sym_OnUpdateEnglishPreCommit = nullptr;
void *sym_PushCommit_OnButtonUp = nullptr;
void *sym_BtnChar_LongPress = nullptr;
void *sym_English26_Clicked = nullptr;
void *sym_English26_OnSelectionUpdated = nullptr;
void *sym_Jni_DoUpClearAction = nullptr;
void *sym_InputBoxScreen_UpClear = nullptr;
void *sym_InputBoxTranslate_UpClear = nullptr;
void *sym_Translate_DelayRefreshResponse = nullptr;
FnTranslateGetInstance TranslateModel_GetInstance = nullptr;
FnTranslateGetActivation TranslateModel_GetTranslateActivation = nullptr;
FnTranslateDelayRefresh orig_Translate_DelayRefreshResponse = nullptr;
FnTranslateBoxGetInstance InputBoxTranslate_GetInstance = nullptr;
FnTranslateBoxIsEnabled InputBoxTranslate_IsEnabled = nullptr;
/** DelayRefreshResponse 调用栈深度：翻译刷新期间禁止 Clear/吞 preedit。 */
thread_local int g_in_translate_refresh = 0;
void *sym_Backspace_OnButtonDown = nullptr;
void *sym_Backspace_ShowUpClear = nullptr;
void *sym_Backspace_OnButtonUp = nullptr;
void *sym_Space_OnButtonUp = nullptr;
void *sym_Cand_UpdateDisplay = nullptr;
void *sym_Cand_UpdateCandidate = nullptr;
void *sym_Cand_OnAssociated = nullptr;
void *sym_Cand_SwitchToIdle = nullptr;
void *sym_Cand_UpdateComposition = nullptr;
void *sym_CandidateRefresh_Notify = nullptr;
void *sym_CandidateRefresh_NotifyCommit = nullptr;
void *sym_CandidateContainer_Snapshot = nullptr;
void *sym_CandidateComposition_Update = nullptr;
void *sym_Callback_UpdatePreedit = nullptr;
void *sym_AssociateOuter = nullptr;
void *sym_ImplAssociate1 = nullptr;
void *sym_ImplAssociate2 = nullptr;
void *sym_AssociateSelectText = nullptr;
void *sym_ImplAssociateSelectText = nullptr;
void *sym_OnAssociate = nullptr;
void *sym_BoardAssociate = nullptr;
void *sym_Board_FinishPreedit = nullptr;
void *sym_Board_UpdatePreedit = nullptr;
void *sym_Board_CommitString = nullptr;
void *sym_Board_CommitAppendSymbol = nullptr;
void *sym_Board_CommitSymbol = nullptr;
void *sym_DoCommit = nullptr;
void *sym_CommitClipboardCand = nullptr;
void *sym_InputModel_SetInputMode = nullptr;
void *sym_WindowBoard_SetBoardTypeMode = nullptr;
void *sym_SwitchCnEn_OnButtonUp = nullptr;
void *sym_SwitchBoard_OnButtonUp = nullptr;
void *sym_SetKeepComposition = nullptr;

FnOnButtonUp orig_OnButtonUp = nullptr;
FnOnButtonUp orig_ButtonChar_OnButtonUp = nullptr;
FnCommitInput orig_ButtonChar_CommitInput = nullptr;
FnCommitKeycodeEx orig_Board_CommitKeycode = nullptr;
FnInputCommitKeycode orig_Board_PushCommitKeycode = nullptr;
FnCommitKeycodeEx orig_InputModel_CommitKeycode = nullptr;
FnInputPushCommitKeycode orig_InputModel_PushCommitKeycode = nullptr;
FnImplInput orig_Impl_Input = nullptr;
FnImplCommitString orig_Impl_CommitString = nullptr;
FnUpdateEnglishDirect orig_OuterUpdateEnglishDirect = nullptr;
FnUpdateEnglishDirect orig_UpdateEnglishDirect = nullptr;
FnEnglishDirectOnCommit orig_EnglishDirect_OnCommit = nullptr;
FnRunCharKey orig_RunCharKey = nullptr;
FnCommitCharSymbol orig_CommitCharSymbol = nullptr;
FnVoidSelf orig_OnUpdateEnglishPreCommit = nullptr;
FnOnButtonUp orig_PushCommit_OnButtonUp = nullptr;
FnOnButtonUp orig_ButtonChar_LongPress = nullptr;
FnOnButtonUp orig_SwitchCnEn_OnButtonUp = nullptr;
FnJniDoUpClearAction orig_Jni_DoUpClearAction = nullptr;
FnVoidSelf orig_InputBoxScreen_UpClear = nullptr;
FnVoidSelf orig_InputBoxTranslate_UpClear = nullptr;
FnOnButtonUp orig_Backspace_OnButtonDown = nullptr;
FnVoidSelf orig_Backspace_ShowUpClear = nullptr;
FnOnButtonUp orig_Backspace_OnButtonUp = nullptr;
FnOnButtonUp orig_Space_OnButtonUp = nullptr;
FnClicked orig_English26_Clicked = nullptr;
FnVoidSelf orig_English26_OnSelectionUpdated = nullptr;
FnCandUpdateDisplay orig_Cand_UpdateDisplay = nullptr;
FnCandUpdateCandidate orig_Cand_UpdateCandidate = nullptr;
FnCandOnAssociated orig_Cand_OnAssociated = nullptr;
FnCandUpdateComposition orig_Cand_UpdateComposition = nullptr;
FnNotifyInt orig_CandidateRefresh_Notify = nullptr;
FnVoidSelf orig_CandidateRefresh_NotifyCommit = nullptr;
FnCandidateSnapshot orig_CandidateContainer_Snapshot = nullptr;
FnCandUpdateComposition orig_CandidateComposition_Update = nullptr;
FnVoidSelf Cand_SwitchToIdle = nullptr;
using FnGetCandInstance = void *(*)();
FnGetCandInstance CandToolbar_GetInstance = nullptr;
FnBoardUpdatePreedit orig_Callback_UpdatePreedit = nullptr;
FnAssociateOuter orig_AssociateOuter = nullptr;
FnImplAssociateAsync1 orig_ImplAssociate1 = nullptr;
FnImplAssociateAsync2 orig_ImplAssociate2 = nullptr;
FnAssociateSelectText orig_AssociateSelectText = nullptr;
FnImplAssociateSelectText orig_ImplAssociateSelectText = nullptr;
FnOnAssociate orig_OnAssociate = nullptr;
FnBoardAssociate orig_BoardAssociate = nullptr;
FnBoardFinishPreedit orig_Board_FinishPreedit = nullptr;
FnBoardUpdatePreedit orig_Board_UpdatePreedit = nullptr;
FnBoardCommitString orig_Board_CommitString = nullptr;
FnBoardCommitAppendSymbol orig_Board_CommitAppendSymbol = nullptr;
FnBoardCommitSymbol orig_Board_CommitSymbol = nullptr;
FnDoCommit orig_DoCommit = nullptr;
FnCommitClipboardCand orig_CommitClipboardCand = nullptr;
FnSetInputMode3 orig_InputModel_SetInputMode = nullptr;
FnSetBoardTypeMode orig_WindowBoard_SetBoardTypeMode = nullptr;
FnOnButtonUp orig_SwitchBoard_OnButtonUp = nullptr;
FnSetKeepComposition orig_SetKeepComposition = nullptr;
FnSetKeepComposition InputModel_SetKeepComposition = nullptr;

void file_log(const char *msg) {
    pthread_mutex_lock(&g_file_mu);
    int fd = open(kFileLogPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        dprintf(fd, "[native pid=%d tid=%d] %s\n", getpid(), gettid(), msg);
        close(fd);
    }
    pthread_mutex_unlock(&g_file_mu);
}

void log_both(const char *msg) {
    if (!g_logging_enabled.load()) {
        return;
    }
    ALOGI("%s", msg);
    file_log(msg);
}

void log_rate(const char *fmt_tag, int n) {
    if (n <= 40 || (n % 20) == 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "%s #%d", fmt_tag, n);
        log_both(buf);
    }
}

bool is_english_mode(int mode) {
    return mode == 2 || mode == 0x102 || ((mode & 0xff) == 2);
}

int current_board_type();
int current_input_mode();
bool is_english_ui();
bool is_translate_panel_active();
bool should_apply_english_direct();
bool should_swallow_english_preedit();
bool is_password_box();
bool english_direct_state_active(const void *direct);
void discard_preedit_once(const char *reason);
void mark_skip_associate();
void force_candidate_idle(const char *reason);
void clear_english_candidate_state(const char *reason);
void clear_english_engine_state(const char *reason);
void reset_keyboard_behavior(const char *reason);
bool release_held_input_permit(void *op);
int64_t monotonic_ms();

int current_board_type() {
    void *wb = WindowBoardView_GetInstance ? WindowBoardView_GetInstance() : nullptr;
    if (wb == nullptr || WindowBoardView_GetBoardType == nullptr) {
        return -1;
    }
    return WindowBoardView_GetBoardType(wb);
}

/** 诊断：记录切板/模式，不改变功能逻辑。 */
void diag_note_mode_change(const char *src, int mode_or_board, bool as_english_guess) {
    bool prev = g_diag_last_board_was_english.exchange(as_english_guess);
    char buf[192];
    snprintf(buf, sizeof(buf), "DIAG modeChange src=%s value=%d guessEng=%d prevGuess=%d", src,
             mode_or_board, as_english_guess ? 1 : 0, prev ? 1 : 0);
    log_both(buf);
}

void diag_key_snapshot(const char *tag, int n, int mode, int behavior, bool eng_char_key,
                       bool will_direct) {
    char buf[256];
    snprintf(buf, sizeof(buf),
             "DIAG key %s#%d mode=%d boardType=%d behavior=%d engMode=%d engKey=%d "
             "diagGuessEng=%d willDirect=%d",
             tag, n, mode, current_board_type(), behavior, is_english_mode(mode) ? 1 : 0,
             eng_char_key ? 1 : 0, g_diag_last_board_was_english.load() ? 1 : 0,
             will_direct ? 1 : 0);
    log_both(buf);
}

struct KeyboardMaps {
    uintptr_t base = 0;
    char path[512]{};
};

/** 从 /proc/self/maps 取 libkeyboard.so 基址与绝对路径。 */
bool find_keyboard_maps(KeyboardMaps *out) {
    if (out == nullptr) {
        return false;
    }
    out->base = 0;
    out->path[0] = '\0';
    FILE *f = fopen("/proc/self/maps", "r");
    if (f == nullptr) {
        log_both("fopen /proc/self/maps failed");
        return false;
    }
    char line[1024];
    int hits = 0;
    while (fgets(line, sizeof(line), f) != nullptr) {
        if (strstr(line, "libkeyboard.so") == nullptr) {
            continue;
        }
        ++hits;
        unsigned long start = 0;
        unsigned long end = 0;
        unsigned long offset = 0;
        char perms[8] = {};
        if (sscanf(line, "%lx-%lx %7s %lx", &start, &end, perms, &offset) != 4) {
            continue;
        }
        if (offset != 0) {
            continue;
        }
        if (out->base == 0 || start < out->base) {
            out->base = static_cast<uintptr_t>(start);
            const char *p = strchr(line, '/');
            if (p != nullptr) {
                size_t n = strlen(p);
                while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r')) {
                    --n;
                }
                if (n >= sizeof(out->path)) {
                    n = sizeof(out->path) - 1;
                }
                memcpy(out->path, p, n);
                out->path[n] = '\0';
            }
        }
    }
    fclose(f);
    char buf[640];
    snprintf(buf, sizeof(buf), "maps libkeyboard hits=%d base=0x%lx path=%s", hits,
             static_cast<unsigned long>(out->base), out->path[0] ? out->path : "(none)");
    log_both(buf);
    return out->base != 0 && out->path[0] != '\0';
}

struct DynSymIndex {
    uintptr_t load_base = 0;
    uint8_t *file = nullptr;
    size_t file_sz = 0;
    const Elf64_Sym *syms = nullptr;
    size_t nsyms = 0;
    const char *strtab = nullptr;
    size_t strsz = 0;
};

void dynsym_free(DynSymIndex *idx) {
    if (idx == nullptr) {
        return;
    }
    free(idx->file);
    idx->file = nullptr;
    idx->syms = nullptr;
    idx->strtab = nullptr;
    idx->nsyms = 0;
    idx->strsz = 0;
    idx->file_sz = 0;
}

bool dynsym_load(DynSymIndex *idx, uintptr_t load_base, const char *path) {
    dynsym_free(idx);
    idx->load_base = load_base;
    FILE *f = fopen(path, "rb");
    if (f == nullptr) {
        char buf[640];
        snprintf(buf, sizeof(buf), "fopen SO failed path=%s", path);
        log_both(buf);
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    auto *buf = reinterpret_cast<uint8_t *>(malloc(static_cast<size_t>(sz)));
    if (buf == nullptr) {
        fclose(f);
        return false;
    }
    size_t nread = fread(buf, 1, static_cast<size_t>(sz), f);
    fclose(f);
    if (nread != static_cast<size_t>(sz)) {
        free(buf);
        return false;
    }
    if (sz < static_cast<long>(sizeof(Elf64_Ehdr)) || buf[0] != 0x7f || buf[1] != 'E' ||
        buf[2] != 'L' || buf[3] != 'F' || buf[4] != 2) {
        log_both("SO is not ELF64");
        free(buf);
        return false;
    }
    const auto *eh = reinterpret_cast<const Elf64_Ehdr *>(buf);
    if (eh->e_shoff == 0 || eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shnum == 0) {
        log_both("SO missing section headers");
        free(buf);
        return false;
    }
    if (eh->e_shoff + static_cast<uint64_t>(eh->e_shnum) * sizeof(Elf64_Shdr) >
        static_cast<uint64_t>(sz)) {
        log_both("SO section header OOB");
        free(buf);
        return false;
    }
    const auto *sh = reinterpret_cast<const Elf64_Shdr *>(buf + eh->e_shoff);
    const Elf64_Shdr *dynsym = nullptr;
    for (uint16_t i = 0; i < eh->e_shnum; ++i) {
        if (sh[i].sh_type == SHT_DYNSYM) {
            dynsym = &sh[i];
            break;
        }
    }
    if (dynsym == nullptr || dynsym->sh_link >= eh->e_shnum || dynsym->sh_entsize == 0) {
        log_both("SO .dynsym missing");
        free(buf);
        return false;
    }
    const Elf64_Shdr *dynstr = &sh[dynsym->sh_link];
    if (dynsym->sh_offset + dynsym->sh_size > static_cast<uint64_t>(sz) ||
        dynstr->sh_offset + dynstr->sh_size > static_cast<uint64_t>(sz)) {
        log_both("SO dynsym/dynstr OOB");
        free(buf);
        return false;
    }
    idx->file = buf;
    idx->file_sz = static_cast<size_t>(sz);
    idx->syms = reinterpret_cast<const Elf64_Sym *>(buf + dynsym->sh_offset);
    idx->nsyms = static_cast<size_t>(dynsym->sh_size / dynsym->sh_entsize);
    idx->strtab = reinterpret_cast<const char *>(buf + dynstr->sh_offset);
    idx->strsz = static_cast<size_t>(dynstr->sh_size);
    char msg[96];
    snprintf(msg, sizeof(msg), "ELF dynsym loaded nsyms=%zu strsz=%zu", idx->nsyms, idx->strsz);
    log_both(msg);
    return true;
}

void *dynsym_find(const DynSymIndex *idx, const char *name, bool required) {
    if (idx == nullptr || idx->syms == nullptr || idx->strtab == nullptr || name == nullptr) {
        return nullptr;
    }
    for (size_t i = 0; i < idx->nsyms; ++i) {
        const Elf64_Sym &s = idx->syms[i];
        if (s.st_name == 0 || s.st_name >= idx->strsz) {
            continue;
        }
        if (s.st_shndx == SHN_UNDEF) {
            continue;
        }
        if (strcmp(idx->strtab + s.st_name, name) != 0) {
            continue;
        }
        void *p = reinterpret_cast<void *>(idx->load_base + static_cast<uintptr_t>(s.st_value));
        char buf[192];
        snprintf(buf, sizeof(buf), "sym OK %s @%p (rva=0x%lx)", name, p,
                 static_cast<unsigned long>(s.st_value));
        log_both(buf);
        return p;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "%s sym %s", required ? "FAIL" : "miss", name);
    log_both(buf);
    return nullptr;
}

/**
 * 从 ButtonEnglishChar::OnButtonUp 前若干条指令中扫描
 * `ADD Xd, Xn, #imm`（ARM64），推断 this+imm 上的当前 commit 字符串偏移。
 */
size_t discover_commit_str_offset(void *on_button_up) {
    if (on_button_up == nullptr) {
        return kCommitStrOffsetFallback;
    }
    const auto *insns = reinterpret_cast<const uint32_t *>(on_button_up);
    size_t found = 0;
    for (int i = 0; i < 96; ++i) {
        uint32_t insn = insns[i];
        // ADD (immediate), 64-bit, shift=0 → 0x91000000 / mask 0xFFC00000
        if ((insn & 0xFFC00000u) != 0x91000000u) {
            continue;
        }
        uint32_t imm = (insn >> 10) & 0xFFFu;
        if (imm < 0x600 || imm > 0x700 || (imm & 7u) != 0u) {
            continue;
        }
        if (imm == kCommitStrOffsetFallback) {
            return imm;
        }
        if (found == 0) {
            found = imm;
        }
    }
    return found != 0 ? found : kCommitStrOffsetFallback;
}

/**
 * GetKeyboardBehavior 在 1.4.1 是 `ldr w0, [x0, #imm]; ret`。
 * 从指令解偏移，避免把历史版本的 WindowBoardView 成员偏移写死。
 */
size_t discover_behavior_offset(void *get_behavior) {
    if (get_behavior == nullptr) {
        return 0;
    }
    const auto *insns = reinterpret_cast<const uint32_t *>(get_behavior);
    for (int i = 0; i < 8; ++i) {
        uint32_t insn = insns[i];
        // LDR W0, [X0, #imm12 * 4]
        if ((insn & 0xFFC003FFu) != 0xB9400000u) {
            continue;
        }
        size_t off = static_cast<size_t>((insn >> 10) & 0xFFFu) * 4u;
        if (off >= 0x100 && off <= 0x1000 && (off & 3u) == 0u) {
            return off;
        }
    }
    return 0;
}

bool resolve_symbols() {
    KeyboardMaps km;
    if (!find_keyboard_maps(&km)) {
        return false;
    }

    DynSymIndex idx{};
    // Android linker namespace 常导致 dlopen 失败；直接解析磁盘 SO 的 .dynsym + maps 基址。
    if (!dynsym_load(&idx, km.base, km.path)) {
        return false;
    }

    InputModel_GetInstance = reinterpret_cast<FnInputModelGetInstance>(
            dynsym_find(&idx, "_ZN8keyboard10InputModel11GetInstanceEv", true));
    InputModel_GetInputMode = reinterpret_cast<FnInputModelGetInputMode>(
            dynsym_find(&idx, "_ZNK8keyboard10InputModel12GetInputModeEv", true));
    InputModel_IsTyping = reinterpret_cast<FnInputModelGetInputMode>(
            dynsym_find(&idx, "_ZNK8keyboard10InputModel8IsTypingEv", false));
    InputModel_MarkSkip = reinterpret_cast<FnInputModelMarkSkip>(dynsym_find(
            &idx, "_ZN8keyboard10InputModel34MarkSkipNextEnglishCommitAssociateEv", true));
    InputModel_Clear = reinterpret_cast<FnInputModelClear>(dynsym_find(
            &idx, "_ZN8keyboard10InputModel5ClearEbbPNS_19MainEngineOperationE", true));
    WindowBoardView_GetInstance = reinterpret_cast<FnWindowBoardGetInstance>(
            dynsym_find(&idx, "_ZN2ui15WindowBoardView11GetInstanceEv", true));
    WindowBoardView_GetKeyboardBehavior = reinterpret_cast<FnGetKeyboardBehavior>(
            dynsym_find(&idx, "_ZNK2ui15WindowBoardView19GetKeyboardBehaviorEv", true));
    WindowBoardView_GetBoardType = reinterpret_cast<FnGetBoardType>(
            dynsym_find(&idx, "_ZNK2ui15WindowBoardView12GetBoardTypeEv", false));
    BoardController_GetInstance = reinterpret_cast<FnBoardControllerGetInstance>(
            dynsym_find(&idx, "_ZN10controller15BoardController11GetInstanceEv", true));
    ButtonChar_HideTipBubble = reinterpret_cast<FnHideTipBubble>(
            dynsym_find(&idx, "_ZN2ui10ButtonChar13HideTipBubbleEv", false));
    MainEngine_ReleaseInputPermit = reinterpret_cast<FnReleaseInputPermit>(dynsym_find(
            &idx,
            "_ZN8keyboard19MainEngineOperation18ReleaseInputPermitERKNSt6__ndk110shared_ptrINS0_"
            "11InputPermitEEE",
            false));
    CandidateRefresh_GetInstance = reinterpret_cast<FnInputModelGetInstance>(dynsym_find(
            &idx, "_ZN8keyboard23CandidateRefreshManager11GetInstanceEv", false));
    CandidateRefresh_Clear = reinterpret_cast<FnVoidSelf>(
            dynsym_find(&idx, "_ZN8keyboard23CandidateRefreshManager5ClearEv", false));
    CorrectionManager_GetInstance = reinterpret_cast<FnInputModelGetInstance>(
            dynsym_find(&idx, "_ZN4oime17CorrectionManager11GetInstanceEv", false));
    CorrectionManager_ClearCorrections = reinterpret_cast<FnVoidSelf>(
            dynsym_find(&idx, "_ZN4oime17CorrectionManager16ClearCorrectionsEv", false));
    InputBoxScreenModel_GetInstance = reinterpret_cast<FnInputBoxGetInstance>(
            dynsym_find(&idx, "_ZN5input19InputBoxScreenModel11GetInstanceEv", false));
    InputBoxModelManager_GetCurrent = reinterpret_cast<FnInputBoxGetInstance>(dynsym_find(
            &idx, "_ZN5input20InputBoxModelManager23GetCurrentInputBoxModelEv", false));
    InputBoxScreenModel_SetPasswordBox = reinterpret_cast<FnInputBoxSetPassword>(
            dynsym_find(&idx, "_ZN5input19InputBoxScreenModel14SetPasswordBoxEb", false));
    InputBoxScreenModel_IsPasswordBox = reinterpret_cast<FnInputBoxIsPassword>(
            dynsym_find(&idx, "_ZN5input19InputBoxScreenModel13IsPasswordBoxEv", false));

    sym_EngChar_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui17ButtonEnglishChar10OnButtonUpENS_8tagPOINTE", true);
    sym_BtnChar_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui10ButtonChar10OnButtonUpENS_8tagPOINTE", true);
    sym_BtnChar_CommitInput = dynsym_find(
            &idx,
            "_ZN2ui10ButtonChar11CommitInputENS_8tagPOINTERKNSt6__ndk18functionIFvPN8keyboard19"
            "MainEngineOperationENS3_IFvvEEEEEE",
            true);
    sym_Board_CommitKeycode = dynsym_find(
            &idx,
            "_ZN10controller15BoardController13CommitKeycodeEiRKNSt6__ndk14pairIssEEbmRKNS1_"
            "12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEERKNS1_8functionIFvvEEERKNSE_"
            "IFvPN8keyboard19MainEngineOperationESG_EEE",
            false);
    sym_Board_PushCommitKeycode = dynsym_find(
            &idx,
            "_ZN10controller15BoardController17PushCommitKeycodeEiRKNSt6__ndk14pairIssEEbmRKNS1_"
            "12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE",
            false);
    sym_InputModel_CommitKeycode = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel13CommitKeycodeEiRKNSt6__ndk14pairIssEEbmRKNS1_"
            "12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEERKNS1_8functionIFvvEEERKNSE_"
            "IFvPNS_19MainEngineOperationESG_EEE",
            false);
    sym_InputModel_PushCommitKeycode = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel17PushCommitKeycodeEiRKNSt6__ndk14pairIssEEbmRKNS1_"
            "12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEbRKNS1_8functionIFvvEEERKNSE_"
            "IFvPNS_19MainEngineOperationESG_EEESI_",
            false);
    sym_Impl_Input = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl5InputEiRKNSt6__ndk14pairIssEEbmRKNS2_"
            "12basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEENS2_8functionIFNSF_IFvvEEESE_"
            "RKNS_14EngineExecutor8MainCallEEEEPNS_19MainEngineOperationENSF_IFvN5shell15"
            "KeyHandleResultEEEEbNS2_10shared_ptrINSQ_15CandidateCommitEEENSU_INS1_20"
            "KeycodeCommitContextEEENSU_INS1_10SpaceInputEEE",
            false);
    // 1.5.8 同步 CommitString 已不导出，整段提交走 CommitStringAsync。
    sym_Impl_CommitString = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl17CommitStringAsyncERKNSt6__ndk112basic_stringIcNS2_"
            "11char_traitsIcEENS2_9allocatorIcEEEEbbSA_SA_SA_bPNS_19MainEngineOperationESC_"
            "NS2_8functionIFvbEEEbb",
            false);
    sym_OuterUpdateEnglishDirect = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel24UpdateEnglishDirectInputERKNSt6__ndk112basic_string"
            "IcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPNS_19MainEngineOperationENS1_8function"
            "IFvvEEE",
            false);
    sym_UpdateEnglishDirect = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl24UpdateEnglishDirectInputERKNSt6__ndk112basic_string"
            "IcNS2_11char_traitsIcEENS2_9allocatorIcEEEEPNS_19MainEngineOperationENS2_8function"
            "IFvvEEE",
            false);
    sym_EnglishDirect_OnCommit = dynsym_find(
            &idx,
            "_ZN8keyboard18EnglishDirectInput8OnCommitERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEES9_",
            false);
    sym_RunCharKey = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel10RunCharKeyENS0_13CharKeyActionEiRKNSt6__ndk14pairIssEEmbbNS0_"
            "13InputIdentityE",
            false);
    sym_CommitCharSymbol = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel16CommitCharSymbolENS0_10CharSymbolENSt6__ndk18functionIFvvEEE",
            false);
    sym_OnUpdateEnglishPreCommit = dynsym_find(
            &idx, "_ZN8keyboard10InputModel26OnUpdateEnglish26PreCommitEv", false);
    sym_PushCommit_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui23ButtonEnglishPushCommit10OnButtonUpENS_8tagPOINTE", false);
    sym_BtnChar_LongPress =
            dynsym_find(&idx, "_ZN2ui10ButtonChar17OnButtonLongPressENS_8tagPOINTE", false);
    sym_English26_Clicked =
            dynsym_find(&idx, "_ZN2ui15English26Layout26OnButtonEnglishCharClickedEv", false);
    sym_English26_OnSelectionUpdated =
            dynsym_find(&idx, "_ZN2ui15English26Layout18OnSelectionUpdatedEv", false);
    // Exported as Itanium-mangled C++ name, not the bare "Jni_DoUpClearAction".
    sym_Jni_DoUpClearAction = dynsym_find(
            &idx, "_Z19Jni_DoUpClearActionP7_JNIEnvP8_jobjectih", false);
    sym_InputBoxScreen_UpClear =
            dynsym_find(&idx, "_ZN5input19InputBoxScreenModel7UpClearEv", false);
    sym_InputBoxTranslate_UpClear =
            dynsym_find(&idx, "_ZN5input22InputBoxTranslateModel7UpClearEv", false);
    TranslateModel_GetInstance = reinterpret_cast<FnTranslateGetInstance>(dynsym_find(
            &idx, "_ZN9translate14TranslateModel11GetInstanceEv", false));
    TranslateModel_GetTranslateActivation = reinterpret_cast<FnTranslateGetActivation>(dynsym_find(
            &idx, "_ZNK9translate14TranslateModel22GetTranslateActivationEv", false));
    sym_Translate_DelayRefreshResponse = dynsym_find(
            &idx, "_ZN9translate14TranslateModel20DelayRefreshResponseEv", false);
    InputBoxTranslate_GetInstance = reinterpret_cast<FnTranslateBoxGetInstance>(dynsym_find(
            &idx, "_ZN5input22InputBoxTranslateModel11GetInstanceEv", false));
    InputBoxTranslate_IsEnabled = reinterpret_cast<FnTranslateBoxIsEnabled>(dynsym_find(
            &idx, "_ZN5input22InputBoxTranslateModel9IsEnabledEv", false));
    sym_Backspace_OnButtonDown =
            dynsym_find(&idx, "_ZN2ui15ButtonBackspace12OnButtonDownENS_8tagPOINTE", false);
    sym_Backspace_ShowUpClear =
            dynsym_find(&idx, "_ZN2ui15ButtonBackspace11ShowUpClearEv", false);
    sym_Backspace_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui15ButtonBackspace10OnButtonUpENS_8tagPOINTE", false);
    // 1.5.3：OnButtonUp 只剩一条 b OnButtonUpHandler（4 字节），inline hook 放不进去。
    sym_Space_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui11ButtonSpace17OnButtonUpHandlerENS_8tagPOINTE", true);
    sym_Cand_UpdateDisplay = dynsym_find(
            &idx,
            "_ZN6center22CandidateToolbarCenter22UpdateCandidateDisplayEbbbPN8keyboard19"
            "MainEngineOperationENSt6__ndk18functionIFvvEEENS4_10shared_ptrINS1_18"
            "CandidatePageReuseEEE",
            false);
    sym_Cand_UpdateCandidate = dynsym_find(
            &idx,
            "_ZN6center22CandidateToolbarCenter15UpdateCandidateEbbPN8keyboard19"
            "MainEngineOperationENSt6__ndk18functionIFvvEEENS4_10shared_ptrINS_19"
            "CompositionPresenceEEE",
            false);
    sym_Cand_OnAssociated = dynsym_find(
            &idx, "_ZN6center22CandidateToolbarCenter12OnAssociatedEN8keyboard11InputStatusEbb",
            false);
    sym_Cand_UpdateComposition = dynsym_find(
            &idx,
            "_ZN6center22CandidateToolbarCenter17UpdateCompositionEbbPN8keyboard19"
            "MainEngineOperationEbS3_NSt6__ndk18functionIFvvEEENS4_10shared_ptrINS_19"
            "CompositionPresenceEEE",
            false);
    sym_Cand_SwitchToIdle = dynsym_find(
            &idx, "_ZN6center22CandidateToolbarCenter30SwitchToIdleForAssociateConfigEv", false);
    Cand_SwitchToIdle = reinterpret_cast<FnVoidSelf>(sym_Cand_SwitchToIdle);
    CandToolbar_GetInstance = reinterpret_cast<FnGetCandInstance>(dynsym_find(
            &idx, "_ZN6center22CandidateToolbarCenter11GetInstanceEv", false));
    sym_CandidateRefresh_Notify = dynsym_find(
            &idx,
            "_ZN8keyboard23CandidateRefreshManager21NotifyRefreshListenerEiPNS_19"
            "MainEngineOperationENSt6__ndk18functionIFvvEEE",
            false);
    sym_CandidateRefresh_NotifyCommit = dynsym_find(
            &idx, "_ZN8keyboard23CandidateRefreshManager27NotifyCommitStringListenersEv", false);
    sym_CandidateContainer_Snapshot = dynsym_find(
            &idx,
            "_ZN6center24CandidateContainerCenter27BuildAndPushAndroidSnapshotERKNSt6__ndk16vector"
            "INS0_14CorrectionItemENS1_9allocatorIS3_EEEERKNS2_IN5shell8CandDataENS4_ISA_EEEEbbibibb"
            "PN8keyboard19MainEngineOperationENS1_8functionIFvvEEENS1_10shared_ptrINSF_17"
            "CandidatePageReadEEEbNSF_22AssociateShowEventInfoE",
            false);
    sym_CandidateComposition_Update = dynsym_find(
            &idx,
            "_ZN6center26CandidateCompositionCenter10UpdateCompEbbPN8keyboard19"
            "MainEngineOperationEbS3_NSt6__ndk18functionIFvvEEENS4_10shared_ptrINS_19"
            "CompositionPresenceEEE",
            false);
    sym_Callback_UpdatePreedit = dynsym_find(
            &idx,
            "_ZN8keyboard20KeyboardCallbackImpl13UpdatePreeditERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEE",
            false);
    sym_AssociateOuter = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel9AssociateEbRKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_"
            "9allocatorIcEEEEbPNS_19MainEngineOperationESB_NS1_8functionIFvvEEE",
            true);
    sym_ImplAssociate1 = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl14AssociateAsyncERKNSt6__ndk112basic_stringIcNS2_"
            "11char_traitsIcEENS2_9allocatorIcEEEEibSA_bSA_bPNS_19MainEngineOperationESC_NS2_"
            "8functionIFvbEEE",
            false);
    sym_ImplAssociate2 = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl14AssociateAsyncEibRKNSt6__ndk112basic_stringIcNS2_"
            "11char_traitsIcEENS2_9allocatorIcEEEEbSA_bPNS_19MainEngineOperationESC_NS2_"
            "8functionIFvbEEEb",
            false);
    // 1.5.11：after 后再追加一段 string const&，mangled name 多一个 S9_/SA_。
    sym_AssociateSelectText = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel19AssociateSelectTextERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEERKNS1_6vectorIS7_NS5_IS7_EEEES9_bbS9_S9_S9_PNS_"
            "19MainEngineOperationENS1_8functionIFvvEEE",
            false);
    // 1.5.8 同步 AssociateSelectText 改为 Async，外层钩子盖不住直接调用。
    sym_ImplAssociateSelectText = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel4Impl24AssociateSelectTextAsyncERKNSt6__ndk112basic_string"
            "IcNS2_11char_traitsIcEENS2_9allocatorIcEEEERKNS2_6vectorIS8_NS6_IS8_EEEESA_bbSA_SA_SA_"
            "PNS_19MainEngineOperationENS2_8functionIFvvEEENSI_IFbvEEE",
            false);
    sym_OnAssociate = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel11OnAssociateEbbbPNS_19MainEngineOperationES2_NSt6__ndk18"
            "functionIFvvEEE",
            false);
    sym_BoardAssociate =
            dynsym_find(&idx, "_ZN10controller15BoardController9AssociateEv", false);
    // KeyboardCallbackImpl::NotifyUpdateAssociations 在 1.5.8 已删除，候选栏走 Snapshot。
    sym_Board_FinishPreedit =
            dynsym_find(&idx, "_ZN10controller15BoardController13FinishPreeditEbb", true);
    sym_Board_UpdatePreedit = dynsym_find(
            &idx,
            "_ZN10controller15BoardController13UpdatePreeditERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEE",
            false);
    sym_Board_CommitString = dynsym_find(
            &idx,
            "_ZN10controller15BoardController12CommitStringERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEE",
            true);
    sym_Board_CommitAppendSymbol = dynsym_find(
            &idx,
            "_ZN10controller15BoardController18CommitAppendSymbolERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEEbRKNS1_8functionIFvPN8keyboard19"
            "MainEngineOperationENSA_IFvvEEEEEE",
            true);
    sym_Board_CommitSymbol = dynsym_find(
            &idx,
            "_ZN10controller15BoardController12CommitSymbolERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEEbRKNS1_8functionIFvPN8keyboard19"
            "MainEngineOperationENSA_IFvvEEEEEE",
            false);
    // 1.5.8：DoCommit 只剩 `b CommitToJava@plt`（4 字节），inline hook 放不进去。
    sym_DoCommit = dynsym_find(
            &idx,
            "_ZN8keyboard20KeyboardCallbackImpl12CommitToJavaERKNSt6__ndk112basic_stringIcNS1_"
            "11char_traitsIcEENS1_9allocatorIcEEEEiS9_S9_S9_l",
            true);
    // 工具栏/候选剪贴板条目上屏入口；必须放行，否则英文 bulk 闸会吞掉粘贴。
    sym_CommitClipboardCand = dynsym_find(
            &idx,
            "_ZN6center24CandidateContainerCenter19CommitClipboardCandERKNSt6__ndk112basic_"
            "stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE",
            false);
    sym_InputModel_SetInputMode = dynsym_find(
            &idx,
            "_ZN8keyboard10InputModel12SetInputModeENS_9InputModeEbbPNS_19MainEngineOperationERKNSt6_"
            "_ndk18functionIFNS_13CommitOutcomeElEEES3_NS5_IFvvEEESC_",
            false);
    sym_WindowBoard_SetBoardTypeMode = dynsym_find(
            &idx,
            "_ZN2ui15WindowBoardView12SetBoardTypeEN8keyboard9InputModeEbPNS1_19"
            "MainEngineOperationENSt6__ndk18functionIFvvEEE",
            false);
    sym_SwitchCnEn_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui26ButtonSwitchChineseEnglish10OnButtonUpENS_8tagPOINTE", false);
    sym_SwitchBoard_OnButtonUp =
            dynsym_find(&idx, "_ZN2ui17ButtonSwitchBoard10OnButtonUpENS_8tagPOINTE", false);
    // 1.5.8 函数体是 8 字节（ldr + b Impl），ShadowHook 无法 inline。
    // 切换路径仍直接调用它把 KeepComposition 写成 0。
    sym_SetKeepComposition = dynsym_find(
            &idx, "_ZN8keyboard10InputModel33SetKeepCompositionOnEnglishSwitchEb", false);
    InputModel_SetKeepComposition =
            reinterpret_cast<FnSetKeepComposition>(sym_SetKeepComposition);

    dynsym_free(&idx);

    if (InputModel_GetInstance == nullptr || InputModel_GetInputMode == nullptr ||
        InputModel_Clear == nullptr || sym_BtnChar_CommitInput == nullptr ||
        BoardController_GetInstance == nullptr || WindowBoardView_GetInstance == nullptr ||
        WindowBoardView_GetKeyboardBehavior == nullptr || sym_EngChar_OnButtonUp == nullptr ||
        sym_Board_CommitString == nullptr || sym_Board_CommitAppendSymbol == nullptr) {
        log_both("resolve_symbols: core symbols missing");
        return false;
    }

    g_commit_str_off = discover_commit_str_offset(sym_EngChar_OnButtonUp);
    g_behavior_off =
            discover_behavior_offset(reinterpret_cast<void *>(WindowBoardView_GetKeyboardBehavior));
    char buf[160];
    snprintf(buf, sizeof(buf),
             "discovered offsets commitStr=0x%zx behavior=0x%zx (known141=0x%zx)",
             g_commit_str_off, g_behavior_off, kBehaviorOffsetKnown141);
    log_both(buf);
    if (g_behavior_off == 0) {
        log_both("resolve_symbols: cannot decode keyboard behavior offset");
        return false;
    }
    log_both("resolve_symbols OK (ELF dynsym, version-agnostic)");
    return true;
}

int current_input_mode() {
    void *im = InputModel_GetInstance();
    if (im == nullptr || InputModel_GetInputMode == nullptr) {
        return -1;
    }
    return InputModel_GetInputMode(im);
}

int current_keyboard_behavior() {
    void *wb = WindowBoardView_GetInstance();
    if (wb == nullptr || WindowBoardView_GetKeyboardBehavior == nullptr) {
        return -1;
    }
    return WindowBoardView_GetKeyboardBehavior(wb);
}

/**
 * 反汇编已确认 ButtonEnglishChar 仅在 keyboard_behavior==1 时走直接提交；
 * 0 会退回 ButtonChar 词模式。因此兜底复位必须写 1，不能写 0。
 */
void reset_keyboard_behavior(const char *reason) {
    if (g_behavior_off == 0 || WindowBoardView_GetInstance == nullptr ||
        WindowBoardView_GetKeyboardBehavior == nullptr) {
        return;
    }
    void *wb = WindowBoardView_GetInstance();
    if (wb == nullptr) {
        return;
    }
    int before = WindowBoardView_GetKeyboardBehavior(wb);
    int *slot = reinterpret_cast<int *>(reinterpret_cast<char *>(wb) + g_behavior_off);
    // 解出的字段必须与 getter 当前值一致，校验不过绝不写内存。
    if (*slot != before) {
        static std::atomic<int> mismatch{0};
        log_rate("behavior offset verify mismatch", ++mismatch);
        return;
    }
    // 5/6 是长按气泡和上滑手势。写成 1 后，原逻辑不再收起气泡。
    if (before == kBehaviorLongPress || before == kBehaviorSwipe) {
        static std::atomic<int> keep{0};
        int k = ++keep;
        if (k <= 40 || (k % 20) == 0) {
            char buf[128];
            snprintf(buf, sizeof(buf), "keep gesture behavior #%d value=%d reason=%s", k, before,
                     reason ? reason : "?");
            log_both(buf);
        }
        return;
    }
    if (before != kBehaviorNormal) {
        *slot = kBehaviorNormal;
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 80 || (c % 20) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "reset keyboard behavior #%d %d->%d reason=%s", c, before,
                 WindowBoardView_GetKeyboardBehavior(wb), reason ? reason : "?");
        log_both(buf);
    }
}

/**
 * 英文键盘 UI 判定：boardType==2 为英文 26 键（日志已验证）；
 * 辅以 GetInputMode。比 Java IsEnglishKeyboard 稳定（后者切语言后会误变 false）。
 */
bool is_gesture_behavior(int behavior) {
    return behavior == kBehaviorLongPress || behavior == kBehaviorSwipe;
}

bool is_english_ui() {
    int board = current_board_type();
    if (board == 2) {
        return true;
    }
    return is_english_mode(current_input_mode());
}

/** 翻译面板激活（含 DelayRefreshResponse 调用栈）。 */
bool is_translate_panel_active() {
    if (g_in_translate_refresh > 0) {
        return true;
    }
    if (TranslateModel_GetInstance != nullptr &&
        TranslateModel_GetTranslateActivation != nullptr) {
        void *tm = TranslateModel_GetInstance();
        if (tm != nullptr && TranslateModel_GetTranslateActivation(tm)) {
            return true;
        }
    }
    if (InputBoxTranslate_GetInstance != nullptr && InputBoxTranslate_IsEnabled != nullptr) {
        void *box = InputBoxTranslate_GetInstance();
        if (box != nullptr && InputBoxTranslate_IsEnabled(box)) {
            return true;
        }
    }
    return false;
}

/**
 * 英文直输按键路径：翻译面板内也要拦截 CommitInput，否则按下字母会先进入
 * OIME 预编辑，上滑/长按再提交符号或大写时变成「h(」「hH」。
 */
bool should_apply_english_direct() {
    return is_english_ui();
}

/**
 * 吞英文 UpdatePreedit / 拦截整词提交 / FinishPreedit 强制丢弃：
 * 翻译刷新必须放行，否则结果无法上屏，且 Clear 会与 DelayRefresh 死锁。
 */
bool should_swallow_english_preedit() {
    return is_english_ui() && !is_translate_panel_active();
}

/**
 * 与 ButtonEnglishChar::OnButtonUp 使用同一条判定：当前 InputBox 虚表 +0x40
 * 即 IsPasswordBox。密码框会由原抬键自行 CommitString，模块不得再预提交。
 */
bool is_password_box() {
    if (InputBoxModelManager_GetCurrent != nullptr) {
        void *box = InputBoxModelManager_GetCurrent();
        if (box != nullptr) {
            auto **vtable = *reinterpret_cast<void ***>(box);
            if (vtable != nullptr && vtable[8] != nullptr) {
                auto is_pwd = reinterpret_cast<FnInputBoxIsPassword>(vtable[8]);
                if (is_pwd(box)) {
                    return true;
                }
            }
        }
    }
    if (InputBoxScreenModel_GetInstance == nullptr ||
        InputBoxScreenModel_IsPasswordBox == nullptr) {
        return false;
    }
    void *screen = InputBoxScreenModel_GetInstance();
    return screen != nullptr && InputBoxScreenModel_IsPasswordBox(screen) != 0;
}

/** 丢弃预编辑/词态（不提交）。仅输入界面就绪后调用；InitWindow 阶段会 NPE。 */
void discard_preedit_once(const char *reason) {
    if (!g_input_ready.load()) {
        static std::atomic<int> skip{0};
        int c = ++skip;
        if (c <= 20 || (c % 10) == 0) {
            char buf[128];
            snprintf(buf, sizeof(buf), "skip discard (input not ready) #%d reason=%s", c,
                     reason ? reason : "?");
            log_both(buf);
        }
        return;
    }
    if (orig_Board_FinishPreedit == nullptr || BoardController_GetInstance == nullptr) {
        return;
    }
    void *bc = BoardController_GetInstance();
    if (bc == nullptr) {
        return;
    }
    static thread_local int reenter = 0;
    if (reenter > 0) {
        return;
    }
    bool was_english = is_english_ui();
    ++reenter;
    orig_Board_FinishPreedit(bc, 0, 0);
    // MarkSkip 是 InputModel 的一次性联想闩锁。切回中文后继续写入会吞掉
    // 随后的中文联想请求，因此只允许英文阶段的 discard 设置它。
    if (was_english) {
        mark_skip_associate();
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 60 || (c % 10) == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "discard preedit #%d reason=%s board=%d mode=%d", c,
                 reason ? reason : "?", current_board_type(), current_input_mode());
        log_both(buf);
    }
    --reenter;
}

bool should_bypass_english_associate() {
    return should_apply_english_direct();
}

void note_assoc_bypass(const char *tag) {
    int n = ++g_assoc_bypass;
    if (n <= 80 || (n % 10) == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "DIAG bypass assoc %s #%d mode=%d boardType=%d", tag, n,
                 current_input_mode(), current_board_type());
        log_both(buf);
    }
}

void mark_skip_associate() {
    if (InputModel_MarkSkip == nullptr) {
        return;
    }
    void *im = InputModel_GetInstance();
    if (im != nullptr) {
        InputModel_MarkSkip(im);
    }
}

void arm_english_direct_pending() {
    int prev = g_english_direct_pending.fetch_add(1);
    if (prev <= 0) {
        g_english_direct_pending_at.store(monotonic_ms());
    }
}

void finish_english_direct_pending(const char *reason) {
    int cur = g_english_direct_pending.load();
    if (cur <= 0) {
        return;
    }
    int left = g_english_direct_pending.fetch_sub(1) - 1;
    if (left > 0) {
        return;
    }
    g_english_direct_pending.store(0);
    clear_english_engine_state(reason);
}

/** 真正清除 InputModel/Impl 的 typing buffer；候选管理器 Clear 不能替代它。 */
void clear_english_engine_state(const char *reason) {
    if (InputModel_Clear == nullptr || InputModel_GetInstance == nullptr) {
        return;
    }
    int pending = g_english_direct_pending.load();
    if (pending > 0 && monotonic_ms() - g_english_direct_pending_at.load() < 2000) {
        static std::atomic<int> skip{0};
        int c = ++skip;
        if (c <= 40 || (c % 10) == 0) {
            char buf[160];
            snprintf(buf, sizeof(buf), "defer clear ENG engine #%d pending=%d reason=%s", c, pending,
                     reason ? reason : "?");
            log_both(buf);
        }
        return;
    }
    if (pending > 0) {
        g_english_direct_pending.store(0);
    }
    // 直输标志不是 1 时，后面的 UpdateEnglishDirect 完成回调还拿着引擎对象。
    // 这里 Clear 会把翻译框的提交结果清成无效指针。
    if (InputModel_GetInstance != nullptr) {
        void *model = InputModel_GetInstance();
        void *impl = model == nullptr
                             ? nullptr
                             : *reinterpret_cast<void **>(reinterpret_cast<char *>(model) + 8);
        const void *direct =
                impl == nullptr ? nullptr : reinterpret_cast<char *>(impl) + 0x38;
        if (!english_direct_state_active(direct)) {
            static std::atomic<int> skip{0};
            int c = ++skip;
            if (c <= 40 || (c % 10) == 0) {
                char buf[144];
                snprintf(buf, sizeof(buf), "skip clear ENG engine (direct flag off) #%d reason=%s",
                         c, reason ? reason : "?");
                log_both(buf);
            }
            return;
        }
    }
    // 仅在 DelayRefreshResponse 调用栈内禁止 Clear：此时 Clear 会重入 TranslateText
    // 造成死锁。翻译面板其它时刻（退格/空格/手势收尾）必须允许清残留词态，
    // 否则会出现「隐式预编辑」，空格/删除要多按一次。
    if (g_in_translate_refresh > 0) {
        static std::atomic<int> skip{0};
        int c = ++skip;
        if (c <= 40 || (c % 10) == 0) {
            char buf[160];
            snprintf(buf, sizeof(buf),
                     "skip clear ENG engine (in translate refresh) #%d reason=%s", c,
                     reason ? reason : "?");
            log_both(buf);
        }
        return;
    }
    void *im = InputModel_GetInstance();
    if (im == nullptr) {
        return;
    }
    static thread_local int reenter = 0;
    if (reenter > 0) {
        return;
    }
    ++reenter;
    InputModel_Clear(im, 0, 0, nullptr);
    --reenter;
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 80 || (c % 20) == 0) {
        char buf[144];
        snprintf(buf, sizeof(buf), "clear ENG InputModel typing #%d reason=%s", c,
                 reason ? reason : "?");
        log_both(buf);
    }
}

struct StdStrView {
    const char *data;
    size_t len;
};

StdStrView parse_std_string(const void *str) {
    StdStrView v{nullptr, 0};
    if (str == nullptr) {
        return v;
    }
    const auto *p = reinterpret_cast<const uint8_t *>(str);
    uint8_t b0 = p[0];
    if ((b0 & 1u) != 0u) {
        // libc++ long: 常见 size@+8 data@+16；兼容 data@+8
        size_t sz = *reinterpret_cast<const size_t *>(p + 8);
        const char *d = *reinterpret_cast<const char *const *>(p + 16);
        if (d == nullptr) {
            d = *reinterpret_cast<const char *const *>(p + 8);
            sz = *reinterpret_cast<const size_t *>(p + 16);
        }
        v.data = d;
        v.len = sz;
        return v;
    }
    v.len = static_cast<size_t>(b0 >> 1);
    v.data = reinterpret_cast<const char *>(p + 1);
    return v;
}

bool is_ascii_alnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/** 英文下拦截「词态缓冲上屏」：非授权多字符 alnum 丢弃；纯符号放行。
 * 工具栏剪贴板实测走 Java DoCommit，由 Java 侧按残留词态判断，不依赖此处内容启发式。 */
bool should_block_english_bulk_commit(const void *str) {
    // 翻译面板可能整词提交译文，不得按英文联想词拦截。
    if (!should_swallow_english_preedit()) {
        return false;
    }
    if (g_allow_direct_commit.load() > 0) {
        return false;
    }
    StdStrView v = parse_std_string(str);
    if (v.len == 0 || v.data == nullptr) {
        return false;
    }
    // 原始 ButtonEnglishChar::OnButtonUp 通过这条链提交当前单字符；只拦截
    // OIME 残留形成的多字符整词，不能把正常抬键尾链一并吞掉。
    // Impl::Input 直提后会把原函数跑完，这里只丢掉它回声的同一个字母。
    if (v.len == 1) {
        if (g_suppress_engine_letter > 0 && is_ascii_alnum(v.data[0])) {
            static std::atomic<int> echo{0};
            int c = ++echo;
            if (c <= 40 || (c % 20) == 0) {
                char buf[96];
                snprintf(buf, sizeof(buf), "block engine letter echo #%d char=%c", c, v.data[0]);
                log_both(buf);
            }
            return true;
        }
        return false;
    }
    bool has_alnum = false;
    size_t n = v.len < 64 ? v.len : 64;
    for (size_t i = 0; i < n; ++i) {
        if (is_ascii_alnum(v.data[i])) {
            has_alnum = true;
            break;
        }
    }
    if (!has_alnum) {
        return false;
    }
    int c = ++g_block_commit;
    char buf[160];
    snprintf(buf, sizeof(buf), "block bulk commit #%d len=%zu head=%.16s", c, v.len, v.data);
    log_both(buf);
    return true;
}

/**
 * 1.5.8 的 libkeyboard 静态链接 libc++：function 对象 0x28 字节，可调用目标在 +0x20。
 * operator() 是 __base 虚表第 7 项（+0x30）。空 function 的目标指针为 nullptr。
 * 英文路径跳过界面刷新时必须把 function<void()> 跑完，否则引擎许可不会释放，键盘不再收键。
 */
void complete_ndk_void_fn(const void *fn, const char *reason) {
    if (fn == nullptr) {
        return;
    }
    void *target = *reinterpret_cast<void *const *>(reinterpret_cast<const uint8_t *>(fn) + 0x20);
    if (target == nullptr) {
        return;
    }
    void **vt = *reinterpret_cast<void ***>(target);
    if (vt == nullptr || vt[6] == nullptr) {
        return;
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 40 || (c % 20) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "complete engine fn #%d reason=%s", c, reason ? reason : "?");
        log_both(buf);
    }
    reinterpret_cast<void (*)(void *)>(vt[6])(target);
}

bool commit_button_string(void *button, size_t str_off) {
    if (button == nullptr || str_off == 0) {
        return false;
    }
    void *str = reinterpret_cast<char *>(button) + str_off;
    StdStrView value = parse_std_string(str);
    if (value.data == nullptr || value.len == 0) {
        return false;
    }
    void *bc = BoardController_GetInstance();
    if (bc == nullptr || orig_Board_CommitString == nullptr) {
        return false;
    }
    // 必须在 CommitString 前置位；其内部可能同步触发英文 commit-associate。
    mark_skip_associate();
    g_allow_direct_commit.fetch_add(1);
    orig_Board_CommitString(bc, str);
    g_allow_direct_commit.fetch_sub(1);
    mark_skip_associate();
    if (value.len == 1 && is_ascii_alnum(value.data[0])) {
        g_last_direct_ascii.store(static_cast<unsigned char>(value.data[0]));
        g_last_direct_ascii_at_ms.store(monotonic_ms());
    }
    return true;
}

char ascii_from_keycode(int keycode) {
    int base = keycode & 0xff;
    bool upper = (keycode & 0x1000) != 0;
    if (base >= 'A' && base <= 'Z') {
        return static_cast<char>(upper ? base : base + ('a' - 'A'));
    }
    if (base >= 'a' && base <= 'z') {
        return static_cast<char>(upper ? base - ('a' - 'A') : base);
    }
    return '\0';
}

int64_t monotonic_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool consume_recent_lower_direct() {
    int64_t at = g_lower_direct_at_ms;
    g_lower_direct_at_ms = 0;
    return at > 0 && monotonic_ms() - at <= 1000;
}

bool commit_ascii_keycode(int keycode, const char *source, bool expect_ui_tail = true) {
    char ch = ascii_from_keycode(keycode);
    if (ch == '\0' || BoardController_GetInstance == nullptr || orig_Board_CommitString == nullptr) {
        return false;
    }
    void *bc = BoardController_GetInstance();
    if (bc == nullptr) {
        return false;
    }
    // libc++ arm64 短字符串：首字节为 len<<1，数据从 +1 开始。
    alignas(16) uint8_t str[32]{};
    str[0] = static_cast<uint8_t>(1u << 1);
    str[1] = static_cast<uint8_t>(ch);
    mark_skip_associate();
    g_allow_direct_commit.fetch_add(1);
    orig_Board_CommitString(bc, str);
    g_allow_direct_commit.fetch_sub(1);
    mark_skip_associate();
    g_last_direct_ascii.store(static_cast<unsigned char>(ch));
    g_last_direct_ascii_at_ms.store(monotonic_ms());
    reset_keyboard_behavior(source);
    clear_english_candidate_state(source);
    // InputModel 兜底通常发生在按键尾链之前，需要消费随后到来的 UI 重复事件；
    // BoardController 已位于 UI 尾链内，不能把标记遗留给下一次物理按键。
    if (expect_ui_tail) {
        g_lower_direct_at_ms = monotonic_ms();
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 100 || (c % 20) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "EN keycode fallback direct #%d key=0x%x char=%c via=%s", c,
                 keycode, ch, source ? source : "?");
        log_both(buf);
    }
    return true;
}

/**
 * 1.4.1 在 ButtonChar::OnButtonDown 内就调用 CommitInput 把字母送入英文引擎，
 * 比 OnButtonUp 的直接提交更早。必须在这个源头短路，否则只会隐藏 preedit。
 */
void fake_ButtonChar_CommitInput(void *self, uint64_t point, const void *engine_cb) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("block ENG ButtonChar::CommitInput preedit source", ++n);
        return;
    }
    if (orig_ButtonChar_CommitInput) {
        orig_ButtonChar_CommitInput(self, point, engine_cb);
    }
}

void fake_OnButtonUp(void *self, uint64_t point) {
    if (orig_OnButtonUp == nullptr) {
        return;
    }
    int mode = current_input_mode();
    int behavior = current_keyboard_behavior();
    bool eng = should_apply_english_direct();
    static std::atomic<int> seen{0};
    int n = ++seen;
    if (n <= 120 || (n % 20) == 0) {
        diag_key_snapshot("EngChar", n, mode, behavior, true,
                          eng && behavior == kBehaviorNormal);
    }
    bool already_direct = eng && consume_recent_lower_direct();
    if (already_direct) {
        static std::atomic<int> skipped{0};
        log_rate("EngChar tail after keycode direct", ++skipped);
    }
    if (!eng) {
        orig_OnButtonUp(self, point);
        return;
    }

    /**
     * OnButtonDown 中的 CommitInput 已由源头 Hook 消费，不会进入 OIME。普通文本框
     * 的原始 OnButtonUp 只执行 UI/大小写尾链，所以 behavior=1 需要模块先直提。
     * 密码框例外：1.4.1/1.4.2 原函数在 IsPasswordBox && behavior==1 时会自己
     * CommitString，模块再预提交就会重复上屏。长按 behavior=5 仍不提前提交。
     */
    bool password = is_password_box();
    bool direct = already_direct;
    if (!direct && behavior == kBehaviorNormal && !password) {
        direct = commit_button_string(self, g_commit_str_off);
        static std::atomic<int> direct_count{0};
        if (direct) {
            log_rate("EN direct commit before original tail", ++direct_count);
        } else {
            static std::atomic<int> failed{0};
            log_rate("EN direct commit failed before original tail", ++failed);
        }
    } else if (!direct && behavior == kBehaviorNormal && password) {
        static std::atomic<int> skipped{0};
        log_rate("skip module direct commit in password box", ++skipped);
    }
    orig_OnButtonUp(self, point);
    mark_skip_associate();
    // 长按/上滑的气泡要等原手势把选中字符提交完才收。这里清候选或改 behavior
    // 都会让气泡停在屏幕上。
    if (is_gesture_behavior(behavior)) {
        if (ButtonChar_HideTipBubble != nullptr) {
            ButtonChar_HideTipBubble(self);
        }
        static std::atomic<int> n{0};
        log_rate("EngChar gesture tail hide bubble", ++n);
        return;
    }
    clear_english_candidate_state("EngChar-tail");
    // 字母已经上屏。这里只清引擎 typing，不再对每个键做 FinishPreedit。
    if (eng) {
        clear_english_engine_state("EngChar-tail");
    }
}

void fake_ButtonChar_OnButtonUp(void *self, uint64_t point) {
    if (orig_ButtonChar_OnButtonUp == nullptr) {
        return;
    }
    int mode = current_input_mode();
    int behavior = current_keyboard_behavior();
    bool eng = should_apply_english_direct();
    static std::atomic<int> seen{0};
    int n = ++seen;
    if (n <= 120 || (n % 20) == 0) {
        diag_key_snapshot("BtnChar", n, mode, behavior, false,
                          eng && behavior == kBehaviorNormal);
    }
    // 基类 OnButtonUp 不负责把普通字符送进 OIME，只维护触摸、气泡和按键状态。
    orig_ButtonChar_OnButtonUp(self, point);
    if (eng) {
        mark_skip_associate();
    }
}

void fake_PushCommit_OnButtonUp(void *self, uint64_t point) {
    if (orig_PushCommit_OnButtonUp == nullptr) {
        return;
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 40 || (c % 20) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "PushCommit OnButtonUp#%d mode=%d uiEng=%d", c,
                 current_input_mode(), is_english_ui() ? 1 : 0);
        log_both(buf);
    }
    orig_PushCommit_OnButtonUp(self, point);
    if (should_apply_english_direct()) {
        mark_skip_associate();
    }
}

void fake_ButtonChar_LongPress(void *self, uint64_t point) {
    if (orig_ButtonChar_LongPress == nullptr) {
        return;
    }
    static std::atomic<int> n{0};
    log_rate("BtnChar LongPress", ++n);
    // 原函数会把 keyboard_behavior 设为 5，并由后续 Move/Up 驱动气泡滑选。
    // 在手势结束前不得重置 behavior、隐藏气泡或清候选状态。
    orig_ButtonChar_LongPress(self, point);
}

void fake_English26_Clicked(void *self) {
    bool eng = should_apply_english_direct();
    if (orig_English26_Clicked) {
        // 原逻辑负责在单次 Shift 输入后恢复小写并刷新按键标签；源头 CommitInput
        // 已稳定阻断 OIME，因此不再跳过整条 UI 尾链。
        orig_English26_Clicked(self);
    }
    if (eng) {
        static std::atomic<int> n{0};
        log_rate("English26 clicked tail proceeded", ++n);
        mark_skip_associate();
    }
}

void fake_English26_OnSelectionUpdated(void *self) {
    bool eng = should_apply_english_direct();
    if (orig_English26_OnSelectionUpdated) {
        // 保留布局对光标、Shift 和按键标签的同步；英文联想由 Associate/Candidate
        // 专用 Hook 拦截，不再通过跳过整个布局回调来实现。
        orig_English26_OnSelectionUpdated(self);
    }
    if (eng) {
        static std::atomic<int> n{0};
        log_rate("Eng26 OnSelectionUpdated eng-proceed", ++n);
        mark_skip_associate();
    }
}

/**
 * UI 方法可能通过版本特定的虚表/尾调用绕过 ButtonChar 与 InputModel 的符号入口。
 * BoardController 是两者之间稳定的一层；在这里直接提交 ASCII 字符，确保按键不会
 * 进入英文组词引擎。该调用已位于 UI 尾链内，不设置“等待 UI 重复事件”标记。
 */
void fake_Board_CommitKeycode(void *self, int keycode, const void *point, int flag, uint64_t time,
                             const void *extra, const void *done, const void *engine_cb) {
    if (is_english_ui() && !is_gesture_behavior(current_keyboard_behavior()) &&
        commit_ascii_keycode(keycode, "BoardController::CommitKeycode", false)) {
        complete_ndk_void_fn(done, "BoardController::CommitKeycode");
        return;
    }
    if (orig_Board_CommitKeycode) {
        orig_Board_CommitKeycode(self, keycode, point, flag, time, extra, done, engine_cb);
    }
}

void fake_Board_PushCommitKeycode(void *self, int keycode, const void *point, int flag,
                                 uint64_t time, const void *extra) {
    if (is_english_ui() && !is_gesture_behavior(current_keyboard_behavior()) &&
        commit_ascii_keycode(keycode, "BoardController::PushCommitKeycode", false)) {
        return;
    }
    if (orig_Board_PushCommitKeycode) {
        orig_Board_PushCommitKeycode(self, keycode, point, flag, time, extra);
    }
}

/**
 * 最低层按键兜底：任何漏过 UI Hook 的英文 A-Z keycode 都改成单字符 CommitString，
 * 不允许进入 InputModel::Impl::Input/typing 状态。
 */
void fake_InputModel_CommitKeycode(void *self, int keycode, const void *point, int flag,
                                  uint64_t time, const void *extra, const void *done,
                                  const void *engine_cb) {
    if (is_english_ui() && !is_gesture_behavior(current_keyboard_behavior()) &&
        commit_ascii_keycode(keycode, "InputModel::CommitKeycode")) {
        complete_ndk_void_fn(done, "InputModel::CommitKeycode");
        return;
    }
    if (orig_InputModel_CommitKeycode) {
        orig_InputModel_CommitKeycode(self, keycode, point, flag, time, extra, done, engine_cb);
    }
}

void fake_InputModel_PushCommitKeycode(void *self, int keycode, const void *point, int flag,
                                      uint64_t time, const void *extra, int push_flag,
                                      const void *done, const void *engine_cb, const void *after) {
    if (is_english_ui() && !is_gesture_behavior(current_keyboard_behavior()) &&
        commit_ascii_keycode(keycode, "InputModel::PushCommitKeycode")) {
        complete_ndk_void_fn(done, "InputModel::PushCommitKeycode");
        return;
    }
    if (orig_InputModel_PushCommitKeycode) {
        orig_InputModel_PushCommitKeycode(self, keycode, point, flag, time, extra, push_flag, done,
                                          engine_cb, after);
    }
}

/**
 * 1.5.8 在 MainEngineOperation+0x1b8 持有 InputPermit。普通字母直提后不跑整段
 * Impl::Input，但要把这把许可还回去，否则下一次按键会停在等待上。
 * +0x1b1 非 0 时原函数会抛异常，这种状态不碰。
 */
bool release_held_input_permit(void *op) {
    if (op == nullptr) {
        return true;
    }
    auto *base = reinterpret_cast<uint8_t *>(op);
    if (base[0x1b1] != 0) {
        return false;
    }
    if (*reinterpret_cast<void **>(base + 0x1b8) == nullptr) {
        return true;
    }
    if (MainEngine_ReleaseInputPermit == nullptr) {
        return false;
    }
    MainEngine_ReleaseInputPermit(op, base + 0x1b8);
    static std::atomic<int> n{0};
    log_rate("release input permit", ++n);
    return true;
}

void fake_Impl_Input(void *self, int keycode, const void *point, int flag, uint64_t time,
                     const void *extra, const void *callback, void *op, const void *result_cb,
                     int flag2, const void *cand, const void *keycode_ctx, const void *space) {
    if (g_impl_input_depth > 0) {
        static std::atomic<int> nested{0};
        log_rate("Impl::Input nested skip", ++nested);
        return;
    }
    if (!is_english_ui()) {
        if (orig_Impl_Input) {
            orig_Impl_Input(self, keycode, point, flag, time, extra, callback, op, result_cb,
                            flag2, cand, keycode_ctx, space);
        }
        return;
    }
    int behavior = current_keyboard_behavior();
    // 长按气泡/上滑必须走原函数：它负责提交选中的大写或符号，并收起气泡。
    // 旁路 CommitString 会把字打上去，但气泡的收起步骤被跳过。
    if (is_gesture_behavior(behavior)) {
        static std::atomic<int> n{0};
        int c = ++n;
        if (c <= 40 || (c % 20) == 0) {
            char buf[128];
            snprintf(buf, sizeof(buf), "Impl::Input gesture pass #%d behavior=%d key=0x%x", c,
                     behavior, keycode);
            log_both(buf);
        }
        if (orig_Impl_Input != nullptr) {
            struct Depth {
                Depth() { ++g_impl_input_depth; }
                ~Depth() { --g_impl_input_depth; }
            } depth;
            arm_english_direct_pending();
            orig_Impl_Input(self, keycode, point, flag, time, extra, callback, op, result_cb,
                            flag2, cand, keycode_ctx, space);
        }
        return;
    }
    // 许可是 Impl::Input 自己创建的。直接返回会让下一次按键不再进来。
    // 字母已经由抬键提交过时，只丢掉引擎回声；否则让原函数提交这一个字母。
    if (orig_Impl_Input == nullptr) {
        commit_ascii_keycode(keycode, "InputModel::Impl::Input");
        return;
    }
    char expect = ascii_from_keycode(keycode);
    int64_t now = monotonic_ms();
    bool echo = expect != '\0' &&
                g_last_direct_ascii.load() == static_cast<unsigned char>(expect) &&
                now - g_last_direct_ascii_at_ms.load() <= 400;
    struct Guard {
        bool echo;
        explicit Guard(bool echo) : echo(echo) {
            ++g_impl_input_depth;
            if (echo) {
                ++g_suppress_engine_letter;
            }
        }
        ~Guard() {
            if (echo) {
                --g_suppress_engine_letter;
            }
            --g_impl_input_depth;
        }
    } guard(echo);
    arm_english_direct_pending();
    orig_Impl_Input(self, keycode, point, flag, time, extra, callback, op, result_cb, flag2, cand,
                    keycode_ctx, space);
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 40 || (c % 20) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "Impl::Input letter orig #%d key=0x%x echo=%d ms=%lld", c,
                 keycode, echo ? 1 : 0, static_cast<long long>(monotonic_ms() - now));
        log_both(buf);
    }
}

/**
 * 1.5.9：BoardController::CommitString -> InputBoxScreenModel::CommitString(op=nullptr)
 * 在栈上分配 CommitOutcome ret 并捕获栈指针 [&ret] 传入 CommitStringAsync，收尾时以
 * op == nullptr 调用外层 InputModel::UpdateEnglishDirectInput。
 * 当 EngineStartup 队列非空闲时，RunModelOperation 会将持有 [&ret] 的 done 延迟入队并立即返回，
 * 随后 DrainPending 回调 done 向已销毁栈帧写入 CommitOutcome 必 SIGSEGV。
 * 直提或英文吞预编辑路径下 op == nullptr 时当场同步完成 done，不进入异步队列。
 */
void fake_OuterUpdateEnglishDirect(void *self, const void *text, void *op, const void *done) {
    if (op == nullptr &&
        (g_allow_direct_commit.load() > 0 ||
         (should_swallow_english_preedit() && !is_password_box()))) {
        static std::atomic<int> n{0};
        log_rate("sync complete InputModel::UpdateEnglishDirectInput(op=null)", ++n);
        complete_ndk_void_fn(done, "InputModel::UpdateEnglishDirectInput-sync");
        finish_english_direct_pending("InputModel::UpdateEnglishDirectInput-sync");
        return;
    }
    if (orig_OuterUpdateEnglishDirect != nullptr) {
        orig_OuterUpdateEnglishDirect(self, text, op, done);
    }
}

void fake_UpdateEnglishDirect(void *self, const void *text, void *op, const void *done) {
    if (orig_UpdateEnglishDirect != nullptr) {
        orig_UpdateEnglishDirect(self, text, op, done);
    }
    finish_english_direct_pending("UpdateEnglishDirectInput");
}

struct RecentDirectText {
    char bytes[24];
    size_t len;
    int64_t at;
};

static thread_local RecentDirectText g_recent_direct{};

void note_recent_direct(const char *data, size_t len) {
    if (data == nullptr || len == 0 || len > sizeof(g_recent_direct.bytes)) {
        return;
    }
    memcpy(g_recent_direct.bytes, data, len);
    g_recent_direct.len = len;
    g_recent_direct.at = monotonic_ms();
}

bool is_recent_direct(const char *data, size_t len) {
    if (data == nullptr || len == 0 || len != g_recent_direct.len) {
        return false;
    }
    return monotonic_ms() - g_recent_direct.at <= 400 &&
           memcmp(g_recent_direct.bytes, data, len) == 0;
}

/**
 * UpdateEnglishDirectInput 把 Impl+0x38 当作 EnglishDirectInput，并读它的第一个 int。
 * 值为 1 才是直输态，完成回调不依赖 OnCommit 的提交结果。
 * 翻译框里这个值不是 1：吞掉 OnCommit 后，回调会对未初始化的 shared_ptr
 * 做引用计数（实机读到 0x71，原子加的地址是 0x79）并 SIGBUS。
 * 普通英文上这个值也可以不是 1。不要改它，也不要跳过 UpdateEnglishDirectInput。
 */
bool english_direct_state_active(const void *direct) {
    return direct != nullptr && *reinterpret_cast<const int *>(direct) == 1;
}

void fake_EnglishDirect_OnCommit(void *self, const void *text, const void *box) {
    if (should_apply_english_direct() && english_direct_state_active(self)) {
        StdStrView value = parse_std_string(text);
        int64_t now = monotonic_ms();
        unsigned char last = static_cast<unsigned char>(g_last_direct_ascii.load());
        if (value.len == 1 && value.data != nullptr && last != 0 &&
            static_cast<unsigned char>(value.data[0]) == last &&
            now - g_last_direct_ascii_at_ms.load() <= 800) {
            static std::atomic<int> n{0};
            log_rate("skip EnglishDirect OnCommit echo", ++n);
            return;
        }
        if (is_recent_direct(value.data, value.len)) {
            static std::atomic<int> n{0};
            log_rate("skip EnglishDirect OnCommit direct echo", ++n);
            return;
        }
        bool has_letter = false;
        if (value.data != nullptr) {
            size_t n = value.len < 64 ? value.len : 64;
            for (size_t i = 0; i < n; ++i) {
                if (is_ascii_alnum(value.data[i])) {
                    has_letter = true;
                    break;
                }
            }
        }
        // 字母已经逐个上过屏。整段词不能再交回 OnCommit，否则 testG 会再写一遍。
        // 纯符号留给原来的 OnCommit，只写一次。
        if (has_letter && value.len != 1) {
            static std::atomic<int> n{0};
            log_rate("drop EnglishDirect hidden word", ++n);
            return;
        }
    }
    if (orig_EnglishDirect_OnCommit != nullptr) {
        orig_EnglishDirect_OnCommit(self, text, box);
    }
}

/**
 * 1.5.8 的 ButtonChar::OnButtonUp 对 behavior==1 会调用 RunCharKey。
 * 字母已经在抬键时直接上屏，再跑这条链路就是每个键都做一遍组词和候选。
 * 返回 1 后原函数只收起界面。长按和上滑不经过这里。密码框仍走原函数。
 */
int fake_RunCharKey(void *self, int action, int key, const void *point, uint64_t time, int flag_a,
                    int flag_b, const void *identity) {
    if (should_swallow_english_preedit() && !is_password_box() &&
        current_keyboard_behavior() == kBehaviorNormal) {
        static std::atomic<int> n{0};
        log_rate("skip ENG RunCharKey", ++n);
        return 1;
    }
    if (orig_RunCharKey != nullptr) {
        return orig_RunCharKey(self, action, key, point, time, flag_a, flag_b, identity);
    }
    return 0;
}

/**
 * 上滑和长按气泡的唯一提交入口。原函数会把光标前的英文词和气泡字符合成一次
 * CommitStringAsync，再跑完整 RunInput。词已经在屏幕上，这里只提交气泡文本，
 * 然后执行原来的 void 回调（behavior 回到 0，气泡收起）。
 */
void fake_CommitCharSymbol(void *self, const void *symbol, const void *done) {
    (void)self;
    if (!should_swallow_english_preedit()) {
        if (orig_CommitCharSymbol != nullptr) {
            orig_CommitCharSymbol(self, symbol, done);
        }
        return;
    }
    StdStrView value = parse_std_string(symbol);
    if (value.len > 0 && value.data != nullptr && orig_Board_CommitString != nullptr &&
        BoardController_GetInstance != nullptr) {
        void *bc = BoardController_GetInstance();
        if (bc != nullptr) {
            mark_skip_associate();
            g_allow_direct_commit.fetch_add(1);
            orig_Board_CommitString(bc, symbol);
            g_allow_direct_commit.fetch_sub(1);
            note_recent_direct(value.data, value.len);
            if (value.len == 1 && is_ascii_alnum(value.data[0])) {
                g_last_direct_ascii.store(static_cast<unsigned char>(value.data[0]));
                g_last_direct_ascii_at_ms.store(monotonic_ms());
            }
            char head[9]{};
            size_t n = value.len < 8 ? value.len : 8;
            memcpy(head, value.data, n);
            static std::atomic<int> logged{0};
            int c = ++logged;
            if (c <= 40 || (c % 20) == 0) {
                char buf[96];
                snprintf(buf, sizeof(buf), "CommitCharSymbol direct #%d len=%zu head=%s", c,
                         value.len, head);
                log_both(buf);
            }
        }
    }
    complete_ndk_void_fn(done, "CommitCharSymbol");
    mark_skip_associate();
    clear_english_candidate_state("CommitCharSymbol");
    clear_english_engine_state("CommitCharSymbol");
}

void fake_Impl_CommitString(void *self, const void *str, int a, int b, const void *s1,
                            const void *s2, const void *s3, int c, void *op, void *op2,
                            const void *done, int tail, int tail2) {
    if (should_block_english_bulk_commit(str)) {
        mark_skip_associate();
        clear_english_candidate_state("Impl::CommitStringAsync-block");
        // 上滑符号已经改由 CommitCharSymbol 提交，不再进入这里。
        // 跑原函数会把已上屏的词送进 RunInput（卡，并且再写一遍）。
        static std::atomic<int> n{0};
        log_rate("drop bulk CommitStringAsync", ++n);
        return;
    }
    if (orig_Impl_CommitString) {
        orig_Impl_CommitString(self, str, a, b, s1, s2, s3, c, op, op2, done, tail, tail2);
    }
}

void fake_OnUpdateEnglishPreCommit(void *self) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip OnUpdateEnglish26PreCommit", ++n);
        clear_english_candidate_state("English26PreCommit");
        return;
    }
    if (orig_OnUpdateEnglishPreCommit) {
        orig_OnUpdateEnglishPreCommit(self);
    }
}

void force_candidate_idle(const char *reason) {
    if (CandToolbar_GetInstance == nullptr || Cand_SwitchToIdle == nullptr) {
        return;
    }
    void *center = CandToolbar_GetInstance();
    if (center == nullptr) {
        return;
    }
    Cand_SwitchToIdle(center);
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 40 || (c % 10) == 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Cand SwitchToIdle #%d reason=%s", c, reason ? reason : "?");
        log_both(buf);
    }
}

void clear_english_candidate_state(const char *reason) {
    if (!should_apply_english_direct()) {
        return;
    }
    static thread_local int reenter = 0;
    if (reenter > 0) {
        return;
    }
    ++reenter;
    if (CandidateRefresh_GetInstance != nullptr && CandidateRefresh_Clear != nullptr) {
        void *manager = CandidateRefresh_GetInstance();
        if (manager != nullptr) {
            CandidateRefresh_Clear(manager);
        }
    }
    if (CorrectionManager_GetInstance != nullptr && CorrectionManager_ClearCorrections != nullptr) {
        void *manager = CorrectionManager_GetInstance();
        if (manager != nullptr) {
            CorrectionManager_ClearCorrections(manager);
        }
    }
    force_candidate_idle(reason);
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 80 || (c % 20) == 0) {
        char buf[112];
        snprintf(buf, sizeof(buf), "clear ENG candidate state #%d reason=%s", c,
                 reason ? reason : "?");
        log_both(buf);
    }
    --reenter;
}

/**
 * Java BackspaceSwipeWindow 确认手势后直接进入此 JNI 函数，可能完全绕过
 * ButtonBackspace 与 InputBoxScreenModel 的可 Hook 调用点。action=1 表示上滑清除；
 * 必须在原 JNI 分发读取 IsTyping 前清掉英文镜像，尤其覆盖首次清除后的后续轮次。
 */
void fake_Jni_DoUpClearAction(void *env, void *object, int action, unsigned char flag) {
    bool eng = should_apply_english_direct();
    int typing_before = -1;
    void *im = InputModel_GetInstance ? InputModel_GetInstance() : nullptr;
    if (im != nullptr && InputModel_IsTyping != nullptr) {
        typing_before = InputModel_IsTyping(im);
    }
    if (eng && action == 1) {
        char buf[160];
        snprintf(buf, sizeof(buf), "Jni_DoUpClearAction BEGIN action=%d flag=%u typing=%d", action,
                 static_cast<unsigned int>(flag), typing_before);
        log_both(buf);
        clear_english_engine_state("jni-upclear-before");
        discard_preedit_once("jni-upclear-before");
        clear_english_candidate_state("jni-upclear-before");
        mark_skip_associate();
    }
    int typing_cleared = -1;
    if (im != nullptr && InputModel_IsTyping != nullptr) {
        typing_cleared = InputModel_IsTyping(im);
    }
    if (orig_Jni_DoUpClearAction) {
        orig_Jni_DoUpClearAction(env, object, action, flag);
    }
    if (eng && action == 1) {
        int typing_after = -1;
        im = InputModel_GetInstance ? InputModel_GetInstance() : nullptr;
        if (im != nullptr && InputModel_IsTyping != nullptr) {
            typing_after = InputModel_IsTyping(im);
        }
        char buf[128];
        snprintf(buf, sizeof(buf), "Jni_DoUpClearAction END typing=%d->%d->%d", typing_before,
                 typing_cleared, typing_after);
        log_both(buf);
    }
}

/**
 * InputBoxScreenModel::UpClear 是上滑清除最终且稳定的语义入口。其原始实现先检查
 * InputModel::IsTyping：true 时只清 composition，false 时才调用 ClearTextBeforeCursor。
 * 英文直输已经把字符 commit 到正文，残留 typing 只是不应存在的镜像，因此必须在检查前
 * 同步清除。翻译输入框使用同构的 InputBoxTranslateModel::UpClear，也走同一处理。
 */
void run_input_box_up_clear(void *self, FnVoidSelf original, const char *source) {
    bool eng = should_apply_english_direct();
    int typing_before = -1;
    void *im = InputModel_GetInstance ? InputModel_GetInstance() : nullptr;
    if (im != nullptr && InputModel_IsTyping != nullptr) {
        typing_before = InputModel_IsTyping(im);
    }
    if (eng) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s BEGIN typing=%d mode=%d board=%d", source, typing_before,
                 current_input_mode(), current_board_type());
        log_both(buf);
        clear_english_engine_state("inputbox-upclear-before");
        discard_preedit_once("inputbox-upclear-before");
        clear_english_candidate_state("inputbox-upclear-before");
        mark_skip_associate();
    }
    int typing_cleared = -1;
    if (im != nullptr && InputModel_IsTyping != nullptr) {
        typing_cleared = InputModel_IsTyping(im);
    }
    if (original) {
        original(self);
    }
    if (eng) {
        int typing_after = -1;
        im = InputModel_GetInstance ? InputModel_GetInstance() : nullptr;
        if (im != nullptr && InputModel_IsTyping != nullptr) {
            typing_after = InputModel_IsTyping(im);
        }
        char buf[160];
        snprintf(buf, sizeof(buf), "%s END typing=%d->%d->%d", source, typing_before,
                 typing_cleared, typing_after);
        log_both(buf);
    }
}

void fake_InputBoxScreen_UpClear(void *self) {
    run_input_box_up_clear(self, orig_InputBoxScreen_UpClear, "InputBoxScreen UpClear");
}

void fake_InputBoxTranslate_UpClear(void *self) {
    run_input_box_up_clear(self, orig_InputBoxTranslate_UpClear, "InputBoxTranslate UpClear");
}

/**
 * 退格键按下是普通退格、长按连续删除和上滑清除共有的最早入口。英文字符已经直接
 * commit，Native 中若仍有 preedit 只能是镜像残留，必须在原始手势状态机读取它之前
 * 清掉；放到 OnButtonUp 或 ShowUpClear 都可能已经被第一次手势消费。
 */
void fake_Backspace_OnButtonDown(void *self, uint64_t point) {
    bool eng = should_apply_english_direct();
    int before = current_keyboard_behavior();
    if (eng) {
        char buf[176];
        snprintf(buf, sizeof(buf),
                 "Backspace OnButtonDown BEGIN behavior=%d point=0x%llx mode=%d board=%d", before,
                 static_cast<unsigned long long>(point), current_input_mode(),
                 current_board_type());
        log_both(buf);
        clear_english_engine_state("backspace-down-before");
        discard_preedit_once("backspace-down-before");
        clear_english_candidate_state("backspace-down-before");
        mark_skip_associate();
    }
    if (orig_Backspace_OnButtonDown) {
        orig_Backspace_OnButtonDown(self, point);
    }
    if (eng) {
        char buf[128];
        snprintf(buf, sizeof(buf), "Backspace OnButtonDown END behavior=%d->%d", before,
                 current_keyboard_behavior());
        log_both(buf);
    }
}

/**
 * 上滑退格的明确触发点。英文直输的字符已经逐个 commit 到编辑器，但豆包输入法内部
 * 仍可能保留一份不可见的 preedit 镜像。原始 ShowUpClear 第一次会优先消费这份镜像，
 * 导致编辑器正文没有被清除；在原逻辑判断前先丢弃镜像，使同一次手势直接进入正文清除。
 * 这里不能 reset keyboard_behavior，该字段仍由当前上滑手势的后续状态机使用。
 */
void fake_Backspace_ShowUpClear(void *self) {
    bool eng = should_apply_english_direct();
    int before = current_keyboard_behavior();
    static std::atomic<int> count{0};
    int n = ++count;
    if (eng) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Backspace ShowUpClear BEGIN #%d behavior=%d mode=%d board=%d", n, before,
                 current_input_mode(), current_board_type());
        log_both(buf);
        clear_english_engine_state("backspace-upclear-before");
        discard_preedit_once("backspace-upclear-before");
        clear_english_candidate_state("backspace-upclear-before");
        mark_skip_associate();
    }
    if (orig_Backspace_ShowUpClear) {
        orig_Backspace_ShowUpClear(self);
    }
    if (eng) {
        char buf[128];
        snprintf(buf, sizeof(buf), "Backspace ShowUpClear END #%d behavior=%d->%d", n, before,
                 current_keyboard_behavior());
        log_both(buf);
    }
}

void fake_Backspace_OnButtonUp(void *self, uint64_t point) {
    bool eng = should_apply_english_direct();
    int before = current_keyboard_behavior();
    if (eng) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Backspace OnButtonUp BEGIN behavior=%d point=0x%llx mode=%d board=%d", before,
                 static_cast<unsigned long long>(point), current_input_mode(),
                 current_board_type());
        log_both(buf);
    }
    if (eng) {
        clear_english_engine_state("backspace-before");
        discard_preedit_once("backspace-before");
    }
    if (orig_Backspace_OnButtonUp) {
        orig_Backspace_OnButtonUp(self, point);
    }
    if (eng) {
        static std::atomic<int> n{0};
        log_rate("Backspace ENG clear-assoc", ++n);
        mark_skip_associate();
        clear_english_candidate_state("backspace");
        reset_keyboard_behavior("backspace");
        char buf[128];
        snprintf(buf, sizeof(buf), "Backspace OnButtonUp END behavior=%d->%d", before,
                 current_keyboard_behavior());
        log_both(buf);
    }
}

void fake_Space_OnButtonUp(void *self, uint64_t point) {
    if (should_apply_english_direct()) {
        // 先丢弃任何异常残留，再让官方逻辑只提交空格。
        clear_english_engine_state("space-before");
        discard_preedit_once("space-before");
        clear_english_candidate_state("space-before");
    }
    if (orig_Space_OnButtonUp) {
        orig_Space_OnButtonUp(self, point);
    }
}

/** 英文候选条刷新入口：点候选无效是因为提交被拦，这里直接不刷新 UI。 */
void fake_Cand_UpdateDisplay(void *self, int a, int b, int c, void *op, const void *done,
                             const void *reuse) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip Cand UpdateDisplay", ++n);
        complete_ndk_void_fn(done, "Cand UpdateDisplay");
        return;
    }
    if (orig_Cand_UpdateDisplay) {
        orig_Cand_UpdateDisplay(self, a, b, c, op, done, reuse);
    }
}

void fake_Cand_UpdateCandidate(void *self, int a, int b, void *op, const void *done,
                               const void *presence) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip Cand UpdateCandidate", ++n);
        complete_ndk_void_fn(done, "Cand UpdateCandidate");
        return;
    }
    if (orig_Cand_UpdateCandidate) {
        orig_Cand_UpdateCandidate(self, a, b, op, done, presence);
    }
}

void fake_Cand_OnAssociated(void *self, int status, int a, int b) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip Cand OnAssociated", ++n);
        return;
    }
    if (orig_Cand_OnAssociated) {
        orig_Cand_OnAssociated(self, status, a, b);
    }
}

void fake_Cand_UpdateComposition(void *self, int a, int b, void *op, int flag, void *op2,
                                 const void *done, const void *presence) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip Cand UpdateComposition", ++n);
        complete_ndk_void_fn(done, "Cand UpdateComposition");
        return;
    }
    if (orig_Cand_UpdateComposition) {
        orig_Cand_UpdateComposition(self, a, b, op, flag, op2, done, presence);
    }
}

void fake_CandidateRefresh_Notify(void *self, int event, void *op, const void *done) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip CandidateRefresh Notify", ++n);
        complete_ndk_void_fn(done, "CandidateRefresh Notify");
        return;
    }
    if (orig_CandidateRefresh_Notify) {
        orig_CandidateRefresh_Notify(self, event, op, done);
    }
}

void fake_CandidateRefresh_NotifyCommit(void *self) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip CandidateRefresh NotifyCommit", ++n);
        return;
    }
    if (orig_CandidateRefresh_NotifyCommit) {
        orig_CandidateRefresh_NotifyCommit(self);
    }
}

void fake_CandidateContainer_Snapshot(void *self, const void *corrections, const void *candidates,
                                      int a, int b, int c, int d, int e, int f, int g, void *op,
                                      const void *done, const void *page, int tail,
                                      const void *show_event) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("block ENG Android candidate snapshot", ++n);
        complete_ndk_void_fn(done, "Candidate snapshot");
        return;
    }
    if (orig_CandidateContainer_Snapshot) {
        orig_CandidateContainer_Snapshot(self, corrections, candidates, a, b, c, d, e, f, g, op,
                                         done, page, tail, show_event);
    }
}

void fake_CandidateComposition_Update(void *self, int a, int b, void *op, int flag, void *op2,
                                      const void *done, const void *presence) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        log_rate("skip CandidateComposition UpdateComp", ++n);
        complete_ndk_void_fn(done, "CandidateComposition UpdateComp");
        return;
    }
    if (orig_CandidateComposition_Update) {
        orig_CandidateComposition_Update(self, a, b, op, flag, op2, done, presence);
    }
}

void fake_AssociateOuter(void *self, int flag, const void *str, int flag2, void *op, void *op2,
                         const void *done) {
    if (should_bypass_english_associate()) {
        note_assoc_bypass("AssociateOuter");
        complete_ndk_void_fn(done, "AssociateOuter");
        return;
    }
    if (orig_AssociateOuter) {
        orig_AssociateOuter(self, flag, str, flag2, op, op2, done);
    }
}

void fake_ImplAssociate1(void *self, const void *text, int index, int flag, const void *extra,
                         int flag2, const void *extra2, int flag3, void *op, void *op2,
                         const void *done) {
    // function<void(bool)> 不能在外面代跑：长按收尾时代跑一次，主线程随后被系统杀掉。
    // 外层 Associate 已经挡住英文联想，这里只负责把新符号接上并走原函数。
    if (orig_ImplAssociate1) {
        orig_ImplAssociate1(self, text, index, flag, extra, flag2, extra2, flag3, op, op2, done);
    }
}

void fake_ImplAssociate2(void *self, int index, int flag, const void *text, int flag2,
                         const void *extra, int flag3, void *op, void *op2, const void *done,
                         int tail) {
    if (orig_ImplAssociate2) {
        orig_ImplAssociate2(self, index, flag, text, flag2, extra, flag3, op, op2, done, tail);
    }
}

void fake_AssociateSelectText(void *self, const void *selected, const void *nbest,
                              const void *context, int a, int b, const void *before,
                              const void *after, const void *extra, void *op, const void *done) {
    if (should_bypass_english_associate()) {
        note_assoc_bypass("AssociateSelectText");
        complete_ndk_void_fn(done, "AssociateSelectText");
        return;
    }
    if (orig_AssociateSelectText) {
        orig_AssociateSelectText(self, selected, nbest, context, a, b, before, after, extra, op,
                                 done);
    }
}

void fake_ImplAssociateSelectText(void *self, const void *selected, const void *nbest,
                                  const void *context, int a, int b, const void *before,
                                  const void *after, const void *extra, void *op, const void *done,
                                  const void *pred) {
    (void) pred;
    if (should_bypass_english_associate()) {
        note_assoc_bypass("Impl::AssociateSelectTextAsync");
        complete_ndk_void_fn(done, "AssociateSelectTextAsync");
        return;
    }
    if (orig_ImplAssociateSelectText) {
        orig_ImplAssociateSelectText(self, selected, nbest, context, a, b, before, after, extra, op,
                                     done, pred);
    }
}

void fake_OnAssociate(void *self, int a, int b, int c, void *op, void *op2, const void *done) {
    if (should_bypass_english_associate()) {
        note_assoc_bypass("OnAssociate");
        complete_ndk_void_fn(done, "OnAssociate");
        return;
    }
    if (orig_OnAssociate) {
        orig_OnAssociate(self, a, b, c, op, op2, done);
    }
}

void fake_BoardAssociate(void *self) {
    if (should_bypass_english_associate()) {
        note_assoc_bypass("BoardAssociate");
        return;
    }
    if (orig_BoardAssociate) {
        orig_BoardAssociate(self);
    }
}

void fake_Board_FinishPreedit(void *self, int commit, int flag2) {
    static thread_local int reenter = 0;
    if (reenter > 0) {
        if (orig_Board_FinishPreedit) {
            orig_Board_FinishPreedit(self, commit, flag2);
        }
        return;
    }
    // 英文直输：禁止 commit=true 把残留 composing 冲进编辑器；翻译面板需放行。
    if (should_swallow_english_preedit() && commit) {
        static std::atomic<int> n{0};
        char buf[96];
        snprintf(buf, sizeof(buf), "FinishPreedit eng discard-commit #%d", ++n);
        log_both(buf);
        ++reenter;
        if (orig_Board_FinishPreedit) {
            orig_Board_FinishPreedit(self, 0, flag2);
        }
        --reenter;
        mark_skip_associate();
        return;
    }
    if (orig_Board_FinishPreedit) {
        orig_Board_FinishPreedit(self, commit, flag2);
    }
}

/** 英文禁止非空预编辑上屏（根治 sticky 缓冲下划线）；空串仍放行以清 UI。 */

void fake_Translate_DelayRefreshResponse(void *self) {
    ++g_in_translate_refresh;
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 40 || (c % 10) == 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Translate DelayRefreshResponse #%d depth=%d", c,
                 g_in_translate_refresh);
        log_both(buf);
    }
    if (orig_Translate_DelayRefreshResponse) {
        orig_Translate_DelayRefreshResponse(self);
    }
    --g_in_translate_refresh;
}

void fake_Board_UpdatePreedit(void *self, const void *str) {
    if (should_swallow_english_preedit()) {
        StdStrView v = parse_std_string(str);
        if (v.len == 0) {
            if (orig_Board_UpdatePreedit) {
                orig_Board_UpdatePreedit(self, str);
            }
            return;
        }
        static std::atomic<int> n{0};
        int c = ++n;
        if (c <= 80 || (c % 10) == 0) {
            char buf[160];
            snprintf(buf, sizeof(buf), "block ENG Board::UpdatePreedit #%d len=%zu head=%.16s", c,
                     v.len, v.data ? v.data : "");
            log_both(buf);
        }
        clear_english_candidate_state("Board::UpdatePreedit-leak");
        return;
    }
    if (orig_Board_UpdatePreedit) {
        orig_Board_UpdatePreedit(self, str);
    }
}

/**
 * 英文词态泄漏出口：正常直提不应到这里；一旦命中就吞掉并清理残留状态。
 * 字母上屏只走 ButtonChar 直提或 InputModel keycode 兜底。翻译刷新必须放行。
 */
void fake_Callback_UpdatePreedit(void *self, const void *str) {
    if (!should_swallow_english_preedit()) {
        if (orig_Callback_UpdatePreedit) {
            orig_Callback_UpdatePreedit(self, str);
        }
        return;
    }
    StdStrView v = parse_std_string(str);
    if (v.len == 0) {
        if (orig_Callback_UpdatePreedit) {
            orig_Callback_UpdatePreedit(self, str);
        }
        mark_skip_associate();
        return;
    }
    static std::atomic<int> n{0};
    int c = ++n;
    if (c <= 80 || (c % 10) == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "swallow ENG Callback::UpdatePreedit #%d len=%zu head=%.16s", c,
                 v.len, v.data ? v.data : "");
        log_both(buf);
    }
    mark_skip_associate();
    clear_english_candidate_state("Callback::UpdatePreedit-leak");
    /**
     * 正常直提不应再到这里。若版本特定的虚表入口仍把字符送进引擎，就在 Native
     * 回调栈内只救援累计串最后一个 ASCII 字符，并立即真正 Clear InputModel。
     * 这里处于豆包输入法自身的 Native 调用上下文，避免从模块 JNI 调用栈 Clear
     * 导致 FindClass 使用错误 ClassLoader。
     */
    static thread_local int rescue_reenter = 0;
    if (rescue_reenter == 0 && v.len > 0 && v.data != nullptr) {
        char last = v.data[v.len - 1];
        if (is_ascii_alnum(last)) {
            int64_t now = monotonic_ms();
            bool already_direct =
                    g_last_direct_ascii.load() == static_cast<unsigned char>(last) &&
                    now - g_last_direct_ascii_at_ms.load() <= 500;
            ++rescue_reenter;
            if (!already_direct && BoardController_GetInstance != nullptr &&
                orig_Board_CommitString != nullptr) {
                void *bc = BoardController_GetInstance();
                if (bc != nullptr) {
                    alignas(16) uint8_t one[32]{};
                    one[0] = static_cast<uint8_t>(1u << 1);
                    one[1] = static_cast<uint8_t>(last);
                    g_allow_direct_commit.fetch_add(1);
                    orig_Board_CommitString(bc, one);
                    g_allow_direct_commit.fetch_sub(1);
                    g_last_direct_ascii.store(static_cast<unsigned char>(last));
                    g_last_direct_ascii_at_ms.store(now);
                    char buf[144];
                    snprintf(buf, sizeof(buf),
                             "ENG native leak rescue char=%c preeditLen=%zu rescueCount=%d", last,
                             v.len, g_native_leak_rescue_count.load() + 1);
                    log_both(buf);
                }
            } else if (already_direct) {
                char buf[128];
                snprintf(buf, sizeof(buf),
                         "ENG native leak skip duplicate char=%c preeditLen=%zu", last, v.len);
                log_both(buf);
            }
            clear_english_engine_state("Callback::UpdatePreedit-leak");
            g_native_leak_rescue_count.fetch_add(1);
            --rescue_reenter;
        } else {
            clear_english_engine_state("Callback::UpdatePreedit-nonalnum-leak");
            g_native_leak_rescue_count.fetch_add(1);
        }
    }
}

void fake_Board_CommitString(void *self, const void *str) {
    if (should_block_english_bulk_commit(str)) {
        mark_skip_associate();
        return;
    }
    if (orig_Board_CommitString) {
        orig_Board_CommitString(self, str);
    }
    // 引擎放行的单字母也记一笔，避免随后的抬键尾链再提交一次。
    if (is_english_ui()) {
        StdStrView v = parse_std_string(str);
        if (v.len == 1 && v.data != nullptr && is_ascii_alnum(v.data[0])) {
            g_last_direct_ascii.store(static_cast<unsigned char>(v.data[0]));
            int64_t now = monotonic_ms();
            g_last_direct_ascii_at_ms.store(now);
            g_lower_direct_at_ms = now;
        }
    }
}

/** 上滑符号主路径：内部会 GetCompOrg 拼「词态+符号」。英文只提交符号本身。 */
void fake_Board_CommitAppendSymbol(void *self, const void *symbol, int flag,
                                    const void *engine_cb) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        StdStrView v = parse_std_string(symbol);
        char buf[160];
        snprintf(buf, sizeof(buf), "CommitAppendSymbol ENG symbol-only #%d len=%zu head=%.8s",
                 ++n, v.len, v.data ? v.data : "");
        log_both(buf);
        if (orig_Board_CommitString != nullptr && v.len > 0) {
            g_allow_direct_commit.fetch_add(1);
            orig_Board_CommitString(self, symbol);
            g_allow_direct_commit.fetch_sub(1);
        }
        mark_skip_associate();
        clear_english_engine_state("CommitAppendSymbol");
        discard_preedit_once("CommitAppendSymbol");
        clear_english_candidate_state("CommitAppendSymbol");
        return;
    }
    if (orig_Board_CommitAppendSymbol) {
        orig_Board_CommitAppendSymbol(self, symbol, flag, engine_cb);
    }
}

void fake_Board_CommitSymbol(void *self, const void *symbol, int flag, const void *engine_cb) {
    if (should_apply_english_direct()) {
        static std::atomic<int> n{0};
        StdStrView v = parse_std_string(symbol);
        char buf[128];
        snprintf(buf, sizeof(buf), "CommitSymbol ENG #%d len=%zu head=%.8s", ++n, v.len,
                 v.data ? v.data : "");
        log_both(buf);
        // 走原 CommitSymbol 一般不拼 comp；仍 mark_skip 防联想
        if (orig_Board_CommitSymbol) {
            g_allow_direct_commit.fetch_add(1);
            orig_Board_CommitSymbol(self, symbol, flag, engine_cb);
            g_allow_direct_commit.fetch_sub(1);
        }
        mark_skip_associate();
        clear_english_engine_state("CommitSymbol");
        discard_preedit_once("CommitSymbol");
        clear_english_candidate_state("CommitSymbol");
        return;
    }
    if (orig_Board_CommitSymbol) {
        orig_Board_CommitSymbol(self, symbol, flag, engine_cb);
    }
}

CommitOutcomeAbi fake_DoCommit(void *self, const void *str, int flag, const void *a,
                               const void *b, const void *c, int64_t commit_id) {
    if (should_block_english_bulk_commit(str)) {
        mark_skip_associate();
        return CommitOutcomeAbi{0x4000000000000000ULL, 0, 0};
    }
    if (orig_DoCommit) {
        return orig_DoCommit(self, str, flag, a, b, c, commit_id);
    }
    return CommitOutcomeAbi{0x4000000000000000ULL, 0, 0};
}

/**
 * 剪贴板历史/工具栏条目上屏：内部走 InputModel::CommitString → DoCommit。
 * 英文 bulk 闸默认会吞多字符 alnum，这里整段授权放行。
 */
void fake_CommitClipboardCand(void *self, const void *str) {
    StdStrView v = parse_std_string(str);
    char buf[160];
    snprintf(buf, sizeof(buf), "clipboard CommitClipboardCand len=%zu head=%.24s", v.len,
             v.data ? v.data : "");
    log_both(buf);
    g_allow_direct_commit.fetch_add(1);
    if (orig_CommitClipboardCand) {
        orig_CommitClipboardCand(self, str);
    }
    g_allow_direct_commit.fetch_sub(1);
}

void fake_InputModel_SetInputMode(void *self, int mode, int a, int b, void *op, const void *outcome,
                                   void *op2, const void *done, const void *done2) {
    int before = current_input_mode();
    if (is_english_mode(before) && !is_english_mode(mode)) {
        clear_english_engine_state("SetInputMode-leave-eng-before");
        discard_preedit_once("SetInputMode-leave-eng-before");
    }
    if (orig_InputModel_SetInputMode) {
        orig_InputModel_SetInputMode(self, mode, a, b, op, outcome, op2, done, done2);
    }
    int after = current_input_mode();
    char buf[192];
    snprintf(buf, sizeof(buf),
             "DIAG SetInputMode arg=%d before=%d after=%d boardType=%d engArg=%d", mode, before,
             after, current_board_type(), is_english_mode(mode) ? 1 : 0);
    log_both(buf);
    diag_note_mode_change("InputModel::SetInputMode", mode, is_english_mode(mode));
}

void fake_WindowBoard_SetBoardTypeMode(void *self, int mode, int flag, void *op, const void *done) {
    int before = current_board_type();
    if (before == 2 && !is_english_mode(mode)) {
        clear_english_engine_state("SetBoardTypeMode-leave-eng-before");
        discard_preedit_once("SetBoardTypeMode-leave-eng-before");
    }
    if (orig_WindowBoard_SetBoardTypeMode) {
        orig_WindowBoard_SetBoardTypeMode(self, mode, flag, op, done);
    }
    int after = current_board_type();
    char buf[192];
    snprintf(buf, sizeof(buf),
             "DIAG SetBoardType(InputMode) arg=%d flag=%d boardTypeNow=%d inputMode=%d engArg=%d",
             mode, flag, after, current_input_mode(), is_english_mode(mode) ? 1 : 0);
    log_both(buf);
    // 注意：此处 arg 未必等于 InputMode 英文=2；只记日志，不用它改行为。
    diag_note_mode_change("WindowBoard::SetBoardType", mode, is_english_mode(mode));
    // 仅 input ready 后、且键盘类型真正切换时清词态；InitWindow 时 g_input_ready=false。
    if (before != 2 && after == 2) {
        discard_preedit_once("enter-eng-SetBoardType(InputMode)");
    }
}

void force_no_keep_composition(const char *reason) {
    if (InputModel_SetKeepComposition == nullptr || InputModel_GetInstance == nullptr) {
        return;
    }
    void *im = InputModel_GetInstance();
    if (im == nullptr) {
        return;
    }
    // 直接调原函数（若已 hook 则走 fake，仍强制 false）
    if (orig_SetKeepComposition) {
        orig_SetKeepComposition(im, 0);
    } else {
        InputModel_SetKeepComposition(im, 0);
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "force KeepComposition=0 reason=%s", reason ? reason : "?");
    log_both(buf);
}

void fake_SwitchBoard_OnButtonUp(void *self, uint64_t point) {
    char buf[160];
    snprintf(buf, sizeof(buf), "DIAG SwitchBoard OnButtonUp BEFORE board=%d mode=%d",
             current_board_type(), current_input_mode());
    log_both(buf);
    if (should_apply_english_direct()) {
        clear_english_engine_state("SwitchBoard-before");
        discard_preedit_once("SwitchBoard-before");
    }
    if (orig_SwitchBoard_OnButtonUp) {
        orig_SwitchBoard_OnButtonUp(self, point);
    }
    snprintf(buf, sizeof(buf), "DIAG SwitchBoard OnButtonUp AFTER board=%d mode=%d",
             current_board_type(), current_input_mode());
    log_both(buf);
    if (should_apply_english_direct()) {
        force_no_keep_composition("SwitchBoard");
        discard_preedit_once("SwitchBoard");
        clear_english_candidate_state("SwitchBoard");
    }
}

void fake_SwitchCnEn_OnButtonUp(void *self, uint64_t point) {
    char buf[192];
    snprintf(buf, sizeof(buf),
             "DIAG SwitchCnEn OnButtonUp BEFORE mode=%d boardType=%d behavior=%d",
             current_input_mode(), current_board_type(), current_keyboard_behavior());
    log_both(buf);
    if (should_apply_english_direct()) {
        clear_english_engine_state("SwitchCnEn-before");
        discard_preedit_once("SwitchCnEn-before");
        clear_english_candidate_state("SwitchCnEn-before");
    }
    if (orig_SwitchCnEn_OnButtonUp) {
        orig_SwitchCnEn_OnButtonUp(self, point);
    }
    snprintf(buf, sizeof(buf),
             "DIAG SwitchCnEn OnButtonUp AFTER mode=%d boardType=%d behavior=%d",
             current_input_mode(), current_board_type(), current_keyboard_behavior());
    log_both(buf);
    if (should_apply_english_direct()) {
        force_no_keep_composition("SwitchCnEn");
        // 进入英文后清掉旧中文拼音；离开英文时已在调用原切换逻辑前清完英文词态。
        // 切回中文后不得再 FinishPreedit/MarkSkip，否则会吞掉中文联想。
        discard_preedit_once("SwitchCnEn");
        clear_english_candidate_state("SwitchCnEn");
    }
}

bool hook_addr(const char *name, void *target, void *proxy, void **orig) {
    void *stub = shadowhook_hook_func_addr(target, proxy, orig);
    if (stub == nullptr) {
        char buf[192];
        snprintf(buf, sizeof(buf), "hook FAIL %s errno=%d %s", name, shadowhook_get_errno(),
                 shadowhook_to_errmsg(shadowhook_get_errno()));
        log_both(buf);
        return false;
    }
    char buf[160];
    snprintf(buf, sizeof(buf), "hook OK %s @%p", name, target);
    log_both(buf);
    return true;
}

}  // namespace

extern "C" int noensuggest_install_hooks(void) {
    if (g_ready.load()) {
        return 0;
    }
    bool expected = false;
    if (!g_installing.compare_exchange_strong(expected, true)) {
        return g_ready.load() ? 0 : -1;
    }

    log_both("noensuggest_install_hooks begin (ELF dynsym v32 shadowhook-unique)");
    g_hook_total_count = 0;
    g_hook_ok_count = 0;
    g_hook_fail_count = 0;
    g_hook_skip_count = 0;
    g_hook_fail_names[0] = '\0';
    g_hook_skip_names[0] = '\0';
    g_hook_status_map[0] = '\0';


    /**
     * 本模块每个 native 地址只安装一个代理，并在代理内通过 orig_* trampoline
     * 调用原函数，必须使用 unique 模式。
     *
     * 历史版本误用 shared 模式，却没有在所有代理入口调用
     * SHADOWHOOK_STACK_SCOPE/SHADOWHOOK_POP_STACK，也没有用 SHADOWHOOK_CALL_PREV。
     * ShadowHook 会因此保留当前线程的 proxy call state：同一 Hook 首次命中后，
     * 后续调用被当成循环重入并直接绕过全部代理。日志表现为各按键 Hook 通常只出现
     * “#1”，随后大小写字符重新进入 OIME 并持续累计隐藏 preedit。
     *
     * unique 模式与现有 orig_* 调用模型完全一致，也避免几十个代理遗漏栈清理。
     */
    int init_ret = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false);
    if (init_ret != 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "shadowhook_init failed ret=%d", init_ret);
        log_both(buf);
        g_installing.store(false);
        return init_ret;
    }

    if (!resolve_symbols()) {
        file_log("noensuggest_install_hooks FAIL resolve_symbols");
        ALOGI("noensuggest_install_hooks FAIL resolve_symbols");
        g_installing.store(false);
        return -2;
    }

    bool ok = true;
    auto do_hook = [&](const char *name, void *target, void *proxy, void **orig, bool required) {
        g_hook_total_count++;
        if (target == nullptr) {
            char buf[160];
            snprintf(buf, sizeof(buf), "%s %s (null target)", required ? "hook FAIL" : "hook SKIP",
                     name);
            log_both(buf);
            if (required) {
                ok = false;
                g_hook_fail_count++;
                append_hook_named_list(g_hook_fail_names, sizeof(g_hook_fail_names), name);
                append_hook_status(name, "fail");
            } else {
                g_hook_skip_count++;
                append_hook_named_list(g_hook_skip_names, sizeof(g_hook_skip_names), name);
                append_hook_status(name, "skip");
            }
            return;
        }
        if (hook_addr(name, target, proxy, orig)) {
            g_hook_ok_count++;
            append_hook_status(name, "ok");
            return;
        }
        g_hook_fail_count++;
        append_hook_named_list(g_hook_fail_names, sizeof(g_hook_fail_names), name);
        append_hook_status(name, "fail");
        if (required) {
            ok = false;
        }
    };

    do_hook("ButtonEnglishChar::OnButtonUp", sym_EngChar_OnButtonUp,
            reinterpret_cast<void *>(fake_OnButtonUp), reinterpret_cast<void **>(&orig_OnButtonUp),
            true);
    do_hook("ButtonChar::OnButtonUp", sym_BtnChar_OnButtonUp,
            reinterpret_cast<void *>(fake_ButtonChar_OnButtonUp),
            reinterpret_cast<void **>(&orig_ButtonChar_OnButtonUp), true);
    do_hook("ButtonChar::CommitInput", sym_BtnChar_CommitInput,
            reinterpret_cast<void *>(fake_ButtonChar_CommitInput),
            reinterpret_cast<void **>(&orig_ButtonChar_CommitInput), true);
    do_hook("BoardController::CommitKeycode", sym_Board_CommitKeycode,
            reinterpret_cast<void *>(fake_Board_CommitKeycode),
            reinterpret_cast<void **>(&orig_Board_CommitKeycode), false);
    do_hook("BoardController::PushCommitKeycode", sym_Board_PushCommitKeycode,
            reinterpret_cast<void *>(fake_Board_PushCommitKeycode),
            reinterpret_cast<void **>(&orig_Board_PushCommitKeycode), false);
    do_hook("InputModel::CommitKeycode", sym_InputModel_CommitKeycode,
            reinterpret_cast<void *>(fake_InputModel_CommitKeycode),
            reinterpret_cast<void **>(&orig_InputModel_CommitKeycode), true);
    do_hook("InputModel::PushCommitKeycode", sym_InputModel_PushCommitKeycode,
            reinterpret_cast<void *>(fake_InputModel_PushCommitKeycode),
            reinterpret_cast<void **>(&orig_InputModel_PushCommitKeycode), true);
    do_hook("InputModel::Impl::Input", sym_Impl_Input, reinterpret_cast<void *>(fake_Impl_Input),
            reinterpret_cast<void **>(&orig_Impl_Input), true);
    do_hook("InputModel::Impl::CommitStringAsync", sym_Impl_CommitString,
            reinterpret_cast<void *>(fake_Impl_CommitString),
            reinterpret_cast<void **>(&orig_Impl_CommitString), false);
    do_hook("InputModel::UpdateEnglishDirectInput", sym_OuterUpdateEnglishDirect,
            reinterpret_cast<void *>(fake_OuterUpdateEnglishDirect),
            reinterpret_cast<void **>(&orig_OuterUpdateEnglishDirect), true);
    do_hook("InputModel::Impl::UpdateEnglishDirectInput", sym_UpdateEnglishDirect,
            reinterpret_cast<void *>(fake_UpdateEnglishDirect),
            reinterpret_cast<void **>(&orig_UpdateEnglishDirect), false);
    do_hook("EnglishDirectInput::OnCommit", sym_EnglishDirect_OnCommit,
            reinterpret_cast<void *>(fake_EnglishDirect_OnCommit),
            reinterpret_cast<void **>(&orig_EnglishDirect_OnCommit), false);
    do_hook("InputModel::RunCharKey", sym_RunCharKey, reinterpret_cast<void *>(fake_RunCharKey),
            reinterpret_cast<void **>(&orig_RunCharKey), true);
    do_hook("InputModel::CommitCharSymbol", sym_CommitCharSymbol,
            reinterpret_cast<void *>(fake_CommitCharSymbol),
            reinterpret_cast<void **>(&orig_CommitCharSymbol), true);
    do_hook("InputModel::OnUpdateEnglish26PreCommit", sym_OnUpdateEnglishPreCommit,
            reinterpret_cast<void *>(fake_OnUpdateEnglishPreCommit),
            reinterpret_cast<void **>(&orig_OnUpdateEnglishPreCommit), false);
    do_hook("ButtonEnglishPushCommit::OnButtonUp", sym_PushCommit_OnButtonUp,
            reinterpret_cast<void *>(fake_PushCommit_OnButtonUp),
            reinterpret_cast<void **>(&orig_PushCommit_OnButtonUp), false);
    do_hook("ButtonChar::OnButtonLongPress", sym_BtnChar_LongPress,
            reinterpret_cast<void *>(fake_ButtonChar_LongPress),
            reinterpret_cast<void **>(&orig_ButtonChar_LongPress), false);
    do_hook("English26Layout::OnButtonEnglishCharClicked", sym_English26_Clicked,
            reinterpret_cast<void *>(fake_English26_Clicked),
            reinterpret_cast<void **>(&orig_English26_Clicked), true);
    do_hook("English26Layout::OnSelectionUpdated", sym_English26_OnSelectionUpdated,
            reinterpret_cast<void *>(fake_English26_OnSelectionUpdated),
            reinterpret_cast<void **>(&orig_English26_OnSelectionUpdated), false);
    do_hook("Jni_DoUpClearAction", sym_Jni_DoUpClearAction,
            reinterpret_cast<void *>(fake_Jni_DoUpClearAction),
            reinterpret_cast<void **>(&orig_Jni_DoUpClearAction), false);
    do_hook("InputBoxScreenModel::UpClear", sym_InputBoxScreen_UpClear,
            reinterpret_cast<void *>(fake_InputBoxScreen_UpClear),
            reinterpret_cast<void **>(&orig_InputBoxScreen_UpClear), false);
    do_hook("InputBoxTranslateModel::UpClear", sym_InputBoxTranslate_UpClear,
            reinterpret_cast<void *>(fake_InputBoxTranslate_UpClear),
            reinterpret_cast<void **>(&orig_InputBoxTranslate_UpClear), false);
    do_hook("TranslateModel::DelayRefreshResponse", sym_Translate_DelayRefreshResponse,
            reinterpret_cast<void *>(fake_Translate_DelayRefreshResponse),
            reinterpret_cast<void **>(&orig_Translate_DelayRefreshResponse), false);
    do_hook("ButtonBackspace::OnButtonDown", sym_Backspace_OnButtonDown,
            reinterpret_cast<void *>(fake_Backspace_OnButtonDown),
            reinterpret_cast<void **>(&orig_Backspace_OnButtonDown), false);
    do_hook("ButtonBackspace::ShowUpClear", sym_Backspace_ShowUpClear,
            reinterpret_cast<void *>(fake_Backspace_ShowUpClear),
            reinterpret_cast<void **>(&orig_Backspace_ShowUpClear), false);
    do_hook("ButtonBackspace::OnButtonUp", sym_Backspace_OnButtonUp,
            reinterpret_cast<void *>(fake_Backspace_OnButtonUp),
            reinterpret_cast<void **>(&orig_Backspace_OnButtonUp), false);
    do_hook("ButtonSpace::OnButtonUpHandler", sym_Space_OnButtonUp,
            reinterpret_cast<void *>(fake_Space_OnButtonUp),
            reinterpret_cast<void **>(&orig_Space_OnButtonUp), true);
    do_hook("CandidateToolbarCenter::UpdateCandidateDisplay", sym_Cand_UpdateDisplay,
            reinterpret_cast<void *>(fake_Cand_UpdateDisplay),
            reinterpret_cast<void **>(&orig_Cand_UpdateDisplay), false);
    do_hook("CandidateToolbarCenter::UpdateCandidate", sym_Cand_UpdateCandidate,
            reinterpret_cast<void *>(fake_Cand_UpdateCandidate),
            reinterpret_cast<void **>(&orig_Cand_UpdateCandidate), false);
    do_hook("CandidateToolbarCenter::OnAssociated", sym_Cand_OnAssociated,
            reinterpret_cast<void *>(fake_Cand_OnAssociated),
            reinterpret_cast<void **>(&orig_Cand_OnAssociated), false);
    do_hook("CandidateToolbarCenter::UpdateComposition", sym_Cand_UpdateComposition,
            reinterpret_cast<void *>(fake_Cand_UpdateComposition),
            reinterpret_cast<void **>(&orig_Cand_UpdateComposition), false);
    do_hook("CandidateRefreshManager::NotifyRefreshListener", sym_CandidateRefresh_Notify,
            reinterpret_cast<void *>(fake_CandidateRefresh_Notify),
            reinterpret_cast<void **>(&orig_CandidateRefresh_Notify), false);
    do_hook("CandidateRefreshManager::NotifyCommitStringListeners",
            sym_CandidateRefresh_NotifyCommit,
            reinterpret_cast<void *>(fake_CandidateRefresh_NotifyCommit),
            reinterpret_cast<void **>(&orig_CandidateRefresh_NotifyCommit), false);
    do_hook("CandidateContainerCenter::BuildAndPushAndroidSnapshot",
            sym_CandidateContainer_Snapshot,
            reinterpret_cast<void *>(fake_CandidateContainer_Snapshot),
            reinterpret_cast<void **>(&orig_CandidateContainer_Snapshot), true);
    do_hook("CandidateCompositionCenter::UpdateComp", sym_CandidateComposition_Update,
            reinterpret_cast<void *>(fake_CandidateComposition_Update),
            reinterpret_cast<void **>(&orig_CandidateComposition_Update), false);
    do_hook("InputModel::Associate", sym_AssociateOuter,
            reinterpret_cast<void *>(fake_AssociateOuter),
            reinterpret_cast<void **>(&orig_AssociateOuter), true);
    do_hook("InputModel::Impl::AssociateAsync#1", sym_ImplAssociate1,
            reinterpret_cast<void *>(fake_ImplAssociate1),
            reinterpret_cast<void **>(&orig_ImplAssociate1), false);
    do_hook("InputModel::Impl::AssociateAsync#2", sym_ImplAssociate2,
            reinterpret_cast<void *>(fake_ImplAssociate2),
            reinterpret_cast<void **>(&orig_ImplAssociate2), false);
    do_hook("InputModel::AssociateSelectText", sym_AssociateSelectText,
            reinterpret_cast<void *>(fake_AssociateSelectText),
            reinterpret_cast<void **>(&orig_AssociateSelectText), true);
    do_hook("InputModel::Impl::AssociateSelectTextAsync", sym_ImplAssociateSelectText,
            reinterpret_cast<void *>(fake_ImplAssociateSelectText),
            reinterpret_cast<void **>(&orig_ImplAssociateSelectText), false);
    do_hook("InputModel::OnAssociate", sym_OnAssociate, reinterpret_cast<void *>(fake_OnAssociate),
            reinterpret_cast<void **>(&orig_OnAssociate), false);
    do_hook("BoardController::Associate", sym_BoardAssociate,
            reinterpret_cast<void *>(fake_BoardAssociate),
            reinterpret_cast<void **>(&orig_BoardAssociate), false);
    do_hook("BoardController::FinishPreedit", sym_Board_FinishPreedit,
            reinterpret_cast<void *>(fake_Board_FinishPreedit),
            reinterpret_cast<void **>(&orig_Board_FinishPreedit), true);
    do_hook("BoardController::UpdatePreedit", sym_Board_UpdatePreedit,
            reinterpret_cast<void *>(fake_Board_UpdatePreedit),
            reinterpret_cast<void **>(&orig_Board_UpdatePreedit), false);
    do_hook("KeyboardCallbackImpl::UpdatePreedit", sym_Callback_UpdatePreedit,
            reinterpret_cast<void *>(fake_Callback_UpdatePreedit),
            reinterpret_cast<void **>(&orig_Callback_UpdatePreedit), true);
    do_hook("BoardController::CommitString", sym_Board_CommitString,
            reinterpret_cast<void *>(fake_Board_CommitString),
            reinterpret_cast<void **>(&orig_Board_CommitString), true);
    do_hook("BoardController::CommitAppendSymbol", sym_Board_CommitAppendSymbol,
            reinterpret_cast<void *>(fake_Board_CommitAppendSymbol),
            reinterpret_cast<void **>(&orig_Board_CommitAppendSymbol), true);
    do_hook("BoardController::CommitSymbol", sym_Board_CommitSymbol,
            reinterpret_cast<void *>(fake_Board_CommitSymbol),
            reinterpret_cast<void **>(&orig_Board_CommitSymbol), false);
    do_hook("KeyboardCallbackImpl::CommitToJava", sym_DoCommit,
            reinterpret_cast<void *>(fake_DoCommit), reinterpret_cast<void **>(&orig_DoCommit),
            true);
    do_hook("CandidateContainerCenter::CommitClipboardCand", sym_CommitClipboardCand,
            reinterpret_cast<void *>(fake_CommitClipboardCand),
            reinterpret_cast<void **>(&orig_CommitClipboardCand), false);
    do_hook("InputModel::SetInputMode", sym_InputModel_SetInputMode,
            reinterpret_cast<void *>(fake_InputModel_SetInputMode),
            reinterpret_cast<void **>(&orig_InputModel_SetInputMode), false);
    do_hook("WindowBoardView::SetBoardType(InputMode)", sym_WindowBoard_SetBoardTypeMode,
            reinterpret_cast<void *>(fake_WindowBoard_SetBoardTypeMode),
            reinterpret_cast<void **>(&orig_WindowBoard_SetBoardTypeMode), false);
    do_hook("ButtonSwitchChineseEnglish::OnButtonUp", sym_SwitchCnEn_OnButtonUp,
            reinterpret_cast<void *>(fake_SwitchCnEn_OnButtonUp),
            reinterpret_cast<void **>(&orig_SwitchCnEn_OnButtonUp), false);
    do_hook("ButtonSwitchBoard::OnButtonUp", sym_SwitchBoard_OnButtonUp,
            reinterpret_cast<void *>(fake_SwitchBoard_OnButtonUp),
            reinterpret_cast<void **>(&orig_SwitchBoard_OnButtonUp), false);
    // 函数短于 inline hook 所需的 16 字节，不安装代理；force_no_keep_composition 直接调用。
    log_both("skip inline hook InputModel::SetKeepCompositionOnEnglishSwitch (8-byte thunk)");

    {
        char buf[160];
        snprintf(buf, sizeof(buf), "DIAG install snapshot mode=%d boardType=%d",
                 current_input_mode(), current_board_type());
        log_both(buf);
    }

    if (ok && orig_OnButtonUp != nullptr && orig_Board_CommitString != nullptr &&
        orig_Board_CommitAppendSymbol != nullptr) {
        g_ready.store(true);
        {
            char sbuf[192];
            snprintf(sbuf, sizeof(sbuf),
                     "noensuggest_install_hooks SUCCESS ok=%d total=%d fail=%d skip=%d behavior=0x%zx",
                     g_hook_ok_count, g_hook_total_count, g_hook_fail_count, g_hook_skip_count,
                     g_behavior_off);
            file_log(sbuf);
            log_both(sbuf);
            ALOGI("%s", sbuf);
        }
        g_installing.store(false);
        return 0;
    }

    {
        char fbuf[480];
        snprintf(fbuf, sizeof(fbuf), "noensuggest_install_hooks FAIL fail=%d names=%s",
                 g_hook_fail_count, g_hook_fail_names);
        file_log(fbuf);
        ALOGI("%s", fbuf);
    }
    log_both("noensuggest_install_hooks FAIL");
    g_installing.store(false);
    return -3;
}

extern "C" int noensuggest_is_ready(void) {
    return g_ready.load() ? 1 : 0;
}

extern "C" void noensuggest_set_logging_enabled(int enabled) {
    g_logging_enabled.store(enabled != 0);
}

extern "C" void noensuggest_clear_english_typing_buffer(void) {
    if (!g_ready.load()) {
        return;
    }
    // Java/Xposed 调用栈中直接 InputModel::Clear 会让 libkeyboard 的 FindClass
    // 使用模块 ClassLoader 并 SIGABRT；这里只做不会回调 KeyboardJni 的清理。
    discard_preedit_once("jni-clear");
    clear_english_candidate_state("jni-clear");
}

extern "C" void noensuggest_mark_input_ready(int ready) {
    bool v = ready != 0;
    g_input_ready.store(v);
    char buf[64];
    snprintf(buf, sizeof(buf), "input_ready=%d", v ? 1 : 0);
    log_both(buf);
}

extern "C" void noensuggest_force_password_box(int enable) {
    if (!g_ready.load()) {
        return;
    }
    if (InputBoxScreenModel_GetInstance == nullptr || InputBoxScreenModel_SetPasswordBox == nullptr) {
        log_both("forcePasswordBox helpers null");
        return;
    }
    void *box = InputBoxScreenModel_GetInstance();
    if (box == nullptr) {
        log_both("forcePasswordBox InputBox null");
        return;
    }
    int before = InputBoxScreenModel_IsPasswordBox ? InputBoxScreenModel_IsPasswordBox(box) : -1;
    InputBoxScreenModel_SetPasswordBox(box, enable ? 1 : 0);
    int after = InputBoxScreenModel_IsPasswordBox ? InputBoxScreenModel_IsPasswordBox(box) : -1;
    char buf[128];
    snprintf(buf, sizeof(buf), "forcePasswordBox enable=%d before=%d after=%d", enable, before,
             after);
    log_both(buf);
}

extern "C" int noensuggest_is_english_ui(void) {
    if (!g_ready.load()) {
        return 0;
    }
    return is_english_ui() ? 1 : 0;
}

extern "C" int noensuggest_is_translate_active(void) {
    if (!g_ready.load()) {
        return 0;
    }
    return is_translate_panel_active() ? 1 : 0;
}

extern "C" int noensuggest_should_apply_english_direct(void) {
    if (!g_ready.load()) {
        return 0;
    }
    return should_apply_english_direct() ? 1 : 0;
}

extern "C" int noensuggest_is_allow_direct_commit(void) {
    return g_allow_direct_commit.load() > 0 ? 1 : 0;
}

extern "C" int noensuggest_get_board_type(void) {
    if (!g_ready.load()) {
        return -1;
    }
    return current_board_type();
}

extern "C" int noensuggest_get_input_mode(void) {
    if (!g_ready.load()) {
        return -1;
    }
    return current_input_mode();
}

extern "C" int noensuggest_get_keyboard_behavior(void) {
    if (!g_ready.load()) {
        return -1;
    }
    return current_keyboard_behavior();
}

extern "C" int noensuggest_hook_ok_count(void) {
    return g_hook_ok_count;
}

extern "C" int noensuggest_hook_total_count(void) {
    return g_hook_total_count;
}

extern "C" int noensuggest_hook_fail_count(void) {
    return g_hook_fail_count;
}

extern "C" const char *noensuggest_hook_fail_names(void) {
    return g_hook_fail_names;
}

extern "C" const char *noensuggest_hook_skip_names(void) {
    return g_hook_skip_names;
}

extern "C" const char *noensuggest_hook_status_map(void) {
    return g_hook_status_map;
}


extern "C" size_t noensuggest_behavior_offset(void) {
    return g_behavior_off;
}


