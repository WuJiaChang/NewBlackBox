#include "DriskProbe.h"
#include "BoxCore.h"
#include "Hook/DeviceIdHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

// 20261230n: 第二判据已确认是裸 svc #0（openat/close/readlinkat），绕开 libc 钩子。
// 利用 ncirv 自身入口的全局初始化开关（adrp+ldr [x8,#0x48] == 1 才进实现，否则 mov w0,wzr;ret），
// 调用 orig 前临时置 0、调用后恢复，让 ncirv 自己返回 0（非包装层强改返回值）。
#define DRISK_FORCE_NCIRV_FALSE 0
#define DRISK_SPOOF_PATHS 0
#define DRISK_STRING_SPOOF 1
#define DRISK_NCIRV_SELF_ZERO 1   // 20261230ae: 纯伪装仍留一条未知判据，入口开关作兜底
#define DRISK_RAW_PROBE 0   // 仅诊断：裸跑真身会污染 drisk 内部缓存，正式版必须关闭
#define DRISK_DEVICE_ID_ISOLATE 0   // 20261231c: 设备身份全部回真机，置 1 可恢复 deviceId 隔离
#include "Dobby/dobby.h"

#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" const char *sg_get_log_path();
extern "C" void sg_arm_drisk_syscall_tick();

static void drisk_note(JNIEnv *env, const char *fmt, ...);
// 20261230t: 仅记录 ncirv 调用线程经 libc 的路径访问（不改动返回值）
static volatile pid_t g_ncirv_tid = 0;
static int g_libc_n = 0;
static volatile int g_libc_busy = 0;
static bool drisk_libc_in_ncirv() {
    return g_ncirv_tid != 0 && g_ncirv_tid == syscall(__NR_gettid);
}
// 20261230u: 仅对 ncirv 线程中"含虚拟根且非 .111lll 探针"的 libc 路径探测伪装 ENOENT
static bool drisk_libc_spoof(const char *p) {
    return drisk_libc_in_ncirv() && p != nullptr &&
           strstr(p, "/blackbox/data/user/") != nullptr &&
           strstr(p, ".111lll") == nullptr;
}
static void drisk_libc_log(const char *fn, const char *path, int ret, bool spoof = false) {
    if (!drisk_libc_in_ncirv()) return;
    if (g_libc_n >= 80) return;
    g_libc_n++;
    drisk_note(nullptr, "[DRISK-LIBC] %s ret=%d%s path=%.200s", fn, ret,
               spoof ? " SPOOF" : "", path ? path : "?");
}
static int (*orig_libc_access)(const char *, int) = nullptr;
static int (*orig_libc_faccessat)(int, const char *, int, int) = nullptr;
static int new_libc_access(const char *p, int m) {
    if (g_libc_busy) return orig_libc_access ? orig_libc_access(p, m) : -1;
    g_libc_busy = 1;
    bool sp = drisk_libc_spoof(p);
    int r = sp ? -ENOENT : (orig_libc_access ? orig_libc_access(p, m) : -1);
    drisk_libc_log("access", p, r, sp);
    g_libc_busy = 0;
    return r;
}
static int new_libc_faccessat(int d, const char *p, int m, int f) {
    if (g_libc_busy) return orig_libc_faccessat ? orig_libc_faccessat(d, p, m, f) : -1;
    g_libc_busy = 1;
    bool sp = drisk_libc_spoof(p);
    int r = sp ? -ENOENT : (orig_libc_faccessat ? orig_libc_faccessat(d, p, m, f) : -1);
    drisk_libc_log("faccessat", p, r, sp);
    g_libc_busy = 0;
    return r;
}
static void drisk_install_libc_trace() {
    static bool done = false;
    if (done) return;
    done = true;
    struct It { const char *sym; void *fn; void **orig; } items[] = {
        {"access", (void *) new_libc_access, (void **) &orig_libc_access},
        {"faccessat", (void *) new_libc_faccessat, (void **) &orig_libc_faccessat},
    };
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        void *sym = dlsym(RTLD_DEFAULT, items[i].sym);
        if (sym != nullptr) DobbyHook(sym, items[i].fn, items[i].orig);
    }
    drisk_note(nullptr, "[DRISK-LIBC] trace installed");
}

// ---------------------------------------------------------------- 20261230d: ncirv 路径采集
// 记录 ncirv 调用线程期间 openat/open/faccessat/readlinkat/__system_property_get 触碰的路径，
// 用裸 syscall 写 native_log，避免采集自身被 libc hook 递归捕获。
static thread_local bool s_tl_capture = false;
static thread_local int s_tl_capture_n = 0;

static void drisk_capture_raw(const char *fmt, ...) {
    if (s_tl_capture_n >= 160) return;
    s_tl_capture_n++;
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int) sizeof(buf) - 1) n = (int) sizeof(buf) - 1;
    buf[n] = '\n';
    const char *path = sg_get_log_path();
    if (path == nullptr || path[0] == 0) return;
    long fd = syscall(__NR_openat, AT_FDCWD, path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        char line[980];
        int m = snprintf(line, sizeof(line), "[DRISK-PATH] %s", buf);
        if (m > 0) {
            ssize_t ignored = syscall(__NR_write, (int) fd, line, (size_t) m);
            (void) ignored;
        }
        syscall(__NR_close, (int) fd);
    }
}

static int (*orig_openat)(int, const char *, int, ...) = nullptr;
static int (*orig_open)(const char *, int, ...) = nullptr;
static int (*orig_faccessat)(int, const char *, int, int) = nullptr;
static ssize_t (*orig_readlinkat)(int, const char *, char *, size_t) = nullptr;
static int (*orig_sysprop_get)(const char *, char *) = nullptr;
static int (*orig_newfstatat)(int, const char *, struct stat *, int) = nullptr;
static int (*orig_access)(const char *, int) = nullptr;
static ssize_t (*orig_readlink)(const char *, char *, size_t) = nullptr;
static char *(*orig_realpath)(const char *, char *) = nullptr;
static long (*orig_syscall)(long, ...) = nullptr;

// drisk .so 代码段范围（初始化阶段也能识别来自 drisk 的调用）
static uintptr_t g_drisk_lo = 0, g_drisk_hi = 0;

static bool drisk_call_from_so() {
    if (g_drisk_lo == 0 || g_drisk_hi == 0) return false;
    uintptr_t pc = (uintptr_t) __builtin_return_address(0);
    return pc >= g_drisk_lo && pc < g_drisk_hi;
}

static bool drisk_active() {
#if DRISK_SPOOF_PATHS
    return s_tl_capture || drisk_call_from_so();
#else
    return s_tl_capture;
#endif
}

// 20261230f: 只在 ncirv 调用线程伪装，识别 BlackBox 虚拟根与多开探针文件
static bool drisk_is_spoof_path(const char *path) {
    if (path == nullptr) return false;
    return strstr(path, "top.niunaijun.blackbox") != nullptr ||
           strstr(path, "/blackbox/data/user/") != nullptr ||
           strstr(path, ".111lll") != nullptr ||
           strstr(path, ".0o0o0o") != nullptr;
}

static void drisk_rewrite_link_target(char *buf, ssize_t n, size_t bufsiz) {
    if (buf == nullptr || n <= 0) return;
    char tmp[512];
    size_t cp = (size_t) n < sizeof(tmp) - 1 ? (size_t) n : sizeof(tmp) - 1;
    memcpy(tmp, buf, cp);
    tmp[cp] = 0;
    if (!drisk_is_spoof_path(tmp)) return;
    // 伪装成普通真机私有路径（去掉 top.niunaijun.blackbox/blackbox 前缀）
    const char *pkg = strstr(tmp, "/com.mobile.zcfwnew/");
    const char *leaf = pkg != nullptr ? pkg + strlen("/com.mobile.zcfwnew/") : nullptr;
    char fake[512];
    if (leaf != nullptr) {
        snprintf(fake, sizeof(fake), "/data/user/0/com.mobile.zcfwnew/%s", leaf);
    } else {
        snprintf(fake, sizeof(fake), "/data/user/0/com.mobile.zcfwnew");
    }
    size_t fl = strlen(fake);
    if (fl < bufsiz) {
        memcpy(buf, fake, fl + 1);
        drisk_capture_raw("spoof readlink -> %s", fake);
    }
}

static int new_openat(int dirfd, const char *path, int flags, ...) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof openat dirfd=%d flags=0x%x path=%s -> ENOENT", dirfd, flags, path);
        errno = ENOENT;
        return -1;
    }
#endif
    int r;
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
        r = orig_openat(dirfd, path, flags, mode);
    } else {
        r = orig_openat(dirfd, path, flags);
    }
    if (drisk_active() && path != nullptr) {
        drisk_capture_raw("openat dirfd=%d flags=0x%x path=%s ret=%d", dirfd, flags, path, r);
    }
    return r;
}

static int new_open(const char *path, int flags, ...) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof open flags=0x%x path=%s -> ENOENT", flags, path);
        errno = ENOENT;
        return -1;
    }
