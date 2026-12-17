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
#include <sys/ucontext.h>
#include <unwind.h>
#include <jni.h>
#include "Dobby/dobby.h"
#include "xdl.h"

#define LOG_TAG "BBoxSelfGuard"
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

static char g_log_path[512] = {0};
static JavaVM *g_vm = nullptr;
static jclass g_native_core_cls = nullptr;
static jmethodID g_native_log_mid = nullptr;
static __thread int g_in_guard = 0;
static int g_event_count = 0;
static int g_thread_log_count = 0;

// ---------------------------------------------------------------- log

static int g_raw_log_fd = -1;

// 异步信号安全日志：预开 fd + write()，禁止 malloc/JNI/锁（信号处理器专用）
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
    sg_log("[SELF-KILL] exit(%d) observed, forwarding", code);
    if (orig_exit != nullptr) orig_exit(code);
}

static void my__exit(int code) {
    sg_log("[SELF-KILL] _exit(%d) observed, forwarding", code);
    if (orig__exit != nullptr) orig__exit(code);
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
    sg_log_raw("[SIGNAL] sig=%d code=%d addr=%p swallowed", sig,
               info != nullptr ? info->si_code : 0,
               info != nullptr ? info->si_addr : nullptr);
    if (sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS || sig == SIGILL || sig == SIGFPE) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigaction(sig, &sa, nullptr);
        raise(sig);
        return;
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
    // 真崩溃信号：记录后重抛
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}

// ---------------------------------------------------------------- seccomp 守护
// 壳（爱加密 libexec.so）用裸 svc 指令发 SIGKILL 自杀，绕过 libc 层 hook 且 SIGKILL
// 不可捕获。seccomp-BPF 在内核层拦截"杀自己"的 kill/tgkill syscall → SIGSYS 陷阱，
// 处理器记日志并跳过该指令（伪装成功），进程存活。其余 syscall 一律放行。
#if defined(__aarch64__) || defined(__arm__)
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <linux/audit.h>
#include <sys/prctl.h>

#if defined(__aarch64__)
#define SG_NR_EXIT   93
#define SG_NR_EXITG  94
#define SG_NR_KILL   129
#define SG_NR_TKILL  130
#define SG_NR_TGKILL 131
#define SG_NR_PIDFD  424
#else
#define SG_NR_EXIT   1
#define SG_NR_EXITG  252
#define SG_NR_KILL   37
#define SG_NR_TKILL  238
#define SG_NR_TGKILL 268
#define SG_NR_PIDFD  424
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

    uint32_t arch =
#if defined(__aarch64__)
            AUDIT_ARCH_AARCH64;
#else
            AUDIT_ARCH_ARM;
#endif
    uint32_t pid = (uint32_t) getpid();
    // 布局经 38 组用例模拟器验证生成（跳转勿手改）：
    //   exit/exit_group 状态≠0 → TRAP（状态 0 放行，保护 Runtime.exec 子进程正常退出）
    //   SIGKILL(9) 全目标 → TRAP；自杀向冷门信号 {5,6,15,16,24,25,26,27,29,30}
    //   仅自/0/-pgid → TRAP（USR1/USR2/TERM 等放行，SDK 线程唤醒与进程管理不受影响）
    struct sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 4),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 0, 53),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_EXIT, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_EXITG, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_KILL, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_TKILL, 20, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_TGKILL, 31, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SG_NR_PIDFD, 44, 46),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 44, 45),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 24),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 43, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 9, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 8, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 7, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 6, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 1, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 0, 32),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pid, 31, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 30, 0),
            BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x80000000u, 29, 28),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 24),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 27, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 26, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 25, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 24, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 23, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 22, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 21, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 20, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 19, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 18, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 17, 16),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 32),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 15, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 5, 9, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 6, 8, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 15, 7, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16, 6, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 24, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 25, 4, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 26, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 27, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 29, 1, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 30, 0, 4),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, pid, 3, 2),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 24),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, 0x7fff0000u),
            BPF_STMT(BPF_RET | BPF_K, 0x30000u),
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
    sg_log("[NATIVE] [BOOT] seccomp-v6 installed ok pid=%u insns=%d", pid, (int) prog.len);
    LOGW("seccomp self-kill filter installed, pid=%u", pid);
}
#else
static void install_seccomp_guard() {}
#endif

static void hook_fn(void *target, void *replace, void **orig, const char *name) {
    if (target == nullptr) {
        LOGW("symbol %s not found", name);
        return;
    }
    int r = DobbyHook(target, replace, orig);
    LOGW("hook %s -> %s", name, r == 0 ? "ok" : "FAIL");
}

static void install_self_guard_hooks() {
    static volatile int installed = 0;
    if (__sync_lock_test_and_set(&installed, 1) != 0) return;

    void *libc = xdl_open("libc.so", XDL_DEFAULT);
    if (libc == nullptr) libc = xdl_open("libbionic.so", XDL_DEFAULT);
    if (libc != nullptr) {
        hook_fn(xdl_sym(libc, "kill", nullptr), (void *) my_kill, (void **) &orig_kill, "kill");
        hook_fn(xdl_sym(libc, "tgkill", nullptr), (void *) my_tgkill, (void **) &orig_tgkill, "tgkill");
        hook_fn(xdl_sym(libc, "abort", nullptr), (void *) my_abort, (void **) &orig_abort, "abort");
        hook_fn(xdl_sym(libc, "exit", nullptr), (void *) my_exit, (void **) &orig_exit, "exit");
        hook_fn(xdl_sym(libc, "_exit", nullptr), (void *) my__exit, (void **) &orig__exit, "_exit");
    } else {
        LOGW("libc not found via xdl");
    }
    hook_fn((void *) pthread_create, (void *) my_pthread_create, (void **) &orig_pthread_create, "pthread_create");
    if (g_log_path[0] && g_raw_log_fd < 0) {
        g_raw_log_fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    install_signal_fallback();
    install_seccomp_guard();
    sg_log("[NATIVE] [BOOT] SelfGuard rev=20261214f (v6 async-safe + quark-safe)");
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
