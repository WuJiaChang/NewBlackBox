/*
 * SelfGuard: 对抗加固壳"检测到环境异常就自杀"（爱加密 libijmdetect-drisk 等）。
 *
 * 真机实测（com.mobile.zcfwnew，爱加密加固）：壳在 Application 初始化时做进程内
 * 注入检测，然后 kill(getpid(), SIGKILL) 自杀（dumpsys exit-info: exit_self status=9），
 * Java 层的崩溃/退出钩子全部来不及触发。
 *
 * 策略：
 *  1. 拦截 kill/tgkill/abort/exit/_exit —— 对"杀死自己"的调用记日志并吞掉，进程存活；
 *  2. pthread_create 记录线程起点「模块+偏移」与创建者堆栈 —— 识别检测线程
 *     （已知 libijmdetect-drisk.so 的检测线程入口在若干固定偏移）；
 *  3. SIGSEGV/SIGABRT/SIGBUS/SIGILL 兜底记录后按默认处理，保证意外死亡也留下证据。
 *
 * 日志三路输出：__android_log、独立文件（Java 侧传入路径）、JNI 回调进
 * NativeCore.nativeLog -> CrashFileReporter（与黑匣子 trace 同文件）。
 */
#include <android/log.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <sys/ucontext.h>
#include <sys/syscall.h>
#include <unwind.h>
#include <jni.h>
#include "Dobby/dobby.h"
#include "xdl.h"
#include "Hook/DriskProbe.h"

#define LOG_TAG "BBoxSelfGuard"
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

static char g_log_path[512] = {0};
extern "C" const char *sg_get_log_path() { return g_log_path; }
static JavaVM *g_vm = nullptr;
static jclass g_native_core_cls = nullptr;
static jmethodID g_native_log_mid = nullptr;
static __thread int g_in_guard = 0;
static int g_event_count = 0;
static int g_thread_log_count = 0;

// ---------------------------------------------------------------- log

static int g_raw_log_fd = -1;

// 异步信号安全日志：预开 fd + write()，禁止 malloc/JNI/锁（信号处理器专用）
#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

static void sg_log_raw(const char *fmt, ...) {
    if (__sync_add_and_fetch(&g_event_count, 1) > 400) return; // 防刷屏
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int) sizeof(buf) - 1) n = (int) sizeof(buf) - 1;
    buf[n] = '\n';
    if (g_raw_log_fd < 0 && g_log_path[0]) {
        g_raw_log_fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    if (g_raw_log_fd >= 0) {
        ssize_t ignored = write(g_raw_log_fd, buf, (size_t) n + 1);
        (void) ignored;
    }
}

static void sg_log(const char *fmt, ...) {
    if (__sync_add_and_fetch(&g_event_count, 1) > 400) return; // 防刷屏
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LOGW("%s", buf);
    if (g_log_path[0]) {
        int fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            dprintf(fd, "%s\n", buf);
            close(fd);
        }
    }
    if (g_vm != nullptr && g_native_log_mid != nullptr && !g_in_guard) {
        g_in_guard = 1;
        JNIEnv *env = nullptr;
        bool attached = false;
        if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (g_vm->AttachCurrentThread(&env, nullptr) == 0) attached = true;
        }
        if (env != nullptr && g_native_core_cls != nullptr) {
            jstring s = env->NewStringUTF(buf);
            if (s != nullptr) {
                env->CallStaticVoidMethod(g_native_core_cls, g_native_log_mid, s);
                env->DeleteLocalRef(s);
            }
        }
        if (attached) g_vm->DetachCurrentThread();
        g_in_guard = 0;
    }
}

struct BtState {
    void **frames;
    int count;
    int max;
};

static _Unwind_Reason_Code bt_cb(struct _Unwind_Context *ctx, void *arg) {
    auto *s = static_cast<BtState *>(arg);
    if (s->count < s->max) {
        s->frames[s->count++] = reinterpret_cast<void *>(_Unwind_GetIP(ctx));
    }
    return _URC_NO_REASON;
}

static void log_backtrace(const char *tag) {
    void *frames[12];
    BtState s{frames, 0, 12};
    _Unwind_Backtrace(bt_cb, &s);
    for (int i = 0; i < s.count; i++) {
        Dl_info info;
        char sym[288];
        if (dladdr(frames[i], &info) && info.dli_fname != nullptr) {
            const char *base = strrchr(info.dli_fname, '/');
            base = base != nullptr ? base + 1 : info.dli_fname;
            snprintf(sym, sizeof(sym), "%s+0x%lx",
                     base, (unsigned long) ((uintptr_t) frames[i] - (uintptr_t) info.dli_fbase));
        } else {
            snprintf(sym, sizeof(sym), "%p", frames[i]);
        }
        sg_log("  [%s]#%d %s", tag, i, sym);
    }
}

static bool is_fatal_signal(int sig) {
    // 只吞"自杀"惯用信号（kill(self, SIGKILL) / abort 的 SIGABRT），其余放行保语义
    return sig == SIGKILL || sig == SIGABRT;
}

// ---------------------------------------------------------------- hooks

static int (*orig_kill)(pid_t, int) = nullptr;
static int (*orig_tgkill)(pid_t, pid_t, int) = nullptr;
static void (*orig_abort)(void) = nullptr;
static void (*orig_exit)(int) = nullptr;
static void (*orig__exit)(int) = nullptr;
static void (*orig__Exit)(int) = nullptr;
static long (*orig_syscall)(long, ...) = nullptr;
static int (*orig_pthread_create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) = nullptr;

static int my_kill(pid_t pid, int sig) {
    if (pid == getpid() && is_fatal_signal(sig)) {
        sg_log("[SELF-KILL] kill(self, %d) swallowed", sig);
        log_backtrace("kill");
        return 0;
    }
    return orig_kill != nullptr ? orig_kill(pid, sig) : -1;
}

static int my_tgkill(pid_t tgid, pid_t tid, int sig) {
    if (tgid == getpid() && is_fatal_signal(sig)) {
        sg_log("[SELF-KILL] tgkill(tid=%d, %d) swallowed", tid, sig);
        log_backtrace("tgkill");
        return 0;
    }
    return orig_tgkill != nullptr ? orig_tgkill(tgid, tid, sig) : -1;
}

static void my_abort(void) {
    // 只记不吞：abort/exit 的正常语义必须保留，防回归
    sg_log("[SELF-KILL] abort() observed, forwarding");
    log_backtrace("abort");
    if (orig_abort != nullptr) orig_abort();
}