#endif
    int r;
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
        r = orig_open(path, flags, mode);
    } else {
        r = orig_open(path, flags);
    }
    if (drisk_active() && path != nullptr) {
        drisk_capture_raw("open flags=0x%x path=%s ret=%d", flags, path, r);
    }
    return r;
}

static int new_faccessat(int dirfd, const char *path, int mode, int flags) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof faccessat dirfd=%d mode=0x%x path=%s -> ENOENT", dirfd, mode, path);
        errno = ENOENT;
        return -1;
    }
#endif
    int r = orig_faccessat(dirfd, path, mode, flags);
    if (drisk_active() && path != nullptr) {
        drisk_capture_raw("faccessat dirfd=%d mode=0x%x path=%s ret=%d", dirfd, mode, path, r);
    }
    return r;
}

static ssize_t new_readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz) {
    ssize_t r = orig_readlinkat(dirfd, path, buf, bufsiz);
    if (drisk_active()) {
        if (r > 0 && buf != nullptr) {
            drisk_rewrite_link_target(buf, r, bufsiz);
            char target[512];
            size_t cp = (size_t) r < sizeof(target) - 1 ? (size_t) r : sizeof(target) - 1;
            memcpy(target, buf, cp);
            target[cp] = 0;
            drisk_capture_raw("readlinkat dirfd=%d path=%s ret=%ld -> %s",
                              dirfd, path, (long) r, target);
        } else if (path != nullptr) {
            drisk_capture_raw("readlinkat dirfd=%d path=%s ret=%ld",
                              dirfd, path, (long) r);
        }
    }
    return r;
}

static int new_newfstatat(int dirfd, const char *path, struct stat *st, int flags) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof newfstatat path=%s -> ENOENT", path);
        errno = ENOENT;
        return -1;
    }
#endif
    return orig_newfstatat(dirfd, path, st, flags);
}

static int new_access(const char *path, int mode) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof access mode=0x%x path=%s -> ENOENT", mode, path);
        errno = ENOENT;
        return -1;
    }
#endif
    return orig_access(path, mode);
}

static ssize_t new_readlink(const char *path, char *buf, size_t bufsiz) {
    ssize_t r = orig_readlink(path, buf, bufsiz);
    if (drisk_active() && r > 0) drisk_rewrite_link_target(buf, r, bufsiz);
    return r;
}

static char *new_realpath(const char *path, char *resolved) {
#if DRISK_SPOOF_PATHS
    if (drisk_active() && drisk_is_spoof_path(path)) {
        drisk_capture_raw("spoof realpath path=%s -> ENOENT", path);
        errno = ENOENT;
        return nullptr;
    }
#endif
    return orig_realpath(path, resolved);
}

static int new_sysprop_get(const char *name, char *buf) {
    if (drisk_active() && name != nullptr) {
        int r = orig_sysprop_get(name, buf);
        drisk_capture_raw("sysprop name=%s ret=%d val=%.120s", name, r, r > 0 ? buf : "");
        return r;
    }
    return orig_sysprop_get(name, buf);
}

static void drisk_install_path_hooks() {
    static bool done = false;
    if (done) return;
    done = true;
    struct Item { const char *sym; void *fn; void **orig; };
    Item items[] = {
        {"openat", (void *) new_openat, (void **) &orig_openat},
        {"open", (void *) new_open, (void **) &orig_open},
        {"faccessat", (void *) new_faccessat, (void **) &orig_faccessat},
        {"readlinkat", (void *) new_readlinkat, (void **) &orig_readlinkat},
        {"__system_property_get", (void *) new_sysprop_get, (void **) &orig_sysprop_get},

    };
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        void *sym = dlsym(RTLD_DEFAULT, items[i].sym);
        if (sym == nullptr) continue;
        int rc = DobbyHook(sym, items[i].fn, items[i].orig);
        drisk_note(nullptr, "[DRISK] path hook %s rc=%d sym=%p", items[i].sym, rc, sym);
    }
}

// ---------------------------------------------------------------- 日志
// 20261230b: 客体进程 logcat 会被 vivo 丢弃，写 SelfGuard 的 native_log.txt 最稳
// （CrashFileReporter 每 150ms 镜像进 trace），不依赖 JVM 是否可 Attach。
static void drisk_note(JNIEnv *env, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_WARN, "BBoxTrace", "%s", buf);
    const char *path = sg_get_log_path();
    if (path != nullptr && path[0] != 0) {
        char line[1060];
        int n = snprintf(line, sizeof(line), "[DRISK-RAW] %s\n", buf);
        if (n > 0) {
            int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd >= 0) {
                ssize_t ignored = write(fd, line, (size_t) n);
                (void) ignored;
                close(fd);
            }
        }
    }
    if (env == nullptr) return;
    jclass c = env->FindClass("top/niunaijun/blackbox/core/CrashFileReporter");
    if (c == nullptr) {
        env->ExceptionClear();
        return;
    }
    jmethodID m = env->GetStaticMethodID(c, "note", "(Ljava/lang/String;)V");
    if (m != nullptr) {
        jstring js = env->NewStringUTF(buf);
        if (js != nullptr) {
            env->CallStaticVoidMethod(c, m, js);
            env->DeleteLocalRef(js);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(c);
}

static void drisk_note_chunked(JNIEnv *env, const char *tag, const char *s) {
    if (s == nullptr) return;
    size_t len = strlen(s);
    const size_t cap = 360;
    for (size_t off = 0; off < len && off < cap * 8; off += cap) {
        drisk_note(env, "[DRISK] %s[%u/%u]=%.360s", tag,
                   (unsigned) (off / cap), (unsigned) ((len + cap - 1) / cap), s + off);
    }
}

// ---------------------------------------------------------------- 原函数指针与包装
static jboolean (*orig_ncirv)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_ncis)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_cer)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_ncrs)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_ncp)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_nmgc)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_ccr)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_cdr)(JNIEnv *, jclass) = nullptr;
static jboolean (*orig_mpn)(JNIEnv *, jclass) = nullptr;
static jint (*orig_ncha)(JNIEnv *, jclass, jint) = nullptr;
static jobject (*orig_getPhoneRiskInfo)(JNIEnv *, jclass, jobject) = nullptr;
static jboolean (*orig_checkRootStatus)(JNIEnv *, jclass) = nullptr;
static jint (*orig_getLicenseKeyStatus)(JNIEnv *, jclass, jstring) = nullptr;
static void (*orig_stopMonitorPhoneRisk)(JNIEnv *, jclass, jobject) = nullptr;

#define DRISK_WRAP_BOOL(name, orig)                                            \
    static jboolean new_##name(JNIEnv *env, jclass c) {                        \
        jboolean r = orig != nullptr ? orig(env, c) : JNI_FALSE;               \
        drisk_note(env, "[DRISK] call " #name " ret=%d", (int) r);             \
        return r;                                                              \
    }