static void my_exit(int code) {
    sg_log("[SELF-KILL] exit(%d) observed caller=%p, forwarding", code, __builtin_return_address(0));
    log_backtrace("exit");
    if (orig_exit != nullptr) orig_exit(code);
}

static void my__exit(int code) {
    sg_log("[SELF-KILL] _exit(%d) observed caller=%p, forwarding", code, __builtin_return_address(0));
    log_backtrace("_exit");
    if (orig__exit != nullptr) orig__exit(code);
}

static void my__Exit(int code) {
    sg_log("[SELF-KILL] _Exit(%d) observed caller=%p, forwarding", code, __builtin_return_address(0));
    log_backtrace("_Exit");
    if (orig__Exit != nullptr) orig__Exit(code);
}

// 20261218m: 裸 syscall() 自杀路径（爱加密壳绕过 libc exit 包装直接 syscall(94)）。
// 只记录不改变语义；真正的 inline svc 仍抓不到（那需要 seccomp 拦 exit_group，会误伤子进程）。
static long my_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    if (nr == __NR_exit || nr == __NR_exit_group || nr == __NR_kill || nr == __NR_tkill
        || nr == __NR_tgkill) {
        sg_log_raw("[SYSCALL] nr=%ld a0=%ld a1=%ld a2=%ld tid=%d caller=%p",
                   nr, a0, a1, a2, (int) syscall(__NR_gettid), __builtin_return_address(0));
    }
    return orig_syscall != nullptr ? orig_syscall(nr, a0, a1, a2, a3, a4, a5) : -1;
}

// 爱加密壳的"处决线程"（实测 libexec.so+0x6a6b8 线程在检测后调用 kill/brk 自杀）。
// 定点替换成常驻空转线程：保留线程存在假象，检测逻辑不再执行（CSDN 方案）。
static void *sg_benign_thread(void *arg) {
    (void) arg;
    for (;;) {
        struct timespec ts = {3600, 0};
        nanosleep(&ts, nullptr);
    }
    return nullptr;
}

static int my_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                             void *(*start_routine)(void *), void *arg) {
    Dl_info info;
    char desc[288];
    unsigned long off = 0;
    const char *base = nullptr;
    if (dladdr(reinterpret_cast<void *>(start_routine), &info) && info.dli_fname != nullptr) {
        base = strrchr(info.dli_fname, '/');
        base = base != nullptr ? base + 1 : info.dli_fname;
        off = (unsigned long) ((uintptr_t) start_routine - (uintptr_t) info.dli_fbase);
        snprintf(desc, sizeof(desc), "%s+0x%lx", base, off);
    } else {
        snprintf(desc, sizeof(desc), "%p", reinterpret_cast<void *>(start_routine));
    }
    if (base != nullptr && strcmp(base, "libexec.so") == 0 &&
        (off == 0x6a6b8UL || off == 0x62b48UL)) { // 0x62b48=检测/处决, 0x6a6b8=处决
        sg_log("[THREAD-NEUTER] %s replaced with benign loop", desc);
        start_routine = sg_benign_thread;
    }
    if (g_thread_log_count < 120) {
        g_thread_log_count++;
        sg_log("[THREAD] start=%s", desc);
    }
    return orig_pthread_create != nullptr
           ? orig_pthread_create(thread, attr, start_routine, arg) : -1;
}

// 信号兜底：冷门自杀信号 {STKFLT,XCPU,XFSZ,VTALRM,PROF,IO,PWR,TRAP} 记录后吞掉；
// 真崩溃信号 {SEGV,ABRT,BUS,ILL,FPE} 记录后重抛；USR1/USR2 等不动（SDK 线程唤醒依赖）
static void sg_signal_handler(int sig, siginfo_t *info, void *ucontext) {
    bool fatal = (sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS || sig == SIGILL
                  || sig == SIGFPE || sig == SIGTERM);
    void *pc = nullptr;
    void *lr = nullptr;
    void *sp = nullptr;
    if (ucontext != nullptr) {
        const ucontext_t *uc = reinterpret_cast<const ucontext_t *>(ucontext);
#if defined(__aarch64__)
        pc = reinterpret_cast<void *>(uc->uc_mcontext.pc);
        lr = reinterpret_cast<void *>(uc->uc_mcontext.regs[30]);
        sp = reinterpret_cast<void *>(uc->uc_mcontext.sp);
#elif defined(__arm__)
        pc = reinterpret_cast<void *>(uc->uc_mcontext.arm_pc);
        lr = reinterpret_cast<void *>(uc->uc_mcontext.arm_lr);
        sp = reinterpret_cast<void *>(uc->uc_mcontext.arm_sp);
#elif defined(__x86_64__)
        pc = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_RIP]);
        lr = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_RBP]);
        sp = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_RSP]);
#elif defined(__i386__)
        pc = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_EIP]);
        lr = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_EBP]);
        sp = reinterpret_cast<void *>(uc->uc_mcontext.gregs[REG_ESP]);
#endif
    }
    sg_log_raw("[SIGNAL] sig=%d code=%d addr=%p tid=%d spid=%d pc=%p lr=%p sp=%p %s",
               sig,
               info != nullptr ? info->si_code : 0,
               info != nullptr ? info->si_addr : nullptr,
               (int) syscall(__NR_gettid),
               info != nullptr ? (int) info->si_pid : 0,
               pc, lr, sp,
               fatal ? "fatal, re-raise default" : "swallowed");
    // 20261218f: 第二行解析模块+偏移。dladdr 非异步信号安全，放在裸写之后，
    // 万一 linker 锁死，第一行原始寄存器也已落盘。
    {
        char pmod[160];
        char lmod[160];
        pmod[0] = 0;
        lmod[0] = 0;
        Dl_info di;
        if (pc != nullptr && dladdr(pc, &di) && di.dli_fname != nullptr) {
            const char *b = strrchr(di.dli_fname, '/');
            b = b != nullptr ? b + 1 : di.dli_fname;
            snprintf(pmod, sizeof(pmod), "%s+0x%lx", b,
                     (unsigned long) ((uintptr_t) pc - (uintptr_t) di.dli_fbase));
        }
        if (lr != nullptr && dladdr(lr, &di) && di.dli_fname != nullptr) {
            const char *b = strrchr(di.dli_fname, '/');
            b = b != nullptr ? b + 1 : di.dli_fname;
            snprintf(lmod, sizeof(lmod), "%s+0x%lx", b,
                     (unsigned long) ((uintptr_t) lr - (uintptr_t) di.dli_fbase));
        }
        sg_log_raw("[SIGNAL-MOD] sig=%d tid=%d pc=%s lr=%s", sig,
                   (int) syscall(__NR_gettid),
                   pmod[0] ? pmod : "?", lmod[0] ? lmod : "?");
    }
    if (fatal) {
        // 20261218g: seccomp 已在内核层锁住致命信号的 rt_sigaction，进程内无法恢复 SIG_DFL。
        // 直接 exit_group(128+sig) 结束，避免 raise 回到本处理器无限循环。
        // 20261218q: build p 复测里进程在 setup17 -1 后 ~28ms 静默消失，[SIGNAL] 只写进
        // native_log.txt，Java 侧 150ms 轮询的 [NLOG] 镜像来不及搬进 trace（exit_group
        // 立刻收掉进程）。致命信号后先等 700ms 让镜像线程把这行抄进 trace，再退出。
        // 信号处理器里只走裸 syscall（nanosleep/exit_group），不碰 malloc/JNI/锁。
        struct timespec delay;
        delay.tv_sec = 0;
        delay.tv_nsec = 700000000L;
        syscall(__NR_nanosleep, &delay, nullptr);
        syscall(__NR_exit_group, 128 + sig);
        for (;;) {
            pause();
        }
    }
    // 吞掉，进程继续
}

static void install_signal_fallback() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sg_signal_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    // 冷门自杀信号：吞掉（正常 App/SDK 不使用）
    sigaction(SIGTRAP, &sa, nullptr);
#ifdef SIGSTKFLT
    sigaction(SIGSTKFLT, &sa, nullptr);
#endif
    sigaction(SIGXCPU, &sa, nullptr);
    sigaction(SIGXFSZ, &sa, nullptr);
    sigaction(SIGVTALRM, &sa, nullptr);
    sigaction(SIGPROF, &sa, nullptr);
    sigaction(SIGIO, &sa, nullptr);
    sigaction(SIGPWR, &sa, nullptr);
    // 20261218g: 外部 SIGTERM（系统/别的进程）默认动作静默退出；装上处理器留 [SIGNAL] 再退
    sigaction(SIGTERM, &sa, nullptr);
    // 真崩溃信号：记录后重抛
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}

/**
 * 20261218c/f: 信号处理器被后来者（爱加密壳/Bugly/ART 等）覆盖后，真崩溃会走 bionic 的
 * debuggerd 处理器（logcat 只留 "failed to connect to tombstoned"），我们的 [SIGNAL] 落不了盘。
 * 双保险：
 *  1. 拦截 sigaction：真崩溃信号/SIGSYS 的自定义处理器只允许我们自己的，谁想换都记
 *     [SIGACT-BLOCK]（带调用方模块+偏移）并拒绝；SIG_DFL/SIG_IGN 仍放行（我们的重抛要用）。
 *  2. 看门狗线程 100ms 巡检 6 路信号 + SIGSYS，兜住绕过 sigaction 符号的覆盖。
 */
static void (*g_sigsys_handler)(int, siginfo_t *, void *) = nullptr;
// 20261218h: 第三方（libgui 等）也要装 SIGSYS 处理器（每帧都试一次，之前被我们一律拦截
// 导致刷屏 + 语义丢失）。改为不让它换掉我们的内核处理器，而是把它的 handler 存下来，
// 由 sg_syscall_handler 在非 seccomp trap 的 SIGSYS 上链式转发。
static void (*volatile g_sigsys_third)(int, siginfo_t *, void *) = nullptr;
static bool g_sig_guard_ready = false;

static const char *handler_desc(void *p, char *buf, size_t cap) {
    buf[0] = 0;
    if (p == nullptr) {
        snprintf(buf, cap, "null");
        return buf;
    }
    Dl_info di;
    if (dladdr(p, &di) && di.dli_fname != nullptr) {
        const char *b = strrchr(di.dli_fname, '/');
        b = b != nullptr ? b + 1 : di.dli_fname;
        snprintf(buf, cap, "%s+0x%lx", b,
                 (unsigned long) ((uintptr_t) p - (uintptr_t) di.dli_fbase));
    } else {
        snprintf(buf, cap, "%p", p);
    }
    return buf;
}

static void rearm_one(int sig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    if (sig == SIGSYS) {
        if (g_sigsys_handler == nullptr) return;
        sa.sa_sigaction = g_sigsys_handler;
    } else {
        sa.sa_sigaction = sg_signal_handler;
    }
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
}

static void check_signal_handlers(const char *why) {
    static const int fatal_sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(fatal_sigs) / sizeof(fatal_sigs[0]); i++) {
        int sig = fatal_sigs[i];
        struct sigaction cur;
        memset(&cur, 0, sizeof(cur));
        if (sigaction(sig, nullptr, &cur) != 0) continue;
        bool ours = cur.sa_sigaction == sg_signal_handler && (cur.sa_flags & SA_SIGINFO) != 0;
        if (ours) continue;
        char od[192];
        handler_desc(reinterpret_cast<void *>(cur.sa_sigaction), od, sizeof(od));
        sg_log("[SIGNAL-REARM] why=%s sig=%d old=%s oldp=%p flags=0x%x",
               why, sig, od, reinterpret_cast<void *>(cur.sa_sigaction), cur.sa_flags);
        rearm_one(sig);
    }
    // 20261218h: SIGSYS 的内核处理器只由本文件安装，第三方安装走 my_sigaction 链式保存，
    // 不再由看门狗巡检/重装（旧逻辑会让 my_sigaction 查询返回第三方 handler 而每 100ms 误报）。
}

static void *sg_signal_watchdog(void *arg) {
    (void) arg;
    for (;;) {
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, nullptr);
        check_signal_handlers("watchdog");
    }
    return nullptr;
}

// 20261218o: 由心跳线程周期扫描 /proc/self/maps，给新出现的 /data/*.so 可执行段
// 叠加一层只拦 exit_group 的 seccomp 过滤器（见下文 sg_arm_exit_trap_tick）。
static void sg_arm_exit_trap_tick();
// 20261230o: drisk 裸 syscall 的 seccomp 过滤器（按路径在 SIGSYS 中伪装）
extern "C" void drisk_code_range(uintptr_t *lo, uintptr_t *hi);
extern "C" int drisk_syscall_filter(uintptr_t pc, int nr, uint64_t *regs);
extern "C" void sg_arm_drisk_syscall_tick();