// 20261230z: nmgc(Magisk)/ccr(自定义ROM) 在 BlackBox 下恒为误报 1，归零避免给服务端留指纹
#define DRISK_WRAP_BOOL_FORCE0(name, orig)                                     \
    static jboolean new_##name(JNIEnv *env, jclass c) {                        \
        jboolean r = orig != nullptr ? orig(env, c) : JNI_FALSE;               \
        int before = (int) r;                                                  \
        if (r != JNI_FALSE) {                                                  \
            drisk_note(env, "[DRISK] FORCE " #name " %d -> 0", before);        \
            r = JNI_FALSE;                                                     \
        }                                                                      \
        drisk_note(env, "[DRISK] call " #name " ret=%d", (int) r);             \
        return r;                                                              \
    }

// ---------------------------------------------------------------- 20261230aa: JNI 层 dataDir 字符串伪装
// 第四判据不走文件系统：drisk 通过 JNI 读 ApplicationInfo.dataDir / ContextImpl 字段 /
// getFilesDir() 的返回字符串，直接做 ^/data/user/[0-9]+/<pkg>/files 正则。
// 只克隆当前线程 JNIEnv->functions（不碰 ART 全局只读页），在 ncirv 调用期间把
// 含 BlackBox 虚拟根的字符串统一改写成真机私有路径；用 busy 标志防自身重入。
#if DRISK_STRING_SPOOF
static int g_ncirv_str_n = 0;
static jclass s_jstring_cls = nullptr;   // global ref: java/lang/String
static volatile int g_str_hook_busy = 0;

static const char *(*orig_GetStringUTFChars)(JNIEnv *, jstring, jboolean *) = nullptr;
static void (*orig_ReleaseStringUTFChars)(JNIEnv *, jstring, const char *) = nullptr;
static const jchar *(*orig_GetStringChars)(JNIEnv *, jstring, jboolean *) = nullptr;
static void (*orig_ReleaseStringChars)(JNIEnv *, jstring, const jchar *) = nullptr;
static void (*orig_GetStringUTFRegion)(JNIEnv *, jstring, jsize, jsize, char *) = nullptr;
static void (*orig_GetStringRegion)(JNIEnv *, jstring, jsize, jsize, jchar *) = nullptr;
static jsize (*orig_GetStringUTFLength)(JNIEnv *, jstring) = nullptr;
static jsize (*orig_GetStringLength)(JNIEnv *, jstring) = nullptr;
static jobject (*orig_GetObjectField)(JNIEnv *, jobject, jfieldID) = nullptr;
static jobject (*orig_GetStaticObjectField)(JNIEnv *, jclass, jfieldID) = nullptr;
static jobject (*orig_CallObjectMethod)(JNIEnv *, jobject, jmethodID, ...) = nullptr;
static jobject (*orig_CallObjectMethodV)(JNIEnv *, jobject, jmethodID, va_list) = nullptr;
static jobject (*orig_CallStaticObjectMethod)(JNIEnv *, jclass, jmethodID, ...) = nullptr;
static jobject (*orig_CallStaticObjectMethodV)(JNIEnv *, jclass, jmethodID, va_list) = nullptr;
static jstring (*orig_NewStringUTF)(JNIEnv *, const char *) = nullptr;

static char g_str_utf8[16][1024];
static jchar g_str_utf16[16][1024];
static int g_str_idx = 0;

static bool drisk_str_is_ours(const char *s) {
    if (s == nullptr) return false;
    for (int i = 0; i < 16; i++) {
        if (s == g_str_utf8[i]) return true;
    }
    return false;
}
static bool drisk_str_is_ours16(const jchar *s) {
    if (s == nullptr) return false;
    for (int i = 0; i < 16; i++) {
        if (s == g_str_utf16[i]) return true;
    }
    return false;
}

static bool drisk_spoof_path_str(const char *s, char *out, size_t cap) {
    if (s == nullptr) return false;
    if (strstr(s, "top.niunaijun.blackbox") == nullptr &&
        strstr(s, "/blackbox/data/user/") == nullptr) return false;
    const char *marker = "/com.mobile.zcfwnew/";
    const char *leaf = strstr(s, marker);
    if (leaf != nullptr) {
        snprintf(out, cap, "/data/user/0/com.mobile.zcfwnew/%s", leaf + strlen(marker));
    } else {
        snprintf(out, cap, "/data/user/0/com.mobile.zcfwnew");
    }
    return true;
}

static void drisk_str_log(const char *fn, const char *from, const char *to) {
    if (g_ncirv_str_n >= 64) return;
    g_ncirv_str_n++;
    if (to != nullptr) {
        drisk_note(nullptr, "[DRISK] str#%d %s SPOOF %.180s -> %.180s",
                   g_ncirv_str_n, fn, from, to);
    } else {
        drisk_note(nullptr, "[DRISK] str#%d %s %.180s", g_ncirv_str_n, fn, from);
    }
}

static const char *new_GetStringUTFChars(JNIEnv *env, jstring str, jboolean *isCopy) {
    const char *s = orig_GetStringUTFChars != nullptr
                    ? orig_GetStringUTFChars(env, str, isCopy) : nullptr;
    if (s == nullptr || g_str_hook_busy != 0 || !drisk_libc_in_ncirv()) return s;
    g_str_hook_busy = 1;
    char fake[1024];
    if (drisk_spoof_path_str(s, fake, sizeof(fake))) {
        char *slot = g_str_utf8[g_str_idx++ & 15];
        strncpy(slot, fake, sizeof(g_str_utf8[0]) - 1);
        slot[sizeof(g_str_utf8[0]) - 1] = 0;
        drisk_str_log("GetStringUTFChars", s, slot);
        if (orig_ReleaseStringUTFChars != nullptr) orig_ReleaseStringUTFChars(env, str, s);
        if (isCopy != nullptr) *isCopy = JNI_TRUE;
        g_str_hook_busy = 0;
        return slot;
    }
    drisk_str_log("GetStringUTFChars", s, nullptr);
    g_str_hook_busy = 0;
    return s;
}

static void new_ReleaseStringUTFChars(JNIEnv *env, jstring str, const char *utf) {
    if (drisk_str_is_ours(utf)) return;
    if (orig_ReleaseStringUTFChars != nullptr) orig_ReleaseStringUTFChars(env, str, utf);
}

static const jchar *new_GetStringChars(JNIEnv *env, jstring str, jboolean *isCopy) {
    const jchar *s = orig_GetStringChars != nullptr
                     ? orig_GetStringChars(env, str, isCopy) : nullptr;
    if (s == nullptr || g_str_hook_busy != 0 || !drisk_libc_in_ncirv()) return s;
    g_str_hook_busy = 1;
    jsize n = orig_GetStringLength != nullptr ? orig_GetStringLength(env, str) : 0;
    char ascii[1024];
    size_t cp = 0;
    for (jsize i = 0; i < n && cp + 1 < sizeof(ascii); i++) {
        ascii[cp++] = (char) (s[i] < 0x80 ? s[i] : '?');
    }
    ascii[cp] = 0;
    char fake[1024];
    if (drisk_spoof_path_str(ascii, fake, sizeof(fake))) {
        jchar *slot = g_str_utf16[g_str_idx++ & 15];
        size_t fl = strlen(fake);
        for (size_t i = 0; i < fl && i + 1 < 1024; i++) slot[i] = (jchar) fake[i];
        slot[fl] = 0;
        drisk_str_log("GetStringChars", ascii, fake);
        if (orig_ReleaseStringChars != nullptr) orig_ReleaseStringChars(env, str, s);
        if (isCopy != nullptr) *isCopy = JNI_TRUE;
        g_str_hook_busy = 0;
        return slot;
    }
    g_str_hook_busy = 0;
    return s;
}

static void new_ReleaseStringChars(JNIEnv *env, jstring str, const jchar *s) {
    if (drisk_str_is_ours16(s)) return;
    if (orig_ReleaseStringChars != nullptr) orig_ReleaseStringChars(env, str, s);
}

static void new_GetStringUTFRegion(JNIEnv *env, jstring str, jsize start, jsize len, char *buf) {
    if (orig_GetStringUTFRegion == nullptr || buf == nullptr) return;
    orig_GetStringUTFRegion(env, str, start, len, buf);
    if (g_str_hook_busy != 0 || !drisk_libc_in_ncirv()) return;
    g_str_hook_busy = 1;
    char fake[1024];
    if (drisk_spoof_path_str(buf, fake, sizeof(fake))) {
        size_t fl = strlen(fake);
        size_t cap = (size_t) len;
        if (cap >= fl) {
            memcpy(buf, fake, fl + 1);
            drisk_str_log("GetStringUTFRegion", "", fake);
        }
    }
    g_str_hook_busy = 0;
}

static void new_GetStringRegion(JNIEnv *env, jstring str, jsize start, jsize len, jchar *buf) {
    if (orig_GetStringRegion == nullptr || buf == nullptr) return;
    orig_GetStringRegion(env, str, start, len, buf);
    if (g_str_hook_busy != 0 || !drisk_libc_in_ncirv()) return;
    g_str_hook_busy = 1;
    char ascii[1024];
    size_t cp = 0;
    for (jsize i = 0; i < len && cp + 1 < sizeof(ascii); i++) {
        ascii[cp++] = (char) (buf[i] < 0x80 ? buf[i] : '?');
    }
    ascii[cp] = 0;
    char fake[1024];
    if (drisk_spoof_path_str(ascii, fake, sizeof(fake))) {
        size_t fl = strlen(fake);
        if ((size_t) len >= fl) {
            for (size_t i = 0; i < fl; i++) buf[i] = (jchar) fake[i];
            drisk_str_log("GetStringRegion", ascii, fake);
        }
    }
    g_str_hook_busy = 0;
}

static jsize new_GetStringUTFLength(JNIEnv *env, jstring str) {
    if (orig_GetStringUTFLength == nullptr) return 0;
    if (g_str_hook_busy != 0 || !drisk_libc_in_ncirv() || str == nullptr) {
        return orig_GetStringUTFLength(env, str);
    }
    g_str_hook_busy = 1;
    char fake[1024];
    jsize r = orig_GetStringUTFLength(env, str);
    const char *s = orig_GetStringUTFChars != nullptr
                    ? orig_GetStringUTFChars(env, str, nullptr) : nullptr;
    if (s != nullptr && drisk_spoof_path_str(s, fake, sizeof(fake))) {
        r = (jsize) strlen(fake);
        if (orig_ReleaseStringUTFChars != nullptr) orig_ReleaseStringUTFChars(env, str, s);
    }
    g_str_hook_busy = 0;
    return r;
}

static jsize new_GetStringLength(JNIEnv *env, jstring str) {
    if (orig_GetStringLength == nullptr) return 0;
    if (g_str_hook_busy != 0 || !drisk_libc_in_ncirv() || str == nullptr) {
        return orig_GetStringLength(env, str);
    }
    g_str_hook_busy = 1;
    char fake[1024];
    jsize r = orig_GetStringLength(env, str);
    const char *s = orig_GetStringUTFChars != nullptr
                    ? orig_GetStringUTFChars(env, str, nullptr) : nullptr;
    if (s != nullptr && drisk_spoof_path_str(s, fake, sizeof(fake))) {
        r = (jsize) strlen(fake);
        if (orig_ReleaseStringUTFChars != nullptr) orig_ReleaseStringUTFChars(env, str, s);
    }
    g_str_hook_busy = 0;
    return r;
}

// 若 JNI 取回的字段/方法返回值本身是含虚拟根的 String，直接换成新 jstring，
// 覆盖 ApplicationInfo.dataDir、ContextImpl.mFilesDir / File.path 等反射读取。
static jobject drisk_spoof_jobj(JNIEnv *env, jobject obj, const char *fn) {
    if (obj == nullptr || s_jstring_cls == nullptr || g_str_hook_busy != 0 ||
        !drisk_libc_in_ncirv()) return obj;
    g_str_hook_busy = 1;
    jobject out = obj;
    if (env->IsInstanceOf(obj, s_jstring_cls)) {
        const char *s = orig_GetStringUTFChars != nullptr
                        ? orig_GetStringUTFChars(env, (jstring) obj, nullptr) : nullptr;
        if (s != nullptr) {
            char fake[1024];
            if (drisk_spoof_path_str(s, fake, sizeof(fake))) {
                if (orig_NewStringUTF != nullptr) {
                    jstring ns = orig_NewStringUTF(env, fake);
                    if (ns != nullptr) {
                        out = ns;
                        drisk_str_log(fn, s, fake);
                    }
                }
            }
            if (orig_ReleaseStringUTFChars != nullptr) {
                orig_ReleaseStringUTFChars(env, (jstring) obj, s);
            }
        }
    }
    g_str_hook_busy = 0;
    return out;
}

static jobject new_GetObjectField(JNIEnv *env, jobject obj, jfieldID fid) {
    jobject r = orig_GetObjectField != nullptr ? orig_GetObjectField(env, obj, fid) : nullptr;
    return drisk_spoof_jobj(env, r, "GetObjectField");
}
static jobject new_GetStaticObjectField(JNIEnv *env, jclass c, jfieldID fid) {
    jobject r = orig_GetStaticObjectField != nullptr ? orig_GetStaticObjectField(env, c, fid) : nullptr;
    return drisk_spoof_jobj(env, r, "GetStaticObjectField");
}
// 变参 JNI 调用按 6 个 uintptr_t 槽转发：getFilesDir()/getAbsolutePath()/Field.get()
// 均为 0~1 个对象参数，扩展寄存器/栈上的额外参数对变参函数无害。
static jobject new_CallObjectMethod(JNIEnv *env, jobject obj, jmethodID m, ...) {
    if (orig_CallObjectMethod == nullptr) return nullptr;
    va_list ap; va_start(ap, m);
    uintptr_t a0 = va_arg(ap, uintptr_t), a1 = va_arg(ap, uintptr_t);
    uintptr_t a2 = va_arg(ap, uintptr_t), a3 = va_arg(ap, uintptr_t);
    uintptr_t a4 = va_arg(ap, uintptr_t), a5 = va_arg(ap, uintptr_t);
    va_end(ap);
    g_str_hook_busy = 1;
    jobject r = orig_CallObjectMethod(env, obj, m, a0, a1, a2, a3, a4, a5);
    g_str_hook_busy = 0;
    return drisk_spoof_jobj(env, r, "CallObjectMethod");
}
static jobject new_CallObjectMethodV(JNIEnv *env, jobject obj, jmethodID m, va_list args) {
    jobject r = orig_CallObjectMethodV != nullptr ? orig_CallObjectMethodV(env, obj, m, args) : nullptr;
    return drisk_spoof_jobj(env, r, "CallObjectMethodV");
}
static jobject new_CallStaticObjectMethod(JNIEnv *env, jclass c, jmethodID m, ...) {
    if (orig_CallStaticObjectMethod == nullptr) return nullptr;
    va_list ap; va_start(ap, m);
    uintptr_t a0 = va_arg(ap, uintptr_t), a1 = va_arg(ap, uintptr_t);
    uintptr_t a2 = va_arg(ap, uintptr_t), a3 = va_arg(ap, uintptr_t);
    uintptr_t a4 = va_arg(ap, uintptr_t), a5 = va_arg(ap, uintptr_t);
    va_end(ap);
    g_str_hook_busy = 1;
    jobject r = orig_CallStaticObjectMethod(env, c, m, a0, a1, a2, a3, a4, a5);
    g_str_hook_busy = 0;
    return drisk_spoof_jobj(env, r, "CallStaticObjectMethod");
}
static jobject new_CallStaticObjectMethodV(JNIEnv *env, jclass c, jmethodID m, va_list args) {
    jobject r = orig_CallStaticObjectMethodV != nullptr ? orig_CallStaticObjectMethodV(env, c, m, args) : nullptr;
    return drisk_spoof_jobj(env, r, "CallStaticObjectMethodV");
}
static jstring new_NewStringUTF(JNIEnv *env, const char *utf) {
    if (g_str_hook_busy != 0 || !drisk_libc_in_ncirv() || orig_NewStringUTF == nullptr) {
        return orig_NewStringUTF != nullptr ? orig_NewStringUTF(env, utf) : nullptr;
    }
    g_str_hook_busy = 1;
    char fake[1024];
    jstring r;
    if (drisk_spoof_path_str(utf, fake, sizeof(fake))) {
        r = orig_NewStringUTF(env, fake);
        drisk_str_log("NewStringUTF", utf, fake);
    } else {
        r = orig_NewStringUTF(env, utf);
    }
    g_str_hook_busy = 0;
    return r;
}

static JNINativeInterface *s_patched_tbl = nullptr;

static void drisk_patch_jni_tbl(JNIEnv *env, JNINativeInterface **orig_out) {
    JNINativeInterface *orig_tbl = const_cast<JNINativeInterface *>(env->functions);
    if (orig_out != nullptr) *orig_out = orig_tbl;
    if (orig_tbl == nullptr) return;
    if (s_patched_tbl == nullptr) {
        JNINativeInterface *tbl = (JNINativeInterface *) malloc(sizeof(JNINativeInterface));
        if (tbl == nullptr) return;
        memcpy(tbl, orig_tbl, sizeof(JNINativeInterface));
        orig_GetStringUTFChars = orig_tbl->GetStringUTFChars;
        orig_ReleaseStringUTFChars = orig_tbl->ReleaseStringUTFChars;
        orig_GetStringChars = orig_tbl->GetStringChars;
        orig_ReleaseStringChars = orig_tbl->ReleaseStringChars;
        orig_GetStringUTFRegion = orig_tbl->GetStringUTFRegion;
        orig_GetStringRegion = orig_tbl->GetStringRegion;
        orig_GetStringUTFLength = orig_tbl->GetStringUTFLength;
        orig_GetStringLength = orig_tbl->GetStringLength;
        orig_GetObjectField = orig_tbl->GetObjectField;
        orig_GetStaticObjectField = orig_tbl->GetStaticObjectField;
        orig_CallObjectMethod = orig_tbl->CallObjectMethod;
        orig_CallObjectMethodV = orig_tbl->CallObjectMethodV;
        orig_CallStaticObjectMethod = orig_tbl->CallStaticObjectMethod;
        orig_CallStaticObjectMethodV = orig_tbl->CallStaticObjectMethodV;
        orig_NewStringUTF = orig_tbl->NewStringUTF;
        tbl->GetStringUTFChars = new_GetStringUTFChars;
        tbl->ReleaseStringUTFChars = new_ReleaseStringUTFChars;
        tbl->GetStringChars = new_GetStringChars;
        tbl->ReleaseStringChars = new_ReleaseStringChars;
        tbl->GetStringUTFRegion = new_GetStringUTFRegion;
        tbl->GetStringRegion = new_GetStringRegion;
        tbl->GetStringUTFLength = new_GetStringUTFLength;
        tbl->GetStringLength = new_GetStringLength;
        tbl->GetObjectField = new_GetObjectField;
        tbl->GetStaticObjectField = new_GetStaticObjectField;
        tbl->CallObjectMethod = new_CallObjectMethod;
        tbl->CallObjectMethodV = new_CallObjectMethodV;
        tbl->CallStaticObjectMethod = new_CallStaticObjectMethod;
        tbl->CallStaticObjectMethodV = new_CallStaticObjectMethodV;
        tbl->NewStringUTF = new_NewStringUTF;
        __sync_synchronize();
        s_patched_tbl = tbl;
        drisk_note(nullptr, "[DRISK] jni tbl clone dataDir-spoof installed offUTF=%zu offObj=%zu",
                   offsetof(JNINativeInterface, GetStringUTFChars),
                   offsetof(JNINativeInterface, GetObjectField));
    }
    env->functions = s_patched_tbl;
}
#endif

#if DRISK_NCIRV_SELF_ZERO
static uintptr_t g_ncirv_flag_addr = 0;
static void drisk_resolve_ncirv_flag(uintptr_t fn) {
    uint32_t i0 = 0, i1 = 0;
    memcpy(&i0, (const void *) fn, 4);
    memcpy(&i1, (const void *) (fn + 4), 4);
    if ((i0 & 0x9f000000) != 0x90000000) return;   // adrp
    if ((i1 & 0xffc00000) != 0xb9400000) return;   // ldr w, [x, #imm12<<2]
    int immlo = (i0 >> 29) & 3, immhi = (i0 >> 5) & 0x7ffff;
    int64_t imm = ((int64_t) ((immhi << 2) | immlo)) << 12;
    if (imm & (1LL << 32)) imm -= (1LL << 33);
    uintptr_t page = (fn & ~((uintptr_t) 0xfff)) + (uintptr_t) imm;
    int imm12 = (i1 >> 10) & 0xfff;
    g_ncirv_flag_addr = page + ((uintptr_t) imm12 << 2);
    drisk_note(nullptr, "[DRISK] ncirv flag addr=0x%lx fn=0x%lx ins=%08x %08x",
               (unsigned long) g_ncirv_flag_addr, (unsigned long) fn, i0, i1);
}
#endif

// 20261230aa: 不碰入口开关直接执行 ncirv 真身，专门验证 dataDir/JNI 字符串伪装是否生效
#if DRISK_RAW_PROBE
static jboolean drisk_probe_ncirv_raw(JNIEnv *env, jclass cls) {
    if (orig_ncirv == nullptr || cls == nullptr) return JNI_FALSE;
    g_ncirv_tid = (pid_t) syscall(__NR_gettid);
    g_libc_n = 0;
#if DRISK_STRING_SPOOF
    g_ncirv_str_n = 0;
    JNINativeInterface *orig_tbl = nullptr;
    drisk_patch_jni_tbl(env, &orig_tbl);
#endif
    jboolean r = orig_ncirv(env, cls);
    if (env->ExceptionCheck()) env->ExceptionClear();
#if DRISK_STRING_SPOOF
    if (orig_tbl != nullptr) env->functions = orig_tbl;
#endif
    g_ncirv_tid = 0;
    drisk_note(nullptr, "[DRISK] raw ncirv ret=%d strs=%d libc=%d",
               (int) r, g_ncirv_str_n, g_libc_n);
    return r;
}
#endif

// 20261230h: 验证开关——路径伪装后 ncirv 仍为 1，先强制返回 0 验证是否为唯一闸门
static jboolean new_ncirv(JNIEnv *env, jclass c) {
    sg_arm_drisk_syscall_tick();  // 20261230p: 首次 ncirv 时立即装 seccomp，不等心跳
    g_ncirv_tid = (pid_t) syscall(__NR_gettid);
    g_libc_n = 0;
#if DRISK_STRING_SPOOF
    g_ncirv_str_n = 0;
    JNINativeInterface *orig_tbl = nullptr;
    drisk_patch_jni_tbl(env, &orig_tbl);
#endif
#if DRISK_SPOOF_PATHS
    s_tl_capture = true;
    s_tl_capture_n = 0;
#endif
    bool flipped = false;
#if DRISK_NCIRV_SELF_ZERO
    uint32_t saved_flag = 0;
    if (g_ncirv_flag_addr >= 0x1000) {
        memcpy(&saved_flag, (const void *) g_ncirv_flag_addr, 4);
        if (saved_flag == 1) {
            uint32_t zero = 0;
            memcpy((void *) g_ncirv_flag_addr, &zero, 4);
            __sync_synchronize();
            flipped = true;
        }
    }
#endif
    jboolean r = orig_ncirv != nullptr ? orig_ncirv(env, c) : JNI_FALSE;
    g_ncirv_tid = 0;
#if DRISK_NCIRV_SELF_ZERO
    if (flipped) {
        memcpy((void *) g_ncirv_flag_addr, &saved_flag, 4);
        __sync_synchronize();
    }
#endif
#if DRISK_STRING_SPOOF
    if (orig_tbl != nullptr) env->functions = orig_tbl;
    g_ncirv_tid = 0;
#endif
#if DRISK_SPOOF_PATHS
    s_tl_capture = false;
    drisk_note(env, "[DRISK] call ncirv orig=%d paths=%d", (int) r, s_tl_capture_n);
#else
    drisk_note(env, "[DRISK] call ncirv orig=%d selfZero=%d strs=%d",
               (int) r, (int) flipped, g_ncirv_str_n);
#endif
#if DRISK_FORCE_NCIRV_FALSE
    if (r != JNI_FALSE) {
        drisk_note(env, "[DRISK] FORCE ncirv -> 0");
        return JNI_FALSE;
    }
#endif
    return r;
}
DRISK_WRAP_BOOL(ncis, orig_ncis)
DRISK_WRAP_BOOL(cer, orig_cer)
DRISK_WRAP_BOOL(ncrs, orig_ncrs)
DRISK_WRAP_BOOL(ncp, orig_ncp)
DRISK_WRAP_BOOL_FORCE0(nmgc, orig_nmgc)
DRISK_WRAP_BOOL_FORCE0(ccr, orig_ccr)
DRISK_WRAP_BOOL(cdr, orig_cdr)
DRISK_WRAP_BOOL(mpn, orig_mpn)
DRISK_WRAP_BOOL(checkRootStatus, orig_checkRootStatus)

static jint new_ncha(JNIEnv *env, jclass c, jint type) {
    jint r = orig_ncha != nullptr ? orig_ncha(env, c, type) : 0;
    drisk_note(env, "[DRISK] call ncha type=%d ret=%d", (int) type, (int) r);
    return r;
}

static jint new_getLicenseKeyStatus(JNIEnv *env, jclass c, jstring s) {
    jint r = orig_getLicenseKeyStatus != nullptr ? orig_getLicenseKeyStatus(env, c, s) : 0;
    drisk_note(env, "[DRISK] call getLicenseKeyStatus ret=%d", (int) r);
    return r;
}

static void new_stopMonitorPhoneRisk(JNIEnv *env, jclass c, jobject ctx) {
    drisk_note(env, "[DRISK] call stopMonitorPhoneRisk");
    if (orig_stopMonitorPhoneRisk != nullptr) orig_stopMonitorPhoneRisk(env, c, ctx);
}

static void drisk_log_json(JNIEnv *env, const char *tag, jobject obj) {
    if (obj == nullptr) {
        drisk_note(env, "[DRISK] %s=null", tag);
        return;
    }
    jclass c = env->GetObjectClass(obj);
    jmethodID m = env->GetMethodID(c, "toString", "()Ljava/lang/String;");
    if (m == nullptr) {
        env->ExceptionClear();
        drisk_note(env, "[DRISK] %s=no toString", tag);
        env->DeleteLocalRef(c);
        return;
    }
    jstring js = (jstring) env->CallObjectMethod(obj, m);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        js = nullptr;
    }
    if (js != nullptr) {
        const char *utf = env->GetStringUTFChars(js, nullptr);
        if (utf != nullptr) {
            drisk_note_chunked(env, tag, utf);
            env->ReleaseStringUTFChars(js, utf);
        }
        env->DeleteLocalRef(js);
    }
    env->DeleteLocalRef(c);
}