// 20261218g: 每秒一行 [ALIVE] 直接落 native_log，精确标出进程死亡时刻（不受事件上限影响）
static void *sg_heartbeat(void *arg) {
    (void) arg;
    int fd = -1;
    for (int tick = 1; tick <= 180; tick++) {
        struct timespec ts = {1, 0};
        nanosleep(&ts, nullptr);
        if (fd < 0 && g_log_path[0]) {
            fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        }
        if (fd >= 0) {
            char b[64];
            int n = snprintf(b, sizeof(b), "[ALIVE] pid=%d tick=%d\n", (int) getpid(), tick);
            if (n > 0) {
                ssize_t ignored = write(fd, b, (size_t) n);
                (void) ignored;
            }
        }
        sg_arm_exit_trap_tick();
        sg_arm_drisk_syscall_tick();
        // 20261230a: drisk 探针（ncirv / getPhoneRiskInfo 返回值与上报字段）
        DriskProbe::tick(nullptr);
    }
    return nullptr;
}

// ---------------------------------------------------------------- seccomp 守护
// 壳（爱加密 libexec.so）用裸 svc 指令发 SIGKILL 自杀，绕过 libc 层 hook 且 SIGKILL
// 不可捕获。seccomp-BPF 在内核层拦截"杀自己"的 kill/tgkill syscall → SIGSYS 陷阱，
// 处理器记日志并跳过该指令（伪装成功），进程存活。
//
// 20261217a 修复（真机日志定位）：
//  - 旧版 v6 对 exit/exit_group 状态≠0 一律 TRAP，且 kill/tkill/tgkill 不校目标 pid。
//    seccomp 过滤器会被 fork/exec 子进程继承，但子进程 exec 后 SIGSYS 处理器被内核
//    重置为默认动作。于是 Runtime.exec 出来的 shell/toybox 只要正常返回非 0
//    （例如 root 检测 `which su` 找不到 su 返回 1 → exit_group(1)）就被 SIGSYS 杀死，
//    留下 `Cause: seccomp prevented call to disallowed arm64 system call 94` tombstone，
//    活体 SDK 环境风控据此判定异常并 EnvUnsafeQuit。
//  - 因此：exit/exit_group 完全放行；kill/tkill/tgkill 仅在信号属于"自杀向"集合且
//    目标命中当前进程（自身/0/-1/自身进程组、自身 tid/tgid）时才 TRAP，子进程互杀不受影响。
#if defined(__aarch64__) || defined(__arm__)
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <linux/audit.h>
#include <sys/prctl.h>

#if defined(__aarch64__)
#define SG_NR_KILL   129
#define SG_NR_TKILL  130
#define SG_NR_TGKILL 131
#define SG_NR_RT_SIGACTION 134
#define SG_NR_EXIT_GROUP  94
#else
#define SG_NR_KILL   37
#define SG_NR_TKILL  238
#define SG_NR_TGKILL 268
#define SG_NR_RT_SIGACTION 174
#define SG_NR_EXIT_GROUP  248
#endif

#ifndef __NR_seccomp
#if defined(__aarch64__)
#define __NR_seccomp 277
#else
#define __NR_seccomp 354
#endif
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC
#define SECCOMP_FILTER_FLAG_TSYNC 1
#endif
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER 1
#endif

// 20261218o: 20261218n 复测里进程在 tick=45 后静默消失（无 [SIGNAL]/[SELF-KILL]/
// [SYSCALL]），libc 层 hook 全部装上了却什么都没抓到。剩下的两条路：
//   (a) 壳/风控 native 用裸 svc 发 exit_group(94) —— 绕过 libc exit/_exit/syscall；
//   (b) 外部进程 SIGKILL —— 进程内无法捕获。
// 为了区分两者，给 exit_group 叠加一层 seccomp TRAP，但**只拦 IP 落在 /data/*.so
// 可执行段里** 的调用（guest 的 jklive/爱加密/宿主 .so），system libc/art 与
// exec 出来的 shell 子进程都不在命中范围，避免重演 v6 误伤子进程退出。
// 命中后在 sg_syscall_handler 记 [EXITGRP-SYSCALL]（带模块+偏移）再放行真实退出。
struct SgRange {
    uint32_t lo_lo, lo_hi, hi_lo, hi_hi;
};

static SgRange g_trapped[64];
static int g_trapped_n = 0;

struct SgBpfBuilder {
    struct sock_filter ins[320];
    int n;
    int lbl[80];
    int nl;
    struct { int idx; int field; int lbl; } fix[160];
    int nf;

    void init() { n = 0; nl = 0; nf = 0; }
    int add_label() { lbl[nl] = -1; return nl++; }
    void bind(int l) { lbl[l] = n; }
    void emit(uint16_t code, uint8_t jt, uint8_t jf, uint32_t k) {
        ins[n].code = code; ins[n].jt = jt; ins[n].jf = jf; ins[n].k = k; n++;
    }
    void jmp(uint16_t code, uint32_t k, int jt_l, int jf_l) {
        int i = n;
        ins[n].code = code; ins[n].jt = 0; ins[n].jf = 0; ins[n].k = k; n++;
        if (jt_l >= 0) { fix[nf].idx = i; fix[nf].field = 0; fix[nf].lbl = jt_l; nf++; }
        if (jf_l >= 0) { fix[nf].idx = i; fix[nf].field = 1; fix[nf].lbl = jf_l; nf++; }
    }
    bool resolve() {
        for (int i = 0; i < nf; i++) {
            int t = lbl[fix[i].lbl];
            if (t < 0) return false;
            int dist = t - (fix[i].idx + 1);
            if (dist < 0 || dist > 255) return false;
            if (fix[i].field == 0) ins[fix[i].idx].jt = (uint8_t) dist;
            else ins[fix[i].idx].jf = (uint8_t) dist;
        }
        return true;
    }
};

static void sg_arm_exit_trap_tick() {
    if (g_trapped_n >= 64) return;
    FILE *f = fopen("/proc/self/maps", "r");
    if (f == nullptr) return;
    SgRange batch[16];
    char paths[16][96];
    int bn = 0;
    char line[768];
    while (fgets(line, sizeof(line), f) != nullptr) {
        unsigned long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3) continue;
        if (end <= start || perms[2] != 'x') continue;
        char *p = strstr(line, "/data/");
        if (p == nullptr) continue;
        if (strstr(p, ".so") == nullptr) continue;
        if (strstr(p, "libblackbox.so") != nullptr) continue;
        char *nlp = strchr(p, '\n');
        if (nlp != nullptr) *nlp = 0;
        uint64_t lo = (uint64_t) start, hi = (uint64_t) end;
        bool dup = false;
        for (int i = 0; i < g_trapped_n; i++) {
            if (g_trapped[i].lo_lo == (uint32_t) lo && g_trapped[i].lo_hi == (uint32_t) (lo >> 32)
                && g_trapped[i].hi_lo == (uint32_t) hi && g_trapped[i].hi_hi == (uint32_t) (hi >> 32)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        for (int i = 0; i < bn; i++) {
            if (batch[i].lo_lo == (uint32_t) lo && batch[i].lo_hi == (uint32_t) (lo >> 32)
                && batch[i].hi_lo == (uint32_t) hi && batch[i].hi_hi == (uint32_t) (hi >> 32)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (bn >= 16) break;
        batch[bn].lo_lo = (uint32_t) lo;
        batch[bn].lo_hi = (uint32_t) (lo >> 32);
        batch[bn].hi_lo = (uint32_t) hi;
        batch[bn].hi_hi = (uint32_t) (hi >> 32);
        snprintf(paths[bn], sizeof(paths[bn]), "%s", p);
        bn++;
    }
    fclose(f);
    if (bn == 0) return;

    uint32_t arch =
#if defined(__aarch64__)
            AUDIT_ARCH_AARCH64;
#else
            AUDIT_ARCH_ARM;
#endif
    SgBpfBuilder b;
    b.init();
    // arch 检查：不等 → ALLOW（bool 跳过 RET）
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 4);
    b.emit(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, arch);
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);
    // nr != exit_group → ALLOW
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 0);
    b.emit(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, SG_NR_EXIT_GROUP);
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);
    for (int i = 0; i < bn; i++) {
        int L_OUT = b.add_label();
        int L_LOW = b.add_label();
        // ip_hi > hi_hi -> OUT
        b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 12);
        b.jmp(BPF_JMP | BPF_JGT | BPF_K, batch[i].hi_hi, L_OUT, -1);
        // ip_hi == hi_hi -> 比较 ip_lo；否则(<) 直接去下界检查
        b.jmp(BPF_JMP | BPF_JEQ | BPF_K, batch[i].hi_hi, -1, L_LOW);
        // ip_lo >= hi_lo -> OUT
        b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 8);
        b.jmp(BPF_JMP | BPF_JGE | BPF_K, batch[i].hi_lo, L_OUT, -1);
        b.bind(L_LOW);
        // ip_hi > lo_hi -> TRAP（inline RET TRAP，避免远跳）
        b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 12);
        b.emit(BPF_JMP | BPF_JGT | BPF_K, 0, 1, batch[i].lo_hi);
        b.emit(BPF_RET | BPF_K, 0, 0, 0x30000u);
        // ip_hi == lo_hi -> 比较 ip_lo；否则(<) -> OUT
        b.jmp(BPF_JMP | BPF_JEQ | BPF_K, batch[i].lo_hi, -1, L_OUT);
        // ip_lo >= lo_lo -> TRAP
        b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 8);
        b.emit(BPF_JMP | BPF_JGE | BPF_K, 0, 1, batch[i].lo_lo);
        b.emit(BPF_RET | BPF_K, 0, 0, 0x30000u);
        b.bind(L_OUT);
    }
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);

    if (!b.resolve() || b.n > 300) {
        sg_log("[NATIVE] [EXITTRAP] build failed n=%d ranges=%d", b.n, bn);
        return;
    }
    struct sock_fprog prog;
    prog.len = (unsigned short) b.n;
    prog.filter = b.ins;
    long r = syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (r != 0) {
        sg_log("[NATIVE] [EXITTRAP] seccomp TSYNC FAIL errno=%d insns=%d ranges=%d",
               errno, b.n, bn);
        return;
    }
    for (int i = 0; i < bn; i++) {
        g_trapped[g_trapped_n++] = batch[i];
    }
    char sum[300];
    int off = 0;
    sum[0] = 0;
    for (int i = 0; i < bn && i < 4; i++) {
        int w = snprintf(sum + off, sizeof(sum) - (size_t) off, "%s%s",
                         i == 0 ? "" : ",", strrchr(paths[i], '/') != nullptr
                         ? strrchr(paths[i], '/') + 1 : paths[i]);
        if (w > 0) off += w;
        if (off >= (int) sizeof(sum) - 4) break;
    }
    sg_log("[NATIVE] [EXITTRAP] armed new=%d total=%d insns=%d libs=%s",
           bn, g_trapped_n, b.n, sum);
}

// 20261230o: 仅对 drisk 解密代码段（含紧邻匿名 r-x 段）的裸路径 syscall 设 TRAP，
// 交给 sg_syscall_handler -> drisk_syscall_filter 按路径决定放行或伪装。
#if defined(__aarch64__)
extern "C" void sg_arm_drisk_syscall_tick() {
    static bool armed = false;
    if (armed) return;
    uintptr_t lo = 0, hi = 0;
    drisk_code_range(&lo, &hi);
    if (lo == 0 || hi <= lo) return;
    uint32_t arch = AUDIT_ARCH_AARCH64;
    SgBpfBuilder b;
    b.init();
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 4);
    b.emit(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, arch);
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 0);
    int L_NR_OK = b.add_label();
    const uint32_t nrs[] = {48, 56, 57, 63, 78, 79, 80, 167};
    for (size_t i = 0; i < sizeof(nrs) / sizeof(nrs[0]); i++) {
        b.jmp(BPF_JMP | BPF_JEQ | BPF_K, nrs[i], L_NR_OK, -1);
    }
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);
    b.bind(L_NR_OK);
    int L_OUT = b.add_label();
    int L_LOW = b.add_label();
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 12);
    b.jmp(BPF_JMP | BPF_JGT | BPF_K, (uint32_t) (hi >> 32), L_OUT, -1);
    b.jmp(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t) (hi >> 32), -1, L_LOW);
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 8);
    b.jmp(BPF_JMP | BPF_JGE | BPF_K, (uint32_t) hi, L_OUT, -1);
    b.bind(L_LOW);
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 12);
    b.emit(BPF_JMP | BPF_JGT | BPF_K, 0, 1, (uint32_t) (lo >> 32));
    b.emit(BPF_RET | BPF_K, 0, 0, 0x30000u);
    b.jmp(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t) (lo >> 32), -1, L_OUT);
    b.emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, 8);
    b.emit(BPF_JMP | BPF_JGE | BPF_K, 0, 1, (uint32_t) lo);
    b.emit(BPF_RET | BPF_K, 0, 0, 0x30000u);
    b.bind(L_OUT);
    b.emit(BPF_RET | BPF_K, 0, 0, 0x7fff0000u);
    if (!b.resolve() || b.n > 300) {
        sg_log("[NATIVE] [DRISK-SYS] bpf build FAIL n=%d", b.n);
        return;
    }
    struct sock_fprog prog;
    prog.len = (unsigned short) b.n;
    prog.filter = b.ins;
    long r = syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (r != 0) {
        sg_log("[NATIVE] [DRISK-SYS] seccomp TSYNC FAIL errno=%d insns=%d", errno, b.n);
        return;
    }
    armed = true;
    sg_log("[NATIVE] [DRISK-SYS] seccomp armed lo=0x%lx hi=0x%lx insns=%d",
           (unsigned long) lo, (unsigned long) hi, b.n);
}
#else
extern "C" void sg_arm_drisk_syscall_tick() {}
#endif