static jobject new_getPhoneRiskInfo(JNIEnv *env, jclass c, jobject ctx) {
    jobject r = orig_getPhoneRiskInfo != nullptr ? orig_getPhoneRiskInfo(env, c, ctx) : nullptr;
    drisk_log_json(env, "getPhoneRiskInfo", r);
    return r;
}

// ---------------------------------------------------------------- 初始化（仅 once）
static bool s_so_found = false;
static bool s_hooked = false;
static bool s_dumped = false;
static jobject s_app = nullptr;       // global ref: android.app.Application
static jobject s_loader = nullptr;    // global ref: guest ClassLoader
static jclass s_cls_tool = nullptr;   // global ref: NativeToolH
static jclass s_cls_risk = nullptr;   // global ref: CmftLiveRiskCheck

// 20261230a: 不用 dl_iterate_phdr——客体 App 通过 ClassLoader namespace 加载的
// libijmdetect-drisk.so 在 libblackbox.so 的 linker namespace 下不可见；
// /proc/self/maps 是进程级视图，实测可见（trace 32734 已核对）。
static bool drisk_so_in_maps(uintptr_t *base_out) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (f == nullptr) return false;
    char line[1024];
    bool found = false;
    uintptr_t seg_end = 0;   // 最后一个 drisk 文件映射段的结束地址
    uintptr_t first_base = 0;
    char prev_line[1024] = {0};
    while (fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long a = 0, b = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) != 3) { prev_line[0] = 0; continue; }
        bool is_drisk_file = strstr(line, "libijmdetect-drisk.so") != nullptr;
        bool is_adj_anon = seg_end != 0 && (uintptr_t) a == seg_end &&
                           strchr(line, '/') == nullptr && perms[2] == 'x';
        if (is_drisk_file) {
            found = true;
            if (first_base == 0) first_base = (uintptr_t) a;
            seg_end = (uintptr_t) b;
        }
        if (is_drisk_file || is_adj_anon) {
            if (g_drisk_lo == 0 || (uintptr_t) a < g_drisk_lo) g_drisk_lo = (uintptr_t) a;
            if ((uintptr_t) b > g_drisk_hi) g_drisk_hi = (uintptr_t) b;
        }
        snprintf(prev_line, sizeof(prev_line), "%s", line);
    }
    fclose(f);
    (void) prev_line;
    if (found && base_out != nullptr) *base_out = first_base;
    return found;
}