static void sg_syscall_handler(int sig, siginfo_t *info, void *ucontext) {
    ucontext_t *uc = (ucontext_t *) ucontext;
#if defined(__aarch64__)
    __u64 *regs = uc->uc_mcontext.regs;
    __u64 pc = uc->uc_mcontext.pc;
#else
    unsigned long *regs = &uc->uc_mcontext.arm_r0;
    unsigned long pc = uc->uc_mcontext.arm_pc;
#endif
    // 只把 SECCOMP_RET_TRAP 产生的 SIGSYS(32) 当自家信号处理；其余（kill(SIGSYS) 或
    // 第三方自己触发的）转交给 g_sigsys_third 保存的第三方 handler。
    bool from_seccomp = (info != nullptr && info->si_code == SYS_SECCOMP);
    if (!from_seccomp) {
        void (*third)(int, siginfo_t *, void *) = g_sigsys_third;
        if (third != nullptr) {
            third(sig, info, ucontext);
            return;
        }
        sg_log_raw("[SIGSYS] unexpected sig=%d code=%d unclaimed, swallowed",
                   sig, info != nullptr ? info->si_code : -999);
        return;
    }
    int sc_nr = info != nullptr ? info->si_syscall : -1;
    if (sc_nr == SG_NR_EXIT_GROUP) {
        long status = (long) regs[0];
        void *pcaddr = (void *) (uintptr_t) pc;
        const char *mod = "?";
        unsigned long moff = 0;
        Dl_info di;
        if (dladdr(pcaddr, &di) != 0 && di.dli_fname != nullptr) {
            mod = di.dli_fname;
            moff = (unsigned long) pcaddr - (unsigned long) di.dli_fbase;
        }
        sg_log_raw("[EXITGRP-SYSCALL] status=%ld pc=%p mod=%s+0x%lx tid=%d",
                   status, pcaddr, mod, moff, (int) syscall(__NR_gettid));
        // 真实退出：libc 的 syscall 指令在 /apex 或 /system，不在被 trap 的 /data 范围，
        // 不会再触发本过滤器；这里直接复用 libc syscall() 完成 exit_group。
        syscall(__NR_exit_group, status);
        // 理论上不会回来；若回来则跳过 svc 防止死循环
        regs[0] = 0;
#if defined(__aarch64__)
        if ((*(uint32_t *) pc & 0xFFE0001Fu) == 0xD4000001u) {
            uc->uc_mcontext.pc = pc + 4;
        }
#else
        if ((*(uint32_t *) pc & 0xFF000000u) == 0xEF000000u) {
            uc->uc_mcontext.arm_pc = pc + 4;
        }
#endif
        return;
    }
#if defined(__aarch64__)
    // 20261230o: drisk 匿名 r-x 段的裸 openat/readlinkat/faccessat/newfstatat
    if (drisk_syscall_filter((uintptr_t) pc, sc_nr, (uint64_t *) regs) != 0) {
        if ((*(uint32_t *) pc & 0xFFE0001Fu) == 0xD4000001u) {
            uc->uc_mcontext.pc = pc + 4;
        }
        return;
    }
#endif
    if (sc_nr == SG_NR_RT_SIGACTION) {
        // 20261218g: 内核层锁死致命信号的 rt_sigaction。壳若绕过 libc 符号钩子直接发
        // rt_sigaction syscall 换处理器，在这里拦下并伪装成功，保证我们的处理器不被换走；
        // 同时把替换者记录为 [SIGACT-SEC]。我们自己的查询（oldact 非空）填回"是本组处理器"。
        long sgn = (long) regs[0];
        void *act = (void *) regs[1];
        void *oldact = (void *) regs[2];
        if (act != nullptr) { // act==NULL 只是查询当前处理器（看门狗自己），不刷日志
            void *newh = *(void **) act; // kernel sigaction 首字段为 handler
            sg_log_raw("[SIGACT-SEC] sig=%ld new=%p oldp=%p tid=%d caller_pc=%p",
                       sgn, newh, oldact, (int) syscall(__NR_gettid), (void *) (uintptr_t) pc);
        }
        if (oldact != nullptr) {
#if defined(__aarch64__)
            memset(oldact, 0, 32);
            *(void **) oldact = (sgn == SIGSYS) ? (void *) sg_syscall_handler
                                                : (void *) sg_signal_handler;
            *(uint64_t *) ((char *) oldact + 8) = 0x4u; // SA_SIGINFO
#else
            memset(oldact, 0, 20);
            *(void **) oldact = (sgn == SIGSYS) ? (void *) sg_syscall_handler
                                                : (void *) sg_signal_handler;
            *(uint32_t *) ((char *) oldact + 4) = 0x4u;
#endif
        }
        regs[0] = 0; // 伪装成功
#if defined(__aarch64__)
        if (((*(uint32_t *) pc) & 0xFFE0001Fu) == 0xD4000001u) {
            uc->uc_mcontext.pc = pc + 4;
        }
#else
        if (((*(uint32_t *) pc) & 0xFF000000u) == 0xEF000000u) {
            uc->uc_mcontext.arm_pc = pc + 4;
        }
#endif
        return;
    }
    sg_log_raw("[SELF-KILL-SYSCALL] nr=%d args=(%ld,%ld,%ld) swallowed",
               info != nullptr ? info->si_syscall : -1,
               (long) regs[0], (long) regs[1], (long) regs[2]);
    regs[0] = 0; // 伪装 syscall 成功
    // 跳过 svc：arm64 信号帧 PC 语义有两说（指向 svc / 指向下一条），读指令判断最稳
#if defined(__aarch64__)
    if ((*(uint32_t *) pc & 0xFFE0001Fu) == 0xD4000001u) { // svc #imm
        uc->uc_mcontext.pc = pc + 4;
    }
#else
    if ((*(uint32_t *) pc & 0xFF000000u) == 0xEF000000u) { // svc #0 (ARM)
        uc->uc_mcontext.arm_pc = pc + 4;
    }
#endif
}

static void install_seccomp_guard() {
    static volatile int done = 0;
    if (__sync_lock_test_and_set(&done, 1) != 0) return;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sg_syscall_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, nullptr) != 0) {
        sg_log("[NATIVE] [BOOT] SIGSYS handler install FAILED errno=%d", errno);
        return;
    }
    g_sigsys_handler = sg_syscall_handler;

    uint32_t arch =
#if defined(__aarch64__)
            AUDIT_ARCH_AARCH64;
#else
            AUDIT_ARCH_ARM;
#endif
    uint32_t pid = (uint32_t) getpid();
    uint32_t pgrp = (uint32_t) getpgrp();
    uint32_t pgrp_neg = (uint32_t) (-(int32_t) pgrp);
    // 行为（经模拟器逐条校验）：
    //   exit(93)/exit_group(94) 与其余 syscall → ALLOW（不能再误伤子进程退出）
    //   kill(pid, sig)：
    //     sig ∈ {SIGKILL,SIGTRAP,SIGABRT,SIGTERM,SIGSTKFLT,SIGXCPU,SIGXFSZ,
    //             SIGVTALRM,SIGPROF,SIGIO,SIGPWR}
    //     且 pid ∈ {self, 0, -1, -pgrp} → TRAP；其余目标 → ALLOW
    //   tkill(tid, sig)：sig 同上且 tid == self → TRAP，其余 ALLOW
    //   tgkill(tgid, tid, sig)：sig 同上且 tgid == self → TRAP，其余 ALLOW
    struct sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 4),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 0, 50),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_KILL, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_TKILL, 19, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_TGKILL, 32, 0),
            BPF_STMT(BPF_JMP | BPF_JA, 47), // -> 尾部 rt_sigaction 检查块
            // kill: sig danger check
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 24),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 10, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 9, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 8, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 7, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 6, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 1, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 0, 33),
            // kill target: self / 0 / -1 / -pgrp
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pid, 32, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 31, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 30, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pgrp_neg, 29, 28),
            // tkill: sig danger check
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 24),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 10, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 9, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 8, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 7, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 6, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 1, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 0, 16),
            // tkill target: tid == self
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pid, 15, 14),
            // tgkill: sig danger check
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 32),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 10, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 9, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 8, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 7, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 6, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 1, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 0, 2),
            // tgkill target: tgid == self
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pid, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, 0x7fff0000u), // ALLOW (idx 52)
            BPF_STMT(BPF_RET | BPF_K, 0x30000u),    // TRAP  (idx 53)
            // 20261218g: rt_sigaction(nr=134/174) 且 signum ∈ 致命集 → TRAP；
            // 其余 syscall / 其他信号 ALLOW。由 sg_syscall_handler 拦截并伪装成功。
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_RT_SIGACTION, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, 0x7fff0000u),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16), // args[0] = signum
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 11, 5, 0), // SIGSEGV
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 4, 0),  // SIGABRT
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 7, 3, 0),  // SIGBUS
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 4, 2, 0),  // SIGILL
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 8, 1, 0),  // SIGFPE
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 31, 0, 1), // SIGSYS
            BPF_STMT(BPF_RET | BPF_K, 0x30000u),    // TRAP
            BPF_STMT(BPF_RET | BPF_K, 0x7fff0000u), // ALLOW
    };
    struct sock_fprog prog;
    prog.len = (unsigned short) (sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        sg_log("[NATIVE] [BOOT] NO_NEW_PRIVS failed errno=%d", errno);
        return;
    }
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        sg_log("[NATIVE] [BOOT] seccomp install FAILED errno=%d", errno);
        return;
    }
    sg_log("[NATIVE] [BOOT] seccomp-v7 installed ok pid=%u pgrp=%u insns=%d",
           pid, pgrp, (int) prog.len);
    LOGW("seccomp self-kill filter installed, pid=%u pgrp=%u", pid, pgrp);
}
#else
static void install_seccomp_guard() {}
static void sg_arm_exit_trap_tick() {}
#endif

// ---------------------------------------------------------------- sigaction 拦截

static int (*orig_sigaction)(int, const struct sigaction *, struct sigaction *) = nullptr;

static bool guarded_sig(int s) {
    return s == SIGSEGV || s == SIGABRT || s == SIGBUS || s == SIGILL || s == SIGFPE;
}

static bool sigact_is_ours(int s, const struct sigaction *a) {
    if (a == nullptr || (a->sa_flags & SA_SIGINFO) == 0) return false;
    if (s == SIGSYS) return g_sigsys_handler != nullptr && a->sa_sigaction == g_sigsys_handler;
    return a->sa_sigaction == sg_signal_handler;
}