static jclass load_guest_class(JNIEnv *env, const char *name) {
    jclass out = nullptr;
    if (s_loader != nullptr) {
        jclass cl = env->FindClass("java/lang/ClassLoader");
        if (cl != nullptr) {
            jmethodID lm = env->GetMethodID(cl, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
            jstring jn = env->NewStringUTF(name);
            if (lm != nullptr && jn != nullptr) {
                jobject o = env->CallObjectMethod(s_loader, lm, jn);
                if (o != nullptr && !env->ExceptionCheck()) out = (jclass) o;
                else env->ExceptionClear();
            }
            if (jn != nullptr) env->DeleteLocalRef(jn);
            env->DeleteLocalRef(cl);
        }
    }
    if (out == nullptr) {
        out = env->FindClass(name);
        if (out == nullptr) env->ExceptionClear();
    }
    return out;
}

template <typename OrigT>
static void try_hook(JNIEnv *env, jclass cls, const char *name, const char *sig,
                     void *new_fn, OrigT *orig_ptr) {
    if (cls == nullptr || orig_ptr == nullptr || *orig_ptr != nullptr) return;
    void *orig = nullptr;
    bool ok = JniHook::HookJniFun(env, cls, name, sig, new_fn, &orig, true);
    if (ok && orig != nullptr) {
        *orig_ptr = (OrigT) orig;
        drisk_note(env, "[DRISK] hook %s %s OK orig=%p", name, sig, orig);
    } else {
        drisk_note(env, "[DRISK] hook %s %s FAILED", name, sig);
    }
}

static void drisk_install_hooks(JNIEnv *env) {
    drisk_install_libc_trace();
#if DRISK_SPOOF_PATHS
    drisk_install_path_hooks();
#endif
    // 取客体 Application 与 ClassLoader（s.d 字符串已解密，App 类不在系统 ClassLoader 里）
    jclass at = env->FindClass("android/app/ActivityThread");
    if (at != nullptr) {
        jmethodID ca = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
        if (ca != nullptr) {
            jobject app = env->CallStaticObjectMethod(at, ca);
            if (app != nullptr && !env->ExceptionCheck()) {
                s_app = env->NewGlobalRef(app);
                jclass ac = env->GetObjectClass(app);
                jmethodID gc = env->GetMethodID(ac, "getClassLoader", "()Ljava/lang/ClassLoader;");
                if (gc != nullptr) {
                    jobject loader = env->CallObjectMethod(app, gc);
                    if (loader != nullptr && !env->ExceptionCheck()) {
                        s_loader = env->NewGlobalRef(loader);
                        env->DeleteLocalRef(loader);
                    } else env->ExceptionClear();
                }
                env->DeleteLocalRef(ac);
                env->DeleteLocalRef(app);
            } else env->ExceptionClear();
        }
        env->DeleteLocalRef(at);
    } else env->ExceptionClear();
    drisk_note(env, "[DRISK] app=%p loader=%p", s_app, s_loader);

    jclass tool = load_guest_class(env, "com/ijm/detect/drisk/unexp/NativeToolH");
    if (tool != nullptr) {
        s_cls_tool = (jclass) env->NewGlobalRef(tool);
        env->DeleteLocalRef(tool);
        try_hook(env, s_cls_tool, "ncirv", "()Z", (void *) new_ncirv, &orig_ncirv);
#if DRISK_NCIRV_SELF_ZERO
        if (orig_ncirv != nullptr) drisk_resolve_ncirv_flag((uintptr_t) orig_ncirv);
#endif
        try_hook(env, s_cls_tool, "ncis", "()Z", (void *) new_ncis, &orig_ncis);
        try_hook(env, s_cls_tool, "cer", "()Z", (void *) new_cer, &orig_cer);
        try_hook(env, s_cls_tool, "ncrs", "()Z", (void *) new_ncrs, &orig_ncrs);
        try_hook(env, s_cls_tool, "ncp", "()Z", (void *) new_ncp, &orig_ncp);
        try_hook(env, s_cls_tool, "nmgc", "()Z", (void *) new_nmgc, &orig_nmgc);
        try_hook(env, s_cls_tool, "ccr", "()Z", (void *) new_ccr, &orig_ccr);
        try_hook(env, s_cls_tool, "cdr", "()Z", (void *) new_cdr, &orig_cdr);
    } else {
        drisk_note(env, "[DRISK] NativeToolH NOT FOUND");
    }

    // CmftLiveRiskCheck 的这几个方法在 DEX 里是 Java 包装（非 native），不 hook；
    // 仅直接调用 getPhoneRiskInfo(Context) 取 JSONObject 上报快照。
    jclass risk = load_guest_class(env, "com/cmft/jklive/manage/CmftLiveRiskCheck");
    if (risk != nullptr) {
        s_cls_risk = (jclass) env->NewGlobalRef(risk);
        env->DeleteLocalRef(risk);
    } else {
        drisk_note(env, "[DRISK] CmftLiveRiskCheck NOT FOUND");
    }
#if DRISK_STRING_SPOOF
    if (s_jstring_cls == nullptr) {
        jclass jsc = env->FindClass("java/lang/String");
        if (jsc != nullptr) {
            s_jstring_cls = (jclass) env->NewGlobalRef(jsc);
            env->DeleteLocalRef(jsc);
        } else {
            env->ExceptionClear();
        }
    }
    drisk_note(env, "[DRISK] jstring class=%p", s_jstring_cls);
#endif
    s_hooked = true;
}

static void drisk_direct_dump(JNIEnv *env) {
    drisk_note(env, "[DRISK] direct probe begin");
#if DRISK_RAW_PROBE && DRISK_NCIRV_SELF_ZERO && DRISK_STRING_SPOOF
    // 绕过入口开关直调真身，验证 dataDir/JNI 字符串伪装是否已足以让 ncirv 自然归 0
    drisk_probe_ncirv_raw(env, s_cls_tool);
#endif
    if (s_cls_tool != nullptr) {
        // 20261230b 实测：mpn / ncha 直调会导致 libart SIGSEGV，只保留已验证安全的 8 个 ()Z
        const char *names[] = {"ncirv", "ncis", "cer", "ncrs", "ncp", "nmgc", "ccr", "cdr"};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            jmethodID m = env->GetStaticMethodID(s_cls_tool, names[i], "()Z");
            if (m == nullptr) {
                env->ExceptionClear();
                drisk_note(env, "[DRISK] direct %s NO METHOD", names[i]);
                continue;
            }
#if DRISK_SPOOF_PATHS
            bool cap = (strcmp(names[i], "ncirv") == 0);
            if (cap) { s_tl_capture = true; s_tl_capture_n = 0; }
#else
            bool cap = false;
#endif
            jboolean r = env->CallStaticBooleanMethod(s_cls_tool, m);
#if DRISK_SPOOF_PATHS
            if (cap) s_tl_capture = false;
#endif
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                drisk_note(env, "[DRISK] direct %s EXCEPTION", names[i]);
            } else {
                drisk_note(env, "[DRISK] direct %s ret=%d%s", names[i], (int) r,
                           cap ? " (paths captured)" : "");
            }
        }
    }
    if (s_cls_risk != nullptr && s_app != nullptr) {
        jmethodID m = env->GetStaticMethodID(s_cls_risk, "getPhoneRiskInfo",
                                             "(Landroid/content/Context;)Lorg/json/JSONObject;");
        if (m != nullptr) {
            jobject o = env->CallStaticObjectMethod(s_cls_risk, m, s_app);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                drisk_note(env, "[DRISK] direct getPhoneRiskInfo EXCEPTION");
            } else {
                drisk_log_json(env, "direct getPhoneRiskInfo", o);
            }
            if (o != nullptr) env->DeleteLocalRef(o);
        } else {
            env->ExceptionClear();
            drisk_note(env, "[DRISK] direct getPhoneRiskInfo NO METHOD");
        }
    }
    drisk_note(env, "[DRISK] direct probe done");
    s_dumped = true;
}

void DriskProbe::tick(JNIEnv *env) {
#if DRISK_DEVICE_ID_ISOLATE
    // 20261231: deviceId 隔离独立于 drisk 库加载，每秒尝试定位并守护
    DeviceIdHook::tick(env);
#endif
    static int s_ticks = 0;
    s_ticks++;
    if (s_ticks == 1) {
        drisk_note(nullptr, "[DRISK] probe loaded vm=%p", (void *) BoxCore::getJavaVM());
    }
    if (s_dumped) return;
    if (env == nullptr) {
        JavaVM *vm = BoxCore::getJavaVM();
        if (vm == nullptr) {
            if (s_ticks <= 3) drisk_note(nullptr, "[DRISK] no JavaVM");
            return;
        }
        bool attached = false;
        if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
            int rc = vm->AttachCurrentThread(&env, nullptr);
            if (rc != 0) {
                if (s_ticks <= 3) drisk_note(nullptr, "[DRISK] attach FAIL rc=%d", rc);
                return;
            }
            attached = true;
        }
        tick(env);
        if (attached) vm->DetachCurrentThread();
        return;
    }
    uintptr_t base = 0;
    bool has_so = drisk_so_in_maps(&base);
    if (!s_so_found) {
        if (!has_so) {
            if (s_ticks % 10 == 0) drisk_note(env, "[DRISK] tick=%d waiting libijmdetect-drisk.so", s_ticks);
            return;
        }
        s_so_found = true;
        drisk_note(env, "[DRISK] libijmdetect-drisk.so found base=0x%lx tick=%d",
                   (unsigned long) base, s_ticks);
    }
    if (!s_hooked) drisk_install_hooks(env);
    if (s_hooked && !s_dumped) drisk_direct_dump(env);
}