static int my_sigaction(int signum, const struct sigaction *act, struct sigaction *oldact) {
    // 20261218h: SIGSYS 单独走链式：我们的内核处理器永远保持安装；第三方的 handler
    // 记到 g_sigsys_third。查询时把第三方 handler 当旧值返回，避免调用方以为自己没装上
    // 而每帧重试（libgui 之前 120 次/秒刷屏就是这么来的）。
    if (g_sig_guard_ready && signum == SIGSYS) {
        void (*prev)(int, siginfo_t *, void *) = g_sigsys_third;
        if (act != nullptr) {
            if (!sigact_is_ours(SIGSYS, act)) {
                if (act->sa_handler == SIG_DFL || act->sa_handler == SIG_IGN) {
                    g_sigsys_third = nullptr;
                } else if ((act->sa_flags & SA_SIGINFO) != 0) {
                    g_sigsys_third = act->sa_sigaction;
                } else {
                    g_sigsys_third = nullptr;
                }
                static void *volatile last_chain = nullptr;
                void *cur = (void *) act->sa_handler;
                if (cur != last_chain) {
                    last_chain = cur;
                    char nd[160];
                    handler_desc(cur, nd, sizeof(nd));
                    sg_log("[SIGACT-CHAIN] sig=31 new=%s (stored, ours kept)", nd);
                }
            } else if (orig_sigaction != nullptr) {
                return orig_sigaction(signum, act, oldact);
            }
        }
        if (oldact != nullptr) {
            memset(oldact, 0, sizeof(*oldact));
            if (prev != nullptr) {
                oldact->sa_sigaction = prev;
                oldact->sa_flags = SA_SIGINFO;
            } else {
                oldact->sa_handler = SIG_DFL;
            }
            sigemptyset(&oldact->sa_mask);
        }
        return 0;
    }
    if (act != nullptr && g_sig_guard_ready && guarded_sig(signum)) {
        if (act->sa_handler != SIG_DFL && act->sa_handler != SIG_IGN
            && !sigact_is_ours(signum, act)) {
            char nd[160];
            char cd[160];
            handler_desc(reinterpret_cast<void *>(act->sa_handler), nd, sizeof(nd));
            handler_desc(__builtin_return_address(0), cd, sizeof(cd));
            sg_log("[SIGACT-BLOCK] sig=%d new=%s caller=%s flags=0x%x",
                   signum, nd, cd, (unsigned) act->sa_flags);
            if (oldact != nullptr && orig_sigaction != nullptr) {
                return orig_sigaction(signum, nullptr, oldact);
            }
            return 0;
        }
    }
    return orig_sigaction != nullptr ? orig_sigaction(signum, act, oldact) : -1;
}

static int hook_fn(void *target, void *replace, void **orig, const char *name) {
    if (target == nullptr) {
        LOGW("symbol %s not found", name);
        return -2;
    }
    int r = DobbyHook(target, replace, orig);
    LOGW("hook %s -> %s", name, r == 0 ? "ok" : "FAIL");
    return r;
}

static void install_self_guard_hooks() {
    static volatile int installed = 0;
    if (__sync_lock_test_and_set(&installed, 1) != 0) return;

    void *libc = xdl_open("libc.so", XDL_DEFAULT);
    if (libc == nullptr) libc = xdl_open("libbionic.so", XDL_DEFAULT);
    if (libc != nullptr) {
        int rk = hook_fn(xdl_sym(libc, "kill", nullptr), (void *) my_kill, (void **) &orig_kill, "kill");
        int rt = hook_fn(xdl_sym(libc, "tgkill", nullptr), (void *) my_tgkill, (void **) &orig_tgkill, "tgkill");
        int ra = hook_fn(xdl_sym(libc, "abort", nullptr), (void *) my_abort, (void **) &orig_abort, "abort");
        int re = hook_fn(xdl_sym(libc, "exit", nullptr), (void *) my_exit, (void **) &orig_exit, "exit");
        int rx = hook_fn(xdl_sym(libc, "_exit", nullptr), (void *) my__exit, (void **) &orig__exit, "_exit");
        int rX = hook_fn(xdl_sym(libc, "_Exit", nullptr), (void *) my__Exit, (void **) &orig__Exit, "_Exit");
        int rs = hook_fn(xdl_sym(libc, "syscall", nullptr), (void *) my_syscall, (void **) &orig_syscall, "syscall");
        sg_log("[NATIVE] [BOOT] libc hooks kill=%d tgkill=%d abort=%d exit=%d _exit=%d _Exit=%d syscall=%d",
               rk, rt, ra, re, rx, rX, rs);
    } else {
        LOGW("libc not found via xdl");
    }
    hook_fn((void *) pthread_create, (void *) my_pthread_create, (void **) &orig_pthread_create, "pthread_create");
    if (g_log_path[0] && g_raw_log_fd < 0) {
        g_raw_log_fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    sg_log("[NATIVE] [BOOT] rawlog fd=%d errno=%d path=%s", g_raw_log_fd, errno, g_log_path);
    install_signal_fallback();
    install_seccomp_guard();
    g_sig_guard_ready = true;
    hook_fn((void *) sigaction, (void *) my_sigaction, (void **) &orig_sigaction, "sigaction");
    if (orig_pthread_create != nullptr) {
        pthread_t th;
        if (orig_pthread_create(&th, nullptr, sg_signal_watchdog, nullptr) == 0) {
            pthread_detach(th);
        }
        pthread_t hb;
        int hbr = orig_pthread_create(&hb, nullptr, sg_heartbeat, nullptr);
        if (hbr == 0) {
            pthread_detach(hb);
        }
        sg_log("[NATIVE] [BOOT] watchdog+heartbeat threads started hb=%d", hbr);
    }
    sg_log("[NATIVE] [BOOT] SelfGuard rev=20261231c (sigsys-chain + exitgrp-trap + sigdelay; hret1-each; drisk-probe; dataDir-spoof; real-device-id)");
    LOGW("SelfGuard hooks installed");
}

// ---------------------------------------------------------------- JNI

void selfguard_install(JNIEnv *env, jclass /*clazz*/, jstring logPath) {
    if (env == nullptr) return;
    if (logPath != nullptr) {
        const char *p = env->GetStringUTFChars(logPath, nullptr);
        if (p != nullptr) {
            snprintf(g_log_path, sizeof(g_log_path), "%s", p);
            env->ReleaseStringUTFChars(logPath, p);
        }
    }
    if (g_vm == nullptr) {
        env->GetJavaVM(&g_vm);
    }
    if (g_native_core_cls == nullptr) {
        jclass local = env->FindClass("top/niunaijun/blackbox/core/NativeCore");
        if (local != nullptr) {
            g_native_core_cls = static_cast<jclass>(env->NewGlobalRef(local));
            g_native_log_mid = env->GetStaticMethodID(g_native_core_cls, "nativeLog",
                                                      "(Ljava/lang/String;)V");
            env->DeleteLocalRef(local);
        }
    }
    install_self_guard_hooks();
    sg_log("[BOOT] SelfGuard installed, log=%s", g_log_path[0] ? g_log_path : "(logcat only)");
}