// ---------------------------------------------------------------- 20261230o: syscall 层按路径伪装
// drisk 用内联 svc #0 直接发 openat/readlinkat/newfstatat/faccessat，绕开所有 libc 钩子。
// SelfGuard 的 seccomp BPF 把来自 drisk 代码段的这几种 syscall 引到 SIGSYS，这里按路径判断。
extern "C" void drisk_code_range(uintptr_t *lo, uintptr_t *hi) {
    if (lo != nullptr) *lo = g_drisk_lo;
    if (hi != nullptr) *hi = g_drisk_hi;
}

static long drisk_do_raw_syscall(int nr, uint64_t *r) {
    switch (nr) {
        case 48: return syscall(nr, (int) r[0], (const char *) (uintptr_t) r[1], (int) r[2]);
        case 56: return syscall(nr, (int) r[0], (const char *) (uintptr_t) r[1],
                                (int) r[2], (mode_t) r[3]);
        case 57: return syscall(nr, (int) r[0]);
        case 63: return syscall(nr, (int) r[0], (void *) (uintptr_t) r[1], (size_t) r[2]);
        case 78: return syscall(nr, (int) r[0], (const char *) (uintptr_t) r[1],
                                (char *) (uintptr_t) r[2], (size_t) r[3]);
        case 79: return syscall(nr, (int) r[0], (const char *) (uintptr_t) r[1],
                                (void *) (uintptr_t) r[2], (int) r[3]);
        case 80: return syscall(nr, (int) r[0], (struct stat *) (uintptr_t) r[1]);
        case 167: return syscall(nr, (int) r[0], (unsigned long) r[1],
                                 (unsigned long) r[2], (unsigned long) r[3],
                                 (unsigned long) r[4]);
        default: return -ENOSYS;
    }
}

static bool drisk_read_cstr(const char *p, char *out, size_t cap) {
    if (p == nullptr || (uintptr_t) p < 0x1000) return false;
    size_t n = 0;
    // SIGSYS 与发起 syscall 在同一线程同步执行，用户栈指针有效
    for (; n + 1 < cap; n++) {
        char c = p[n];
        out[n] = c;
        if (c == 0) break;
    }
    out[cap - 1] = 0;
    return n > 0;
}

static void drisk_fake_path(const char *orig, char *out, size_t cap) {
    const char *fake = strstr(orig, "/com.mobile.zcfwnew/");
    if (fake != nullptr) {
        snprintf(out, cap, "/data/user/0/com.mobile.zcfwnew/%s",
                 fake + strlen("/com.mobile.zcfwnew/"));
    } else {
        snprintf(out, cap, "/data/user/0/com.mobile.zcfwnew");
    }
}

// fd -> /proc 内容类别（openat 时登记，close 时清除）
static int g_proc_fd_kind[128] = {0};  // 1=maps, 2=task/*/status, 3=cmdline
static void drisk_tag_fd(int fd, const char *path) {
    if (fd < 0 || fd >= 128 || path == nullptr) return;
    if (strstr(path, "/proc/self/maps") != nullptr ||
        strstr(path, "/proc/") != nullptr && strstr(path, "/maps") != nullptr) {
        g_proc_fd_kind[fd] = 1;
    } else if (strstr(path, "/task/") != nullptr && strstr(path, "/status") != nullptr) {
        g_proc_fd_kind[fd] = 2;
    } else if (strstr(path, "/cmdline") != nullptr) {
        g_proc_fd_kind[fd] = 3;
    } else {
        g_proc_fd_kind[fd] = 0;
    }
}

static bool drisk_line_has_blackbox(const char *p, size_t n) {
    static const char *kw[] = {"top.niunaijun.blackbox", "libblackbox.so",
                               "/blackbox/data/", "BBoxHeartbeat", "DriskProbe"};
    for (size_t i = 0; i < sizeof(kw) / sizeof(kw[0]); i++) {
        size_t kl = strlen(kw[i]);
        if (n < kl) continue;
        for (size_t j = 0; j + kl <= n; j++) {
            if (memcmp(p + j, kw[i], kl) == 0) return true;
        }
    }
    return false;
}

static long drisk_filter_read(int fd, char *buf, long n) {
    if (n <= 0 || buf == nullptr) return n;
    int kind = (fd >= 0 && fd < 128) ? g_proc_fd_kind[fd] : 0;
    if (kind == 1) {
        char *out = buf, *p = buf;
        long left = n;
        while (left > 0) {
            char *nl = (char *) memchr(p, '\n', (size_t) left);
            size_t ll = nl != nullptr ? (size_t) (nl - p + 1) : (size_t) left;
            if (!drisk_line_has_blackbox(p, ll)) {
                if (out != p) memmove(out, p, ll);
                out += ll;
            }
            p += ll;
            left -= (long) ll;
        }
        return (long) (out - buf);
    }
    if (kind == 2 || kind == 3) {
        // 原地抹去含 blackbox 的字样，保持长度不变（避免 /proc 偏移错位）
        char *p = buf;
        long left = n;
        while (left > 0) {
            char *nl = (char *) memchr(p, '\n', (size_t) left);
            size_t ll = nl != nullptr ? (size_t) (nl - p + 1) : (size_t) left;
            if (drisk_line_has_blackbox(p, ll)) {
                for (size_t j = 0; j < ll; j++) {
                    if (p[j] == '\n' || p[j] == '\r') continue;
                    p[j] = (j == 0) ? '?' : ' ';
                }
            }
            p += ll;
            left -= (long) ll;
        }
    }
    return n;
}

// 20261230s: openat 时把 /proc/self/maps、task/*/status、cmdline 换成过滤后的 memfd，
// 这样 drisk 之后无论用裸 read 还是 libc fread，读到的都是抹掉黑盒痕迹的内容。
struct DriskCleanFd { int fd; char path[256]; struct stat st; bool have_st; off_t clean_size; };
static DriskCleanFd g_clean_fds[64];
static int g_clean_n = 0;
static int g_clean_next = 0;

static void drisk_clean_record(int fd, const char *path, const struct stat *st, off_t clean_size) {
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < g_clean_n; i++) {
        if (g_clean_fds[i].fd == fd) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < g_clean_n; i++) {
            if (fcntl(g_clean_fds[i].fd, F_GETFD) == -1 && errno == EBADF) { slot = i; break; }
        }
    }
    if (slot < 0) {
        if (g_clean_n < 64) slot = g_clean_n++;
        else slot = (g_clean_next++) & 63;
    }
    g_clean_fds[slot].fd = fd;
    strncpy(g_clean_fds[slot].path, path, sizeof(g_clean_fds[slot].path) - 1);
    g_clean_fds[slot].path[sizeof(g_clean_fds[slot].path) - 1] = 0;
    g_clean_fds[slot].have_st = (st != nullptr);
    if (st != nullptr) g_clean_fds[slot].st = *st;
    g_clean_fds[slot].clean_size = clean_size;
}

static void drisk_clean_remove(int fd) {
    for (int i = 0; i < g_clean_n; i++) {
        if (g_clean_fds[i].fd == fd) {
            g_clean_fds[i].fd = -1;
            g_clean_fds[i].have_st = false;
            return;
        }
    }
}

static const char *drisk_clean_lookup(int fd) {
    for (int i = 0; i < g_clean_n; i++) {
        if (g_clean_fds[i].fd == fd) return g_clean_fds[i].path;
    }
    return nullptr;
}

static bool drisk_clean_stat(int fd, struct stat *st) {
    if (fd < 0 || st == nullptr) return false;
    for (int i = 0; i < g_clean_n; i++) {
        if (g_clean_fds[i].fd == fd && g_clean_fds[i].have_st) {
            *st = g_clean_fds[i].st;
            st->st_size = g_clean_fds[i].clean_size;
            return true;
        }
    }
    return false;
}

static int drisk_make_clean_fd(int orig_fd, const char *path, int kind) {
    if (orig_fd < 0) return orig_fd;
    static char raw[262144];
    long got = syscall(__NR_pread64, orig_fd, raw, sizeof(raw) - 1, 0);
    if (got <= 0) return orig_fd;
    raw[got] = 0;
    struct stat orig_st;
    bool have_orig_st = (syscall(__NR_fstat, orig_fd, &orig_st) == 0);
    int mfd = (int) syscall(__NR_memfd_create, "jklive_cfg", 1 /* MFD_CLOEXEC */);
    if (mfd < 0) return orig_fd;

    static char out[262144];
    size_t olen = 0;
    char *p = raw;
    long left = got;
    while (left > 0) {
        char *nl = (char *) memchr(p, '\n', (size_t) left);
        size_t ll = nl != nullptr ? (size_t) (nl - p + 1) : (size_t) left;
        char line[4096];
        size_t cl = ll < sizeof(line) - 1 ? ll : sizeof(line) - 1;
        memcpy(line, p, cl);
        line[cl] = 0;
        if (kind == 1) {
            if (strstr(line, "libblackbox.so") != nullptr ||
                strstr(line, "DriskProbe") != nullptr ||
                strstr(line, "BBoxHeartbeat") != nullptr) {
                p += ll; left -= (long) ll;
                continue;
            }
            const char *vr = "/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/";
            char *hit = strstr(line, vr);
            if (hit != nullptr) {
                char tmp[4096];
                size_t head = (size_t) (hit - line);
                snprintf(tmp, sizeof(tmp), "%.*s/data/user/0/%s",
                         (int) head, line, hit + strlen(vr));
                cl = strlen(tmp);
                memcpy(line, tmp, cl);
            }
        } else if (kind == 2 || kind == 3) {
            if (kind == 2) {
                // 抹掉 seccomp / NO_NEW_PRIVS / SIGSYS 处理痕迹（ SIGSYS=31 -> bit 30）
                if (strncmp(line, "Seccomp:", 8) == 0) {
                    snprintf(line, sizeof(line), "Seccomp:\t0\n");
                    cl = strlen(line);
                } else if (strncmp(line, "NoNewPrivs:", 11) == 0) {
                    snprintf(line, sizeof(line), "NoNewPrivs:\t0\n");
                    cl = strlen(line);
                } else if (strncmp(line, "SigCgt:", 7) == 0 || strncmp(line, "SigBlk:", 7) == 0) {
                    unsigned long long mask = strtoull(line + 7, nullptr, 16);
                    mask &= ~(1ULL << 30);
                    snprintf(line, sizeof(line), "%.*s\t%016llx\n", 7, line, mask);
                    cl = strlen(line);
                }
            }
            if (drisk_line_has_blackbox(line, cl)) {
                for (size_t j = 0; j < cl; j++) {
                    if (line[j] == '\n' || line[j] == '\r') continue;
                    line[j] = (j == 0) ? '?' : ' ';
                }
            }
        }
        if (olen + cl < sizeof(out)) {
            memcpy(out + olen, line, cl);
            olen += cl;
        }
        p += ll;
        left -= (long) ll;
    }
    if (olen > 0) {
        long w = syscall(__NR_write, mfd, out, olen);
        (void) w;
    }
    syscall(__NR_lseek, mfd, 0, 0);
    drisk_clean_record(mfd, path, have_orig_st ? &orig_st : nullptr, (off_t) olen);
    syscall(__NR_close, orig_fd);
    return mfd;
}

// 返回 1 表示已处理（调用方跳过 svc、pc += 4）；0 表示不归本模块管。
extern "C" int drisk_syscall_filter(uintptr_t pc, int nr, uint64_t *r) {
    if (r == nullptr) return 0;
    if (g_drisk_lo == 0 || g_drisk_hi == 0 || pc < g_drisk_lo || pc >= g_drisk_hi) return 0;
    if (nr != 48 && nr != 56 && nr != 57 && nr != 63 && nr != 78 &&
        nr != 79 && nr != 80 && nr != 167) return 0;
    static int s_logged = 0;
    long res = 0;
    bool spoofed = false;
    char path[560];
    const char *p = (nr == 57) ? nullptr : (const char *) (uintptr_t) r[1];
    bool have_path = p != nullptr && drisk_read_cstr(p, path, sizeof(path));
    bool virt = have_path && strstr(path, "top.niunaijun.blackbox") != nullptr;

    if (nr == 78) {  // readlinkat：反查 /proc/.../fd 时把虚拟根改写成真机私有路径
        res = drisk_do_raw_syscall(nr, r);
        if (res > 0 && res < 1024) {
            char target[1024];
            char *buf = (char *) (uintptr_t) r[2];
            size_t cp = (size_t) res < sizeof(target) - 1 ? (size_t) res : sizeof(target) - 1;
            memcpy(target, buf, cp);
            target[cp] = 0;
            const char *orig_path = nullptr;
            if (strncmp(path, "/proc/self/fd/", 14) == 0) {
                orig_path = drisk_clean_lookup(atoi(path + 14));
            }
            if (orig_path != nullptr) {
                size_t l = strlen(orig_path);
                if (l < (size_t) r[3]) {
                    memcpy(buf, orig_path, l + 1);
                    res = (long) l;
                    spoofed = true;
                }
            } else if (strstr(target, "top.niunaijun.blackbox") != nullptr) {
                char out[1024];
                drisk_fake_path(target, out, sizeof(out));
                size_t l = strlen(out);
                if (l < (size_t) r[3]) {
                    memcpy(buf, out, l + 1);
                    res = (long) l;
                    spoofed = true;
                }
            }
        }
    } else if (nr == 56) {  // openat：/proc 敏感文件换成过滤后的 memfd，其余放行
        res = drisk_do_raw_syscall(nr, r);
        if (have_path && res >= 0 && ((int) r[2] & O_CREAT) == 0) {
            int kind = 0;
            if (strstr(path, "/proc/") != nullptr && strstr(path, "/maps") != nullptr) kind = 1;
            else if (strstr(path, "/proc/") != nullptr && strstr(path, "/status") != nullptr) kind = 2;
            else if (strstr(path, "/proc/") != nullptr && strstr(path, "/cmdline") != nullptr) kind = 3;
            if (kind != 0) {
                int clean = drisk_make_clean_fd((int) res, path, kind);
                if (clean != (int) res && s_logged < 40) {
                    s_logged++;
                    drisk_note(nullptr, "[DRISK-SYS] memfd swap %d -> %d kind=%d path=%.180s",
                               (int) res, clean, kind, path);
                }
                res = clean;
            }
        }
        if (have_path) drisk_tag_fd((int) res, path);
        if (virt && s_logged < 40) {
            s_logged++;
            drisk_note(nullptr, "[DRISK-SYS] openat allow fd=%ld path=%.220s", res, path);
        }
    } else if (nr == 57) {  // close
        int fd = (int) r[0];
        if (fd >= 0 && fd < 128) g_proc_fd_kind[fd] = 0;
        drisk_clean_remove(fd);
        res = drisk_do_raw_syscall(nr, r);
    } else if (nr == 63) {  // read：抹掉 /proc/self/maps 与 status/cmdline 中的黑盒痕迹
        res = drisk_do_raw_syscall(nr, r);
        if (res > 0) {
            long filtered = drisk_filter_read((int) r[0], (char *) (uintptr_t) r[1], res);
            if (filtered != res && s_logged < 60) {
                s_logged++;
                drisk_note(nullptr, "[DRISK-SYS] read filter fd=%d %ld -> %ld",
                           (int) r[0], res, filtered);
            }
            res = filtered;
        }
    } else if (nr == 80) {  // fstat：clean fd 还原成原 /proc 文件的 st_dev / st_ino
        res = drisk_do_raw_syscall(nr, r);
        if (res == 0 && drisk_clean_stat((int) r[0], (struct stat *) (uintptr_t) r[1])) {
            spoofed = true;
            if (s_logged < 60) {
                s_logged++;
                drisk_note(nullptr, "[DRISK-SYS] fstat clean fd=%d", (int) r[0]);
            }
        }
    } else if (nr == 79) {  // newfstatat：虚拟根路径 ENOENT；clean fd 还原原 /proc stat
        if (virt && ((int) r[3] & AT_EMPTY_PATH) == 0) {
            res = -ENOENT;
            spoofed = true;
        } else {
            res = drisk_do_raw_syscall(nr, r);
            int target_fd = (int) r[0];
            if (have_path && strncmp(path, "/proc/self/fd/", 14) == 0) {
                target_fd = atoi(path + 14);
            }
            if (res == 0 && drisk_clean_stat(target_fd, (struct stat *) (uintptr_t) r[2])) {
                spoofed = true;
            }
        }
    } else if (nr == 167) {  // prctl：PR_GET_SECCOMP(21) / PR_GET_NO_NEW_PRIVS(39) 谎报 0
        int opt = (int) r[0];
        if (opt == 21 || opt == 39) {
            res = 0;
            spoofed = true;
        } else {
            res = drisk_do_raw_syscall(nr, r);
        }
    } else if (virt && nr == 48) {  // faccessat
        res = -ENOENT;
        spoofed = true;
    } else {
        res = drisk_do_raw_syscall(nr, r);
    }

    if (spoofed && s_logged < 60) {
        s_logged++;
        drisk_note(nullptr, "[DRISK-SYS] spoof nr=%d pc=0x%lx path=%.180s res=%ld",
                   nr, (unsigned long) pc, have_path ? path : "?", res);
    }
    r[0] = (uint64_t) res;
    return 1;
}
