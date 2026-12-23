#include "CameraHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <android/log.h>
#include "Dobby/dobby.h"
#include "xdl.h"

static jclass gReporterCls = nullptr;
static jmethodID gReporterNote = nullptr;
static JavaVM *g_vm = nullptr;

// 通过 CrashFileReporter.note 落 trace（和 Java 侧 [HOOK] 探针同一文件）
static void cam_note(JNIEnv *env, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (env == nullptr) {
        ALOGD("%s", buf);
        return;
    }
    if (gReporterCls == nullptr) {
        jclass c = env->FindClass("top/niunaijun/blackbox/core/CrashFileReporter");
        if (c != nullptr) {
            gReporterCls = (jclass) env->NewGlobalRef(c);
            env->DeleteLocalRef(c);
        } else {
            env->ExceptionClear();
            ALOGD("%s", buf);
            return;
        }
    }
    if (gReporterNote == nullptr) {
        gReporterNote = env->GetStaticMethodID(gReporterCls, "note", "(Ljava/lang/String;)V");
        if (gReporterNote == nullptr) {
            env->ExceptionClear();
            ALOGD("%s", buf);
            return;
        }
    }
    jstring js = env->NewStringUTF(buf);
    if (js != nullptr) {
        env->CallStaticVoidMethod(gReporterCls, gReporterNote, js);
        env->DeleteLocalRef(js);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

// 任意线程（native C++ 钩子）写 trace：logcat 兜底 + 附加到 JVM 直接回注 trace。
static void cam_note_any(const char *text) {
    __android_log_print(ANDROID_LOG_WARN, "BBoxTrace", "%s", text);
    if (g_vm == nullptr) return;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != 0) return;
        attached = true;
    }
    if (env != nullptr) {
        cam_note(env, "%s", text);
    }
    if (attached) g_vm->DetachCurrentThread();
}

static void cam_note_obj(JNIEnv *env, const char *tag, jobject obj) {
    if (obj == nullptr) {
        cam_note(env, "[CAM1] %s=null", tag);
        return;
    }
    jclass c = env->GetObjectClass(obj);
    if (c == nullptr) {
        env->ExceptionClear();
        cam_note(env, "[CAM1] %s=?", tag);
        return;
    }
    jmethodID mToString = env->GetMethodID(c, "toString", "()Ljava/lang/String;");
    if (mToString != nullptr) {
        jstring s = (jstring) env->CallObjectMethod(obj, mToString);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            s = nullptr;
        }
        if (s != nullptr) {
            const char *utf = env->GetStringUTFChars(s, nullptr);
            if (utf != nullptr) {
                char tmp[240];
                snprintf(tmp, sizeof(tmp), "%.200s", utf);
                cam_note(env, "[CAM1] %s=%s", tag, tmp);
                env->ReleaseStringUTFChars(s, utf);
            }
            env->DeleteLocalRef(s);
        }
    } else {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(c);
}

static void cam_note_parcel_fields(JNIEnv *env, const char *tag, jobject parcel, jclass pc,
                                   jint origPos);

// AttributionSourceState 以 Parcel 传给 native_setup；marshall() 只拷贝不改 dataPosition。
// 打印前 96 字节 hex，大致布局：int version, int uid, int pid, writeString(pkg), writeString(tag) ...
static void cam_note_parcel(JNIEnv *env, const char *tag, jobject parcel) {
    if (parcel == nullptr) {
        cam_note(env, "[CAM1] %s=null", tag);
        return;
    }
    jclass pc = env->GetObjectClass(parcel);
    if (pc == nullptr) {
        env->ExceptionClear();
        cam_note(env, "[CAM1] %s=?", tag);
        return;
    }
    jmethodID mSize = env->GetMethodID(pc, "dataSize", "()I");
    jmethodID mPos = env->GetMethodID(pc, "dataPosition", "()I");
    jmethodID mMarshal = env->GetMethodID(pc, "marshall", "()[B");
    if (mSize == nullptr || mPos == nullptr || mMarshal == nullptr) {
        env->ExceptionClear();
        cam_note(env, "[CAM1] %s parcel-methods-missing", tag);
        env->DeleteLocalRef(pc);
        return;
    }
    jint size = env->CallIntMethod(parcel, mSize);
    jint pos = env->CallIntMethod(parcel, mPos);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(pc);
        cam_note(env, "[CAM1] %s parcel-size-fail", tag);
        return;
    }
    jbyteArray arr = (jbyteArray) env->CallObjectMethod(parcel, mMarshal);
    if (env->ExceptionCheck() || arr == nullptr) {
        jthrowable mex = env->ExceptionCheck() ? env->ExceptionOccurred() : nullptr;
        env->ExceptionClear();
        cam_note(env, "[CAM1] %s parcel size=%d pos=%d marshall-fail", tag, (int) size, (int) pos);
        if (mex != nullptr) {
            cam_note_obj(env, "marshall-ex", (jobject) mex);
            env->DeleteLocalRef(mex);
        }
        cam_note_parcel_fields(env, tag, parcel, pc, pos);
        env->DeleteLocalRef(pc);
        return;
    }
    jsize len = env->GetArrayLength(arr);
    jint n = len > 96 ? 96 : len;
    jbyte buf[96];
    env->GetByteArrayRegion(arr, 0, n, buf);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(arr);
        env->DeleteLocalRef(pc);
        return;
    }
    char hex[96 * 2 + 1];
    static const char *d = "0123456789abcdef";
    for (jint i = 0; i < n; i++) {
        unsigned char b = (unsigned char) buf[i];
        hex[i * 2] = d[b >> 4];
        hex[i * 2 + 1] = d[b & 0xf];
    }
    hex[n * 2] = 0;
    cam_note(env, "[CAM1] %s parcel size=%d pos=%d len=%d hex=%s",
             tag, (int) size, (int) pos, (int) len, hex);
    env->DeleteLocalRef(arr);
    env->DeleteLocalRef(pc);
}

// marshall() 失败时退回逐字段读：AttributionSourceState 大致是
// int version, int uid, int pid, string pkg, string tag ...；读完还原 dataPosition。
static void cam_note_parcel_fields(JNIEnv *env, const char *tag, jobject parcel, jclass pc,
                                   jint origPos) {
    jmethodID mSetPos = env->GetMethodID(pc, "setDataPosition", "(I)V");
    jmethodID mReadInt = env->GetMethodID(pc, "readInt", "()I");
    jmethodID mReadString = env->GetMethodID(pc, "readString", "()Ljava/lang/String;");
    if (mSetPos == nullptr || mReadInt == nullptr || mReadString == nullptr) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    env->CallVoidMethod(parcel, mSetPos, 0);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    jint i0 = env->CallIntMethod(parcel, mReadInt);
    jint i1 = (env->ExceptionCheck() ? 0 : env->CallIntMethod(parcel, mReadInt));
    jint i2 = (env->ExceptionCheck() ? 0 : env->CallIntMethod(parcel, mReadInt));
    if (env->ExceptionCheck()) env->ExceptionClear();
    char s1[128];
    char s2[128];
    s1[0] = 0;
    s2[0] = 0;
    for (int k = 0; k < 2; k++) {
        jstring js = (jstring) env->CallObjectMethod(parcel, mReadString);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            break;
        }
        if (js != nullptr) {
            const char *u = env->GetStringUTFChars(js, nullptr);
            if (u != nullptr) {
                snprintf(k == 0 ? s1 : s2, 128, "%.96s", u);
                env->ReleaseStringUTFChars(js, u);
            }
            env->DeleteLocalRef(js);
        }
    }
    cam_note(env, "[CAM1] %s fields i0=%d i1=%d i2=%d s1=%s s2=%s",
             tag, (int) i0, (int) i1, (int) i2, s1, s2);
    env->CallVoidMethod(parcel, mSetPos, origPos);
    if (env->ExceptionCheck()) env->ExceptionClear();
}

static void cam_dump_native_parcel(JNIEnv *env, const char *tag, jobject jparcel);

// 20261218l: setup17 窗口标记（thread_local）。用于无条件记录窗口内所有 binder 事务
// （不管 token 是不是 ICamera），验证 -1 是否来自 vivo 的其它服务调用。
// 必须在 setup17 钩子之前声明（tx_after 里也会用到）。
static thread_local int g_in_setup17 = 0;
static int g_in17_logs = 0;
static bool g_cam_sym_scanned = false;
static bool g_cam_got_tried = false;
static bool g_cam_as_probe_done = false;
static bool g_cam_call_probe_done = false;
static void cam_scan_camera_symbols();
static void cam_install_connect_got_probe();
static void cam_probe_attribution_once(JNIEnv *env, jobject parcel);
static void cam_probe_native_setup_calls(uintptr_t fn);
static void cam_hret1_java_fix(JNIEnv *env, jobject thiz);

// 20261218v: 首次 setup17 把 orig native_setup 前 5632 字节按 44 words/行打到 trace，
// 离线还原成 ELF .text 反汇编，直接看 readFromParcel 之后的控制流与 return -1 位置。
static bool g_cam_code_dumped = false;
static void cam_dump_native_setup_code(uintptr_t fn) {
    if (g_cam_code_dumped || fn == 0) return;
    g_cam_code_dumped = true;
    const uint32_t *w = (const uint32_t *) fn;
    char buf[512];
    for (int line = 0; line < 32; line++) {
        int p = snprintf(buf, sizeof(buf), "[CAM1] nd%02d", line);
        for (int k = 0; k < 44; k++) {
            int add = snprintf(buf + p, sizeof(buf) - (size_t) p, " %08x",
                               w[line * 44 + k]);
            if (add <= 0 || p + add >= (int) sizeof(buf) - 1) break;
            p += add;
        }
        cam_note_any(buf);
    }
}

// ---------------------------------------------------------------- Android 17 (vivo API 37)
// Java 侧实际签名（trace camenv methods 实测）：
//   native_setup(java.lang.Object, int, android.content.res.CameraCompatibilityInfo,
//                boolean, android.os.Parcel, int) -> int
// 旧签名 (Object, int, int, String) 在 API 37 上 GetMethodID 直接失败（20261218d 的 hook FAILED）。
HOOK_JNI(jint, camera_native_setup17, JNIEnv *env, jobject thiz, jobject camera_this,
         jint cameraId, jobject compatInfo, jboolean forceSlowJpeg,
         jobject attributionParcel, jint devicePolicy) {
    cam_note(env, "[CAM1] setup17 enter id=%d compatObj=%d forceSlow=%d policy=%d uid=%d euid=%d pid=%d tid=%d",
             (int) cameraId, compatInfo == nullptr ? 0 : 1, (int) forceSlowJpeg,
             (int) devicePolicy, (int) getuid(), (int) geteuid(), (int) getpid(),
             (int) syscall(__NR_gettid));
    cam_note_obj(env, "setup17 compat", compatInfo);
    cam_note_parcel(env, "setup17 attr", attributionParcel);
    cam_dump_native_parcel(env, "setup17 attrRaw", attributionParcel);
    cam_dump_native_setup_code((uintptr_t) orig_camera_native_setup17);
    if (!g_cam_sym_scanned) {
        g_cam_sym_scanned = true;
        cam_scan_camera_symbols();
    }
    // 20261218u: got 探针先跑——readFromParcel 的已解析地址要从它的重定位槽里取
    if (!g_cam_got_tried) {
        g_cam_got_tried = true;
        cam_install_connect_got_probe();
    }
    if (!g_cam_as_probe_done) {
        g_cam_as_probe_done = true;
        cam_probe_attribution_once(env, attributionParcel);
    }
    if (!g_cam_call_probe_done) {
        g_cam_call_probe_done = true;
        cam_probe_native_setup_calls((uintptr_t) orig_camera_native_setup17);
    }
    // 20261218z: trace 926 实测置 true 后 setup17 首次 ret=0（Camera::connect/binder 全通），
    // 但第二次 open 是新的 Java Camera 对象，字段又变回 false → 每次进入都置一次。
    cam_hret1_java_fix(env, thiz);
    g_in_setup17++;
    jint ret = orig_camera_native_setup17(env, thiz, camera_this, cameraId, compatInfo,
                                          forceSlowJpeg, attributionParcel, devicePolicy);
    g_in_setup17--;
    // 20261218r: 之前直接在异常挂起状态下调 cam_note（JNI），CallStaticVoidMethod 会被
    // 挂起异常拦掉 → [orig-threw-exception] 从未落盘，只看到 Java 层的 "Unknown camera
    // error"。这里先 ExceptionOccurred + Clear，再打消息（含类名/消息）后回填行为不变。
    if (env->ExceptionCheck()) {
        jthrowable ex = env->ExceptionOccurred();
        env->ExceptionClear();
        if (ex != nullptr) {
            cam_note_obj(env, "setup17 orig-ex", (jobject) ex);
            env->DeleteLocalRef(ex);
        }
        cam_note(env, "[CAM1] setup17 id=%d orig-had-exception ret=%d", (int) cameraId, (int) ret);
    }
    cam_note(env, "[CAM1] setup17 id=%d -> ret=%d", (int) cameraId, (int) ret);
    return ret;
}

// ---------------------------------------------------------------- 旧版兜底（API < 37）
HOOK_JNI(jint, camera_native_setupLegacy, JNIEnv *env, jobject thiz, jobject camera_this,
         jint cameraId, jint halVersion, jstring packageName) {
    char pkg[160];
    pkg[0] = 0;
    if (packageName != nullptr) {
        const char *s = env->GetStringUTFChars(packageName, nullptr);
        if (s != nullptr) {
            snprintf(pkg, sizeof(pkg), "%s", s);
            env->ReleaseStringUTFChars(packageName, s);
        }
    }
    jint ret = orig_camera_native_setupLegacy(env, thiz, camera_this, cameraId, halVersion,
                                              packageName);
    cam_note(env, "[CAM1] legacy id=%d hal=%d pkg=%s uid=%d euid=%d pid=%d tid=%d -> ret=%d",
             (int) cameraId, (int) halVersion, pkg, (int) getuid(), (int) geteuid(),
             (int) getpid(), (int) syscall(__NR_gettid), (int) ret);
    return ret;
}

// ---------------------------------------------------------------- 20261218f: libcamera_client 层
// native_setup 返回 -1 (PERMISSION_DENIED) 而不是 -13(-EACCES)/-19(NO_INIT)，
// 按 Camera.cpp：该值只可能来自 Camera::getCameraInfo 或 sendCommand 的 rc 透传。
// 这里在 C++ 符号层把 Camera::connect / getCameraInfo 的入参与返回值记下来。
static void *(*orig_cxx_connect)(int, int, int, int, const void *, int) = nullptr;
static int (*orig_cxx_getinfo)(int, int, const void *, int, void *) = nullptr;

static void *new_cxx_connect(int cameraId, int targetSdk, int rotationOverride, int forceSlow,
                             const void *attr, int policy) {
    void *ret = orig_cxx_connect != nullptr
                ? orig_cxx_connect(cameraId, targetSdk, rotationOverride, forceSlow, attr, policy)
                : nullptr;
    char buf[320];
    snprintf(buf, sizeof(buf),
             "[CAM1] cxx connect id=%d sdk=%d rot=%d slow=%d policy=%d attr=%p -> %p",
             cameraId, targetSdk, rotationOverride, forceSlow, policy, attr, ret);
    cam_note_any(buf);
    return ret;
}

static int new_cxx_getinfo(int cameraId, int rotationOverride, const void *attr, int policy,
                           void *info) {
    int ret = orig_cxx_getinfo != nullptr
              ? orig_cxx_getinfo(cameraId, rotationOverride, attr, policy, info)
              : -999;
    char buf[320];
    snprintf(buf, sizeof(buf),
             "[CAM1] cxx getCameraInfo id=%d rot=%d policy=%d attr=%p -> %d",
             cameraId, rotationOverride, policy, attr, ret);
    cam_note_any(buf);
    return ret;
}

static void hook_cxx_symbol(void *lib, const char *sym, const char *label) {
    void *addr = xdl_sym(lib, sym, nullptr);
    if (addr == nullptr) {
        char nbuf[200];
        snprintf(nbuf, sizeof(nbuf), "[CAM1] cxx sym NOTFOUND %s", label);
        cam_note_any(nbuf);
        return;
    }
    bool isConnect = strstr(label, "connect") != nullptr;
    void **orig = isConnect ? (void **) &orig_cxx_connect : (void **) &orig_cxx_getinfo;
    if (*orig != nullptr) {
        cam_note_any("[CAM1] cxx sym already hooked");
        return;
    }
    void *repl = isConnect ? (void *) new_cxx_connect : (void *) new_cxx_getinfo;
    int r = DobbyHook(addr, repl, orig);
    char buf[330];
    snprintf(buf, sizeof(buf), "[CAM1] cxx hook %s -> %s addr=%p orig=%p",
             label, r == 0 ? "ok" : "FAIL", addr, *orig);
    cam_note_any(buf);
}

// ---------------------------------------------------------------- 20261218i: binder 事务窥探
// 上一版只钩了 IPCThreadState::transact，结果 0 命中（连 Camera2 的 Java 侧事务都没抓到），
// 说明该入口在 API 37 上要么被 LTO 内联、要么不是实际调用点。本版同时钩
// BpBinder::transact（所有 C++/NDK/Java 代理事务的必经虚函数），并加 probe：
// 前 6 条非相机事务无论 token 是什么都记一行，证明钩子确实在跑、顺便暴露真实 token 文本。
// 日志前缀 [CAMTX]。
typedef int32_t (*IpcTransactFn)(void *, int32_t, uint32_t, const void *, void *, uint32_t);
typedef int32_t (*BpTransactFn)(void *, uint32_t, const void *, void *, uint32_t);
static IpcTransactFn g_orig_transact = nullptr;
static BpTransactFn g_orig_bp_transact = nullptr;
static const uint8_t *(*g_parcel_data)(const void *) = nullptr;
static size_t (*g_parcel_pos)(const void *) = nullptr;
static size_t (*g_parcel_size)(const void *) = nullptr;
static void (*g_parcel_setpos)(const void *, size_t) = nullptr;
static thread_local int g_tx_lock = 0;
static int g_cam_tx_logs = 0;
static int g_tx_total = 0;
static int g_tx_probes = 0;

static int32_t tx_read_i32(const uint8_t *raw, size_t sz, size_t off) {
    if (raw == nullptr || off + 4 > sz) return 0;
    int32_t v;
    memcpy(&v, raw + off, 4);
    return v;
}

// 直接把 Java Parcel 的 native 缓冲区摊开：android.os.Parcel 里有 mNativePtr(long)
// 指向 libbinder 的 Parcel*；用已解析的 data/dataSize/dataPosition 取原始字节。
static void cam_dump_native_parcel(JNIEnv *env, const char *tag, jobject jparcel) {
    if (jparcel == nullptr) return;
    if (g_parcel_data == nullptr || g_parcel_pos == nullptr || g_parcel_size == nullptr) {
        cam_note(env, "[CAM1] %s native parcel syms missing", tag);
        return;
    }
    jclass pc = env->GetObjectClass(jparcel);
    jfieldID fid = env->GetFieldID(pc, "mNativePtr", "J");
    if (fid == nullptr) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        cam_note(env, "[CAM1] %s mNativePtr field NOTFOUND", tag);
        env->DeleteLocalRef(pc);
        return;
    }
    jlong nptr = env->GetLongField(jparcel, fid);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (nptr == 0) {
        cam_note(env, "[CAM1] %s mNativePtr=0", tag);
        env->DeleteLocalRef(pc);
        return;
    }
    const void *p = reinterpret_cast<const void *>(nptr);
    const uint8_t *raw = g_parcel_data(p);
    size_t sz = g_parcel_size(p);
    size_t pos = g_parcel_pos(p);
    char hex[2 * 120 + 1];
    int hp = 0;
    if (raw != nullptr) {
        static const char *hd = "0123456789abcdef";
        size_t n = sz < 120 ? sz : 120;
        for (size_t i = 0; i < n; i++) {
            hex[hp++] = hd[raw[i] >> 4];
            hex[hp++] = hd[raw[i] & 0xf];
        }
    }
    hex[hp] = 0;
    cam_note(env, "[CAM1] %s native pos=%d sz=%d h=%.240s", tag, (int) pos, (int) sz, hex);
    env->DeleteLocalRef(pc);
}

static thread_local char g_tx_dbg[220];   // 本线程最近一次 tx_scan 的诊断串（sz + 前 40 字节 hex）

// 兜底：不管什么头部布局，直接在原始数据里按 UTF-16 搜 "ICamera"，
// 再从命中点向两侧扩展出整个可打印 ASCII token。
static bool tx_find_camera_utf16(const uint8_t *raw, size_t sz, char *token, int cap,
                                 size_t *argOffOut) {
    static const char pat[] = "ICamera";
    size_t limit = sz < 8192 ? sz : 8192;
    for (size_t off = 0; off + 14 <= limit; off += 2) {
        bool hit = true;
        for (int k = 0; k < 7; k++) {
            if (raw[off + k * 2] != (uint8_t) pat[k] || raw[off + k * 2 + 1] != 0) {
                hit = false;
                break;
            }
        }
        if (!hit) continue;
        size_t st = off;
        while (st >= 2 && off - st < 200) {
            uint8_t c0 = raw[st - 2], c1 = raw[st - 1];
            if (c1 != 0 || c0 < 32 || c0 > 126) break;
            st -= 2;
        }
        size_t en = off + 14;
        while (en + 2 <= limit && en - st < 200) {
            uint8_t c0 = raw[en], c1 = raw[en + 1];
            if (c1 != 0 || c0 < 32 || c0 > 126) break;
            en += 2;
        }
        int len = (int) ((en - st) / 2);
        int j = 0;
        for (int i = 0; i < len && j < cap - 1; i++) token[j++] = (char) raw[st + i * 2];
        token[j] = 0;
        if (st >= 4 && tx_read_i32(raw, sz, st - 4) == len) {
            *argOffOut = st + (((size_t) len * 2 + 3) & ~(size_t) 3);
        }
        return true;
    }
    return false;
}

// 扫 Parcel 原始数据里的 UTF-16 interface token。Android 17 的 Parcel 缓冲区开头
// 似乎还有附加头（Java 侧 readInt@0 读出的是 dataSize），所以 base 从 0 试到 8，
// 并且不再限定 token 首字母；同时记录 sz+hex 供下轮判读真实布局。
static void tx_scan(const void *data, char *token, int cap, size_t *argOffOut) {
    token[0] = 0;
    *argOffOut = 0;
    g_tx_dbg[0] = 0;
    if (g_parcel_data == nullptr || g_parcel_pos == nullptr || g_parcel_size == nullptr
        || g_parcel_setpos == nullptr || data == nullptr) {
        snprintf(g_tx_dbg, sizeof(g_tx_dbg), "nofn data=%p", data);
        return;
    }
    size_t save = g_parcel_pos(data);
    g_parcel_setpos(data, 0);
    const uint8_t *raw = g_parcel_data(data);
    size_t sz = g_parcel_size(data);
    int p = snprintf(g_tx_dbg, sizeof(g_tx_dbg), "raw=%d sz=%d h=",
                     raw != nullptr ? 1 : 0, (int) sz);
    if (raw != nullptr) {
        static const char *hd = "0123456789abcdef";
        size_t n = sz < 40 ? sz : 40;
        for (size_t i = 0; i < n && p < (int) sizeof(g_tx_dbg) - 3; i++) {
            g_tx_dbg[p++] = hd[raw[i] >> 4];
            g_tx_dbg[p++] = hd[raw[i] & 0xf];
        }
        g_tx_dbg[p] = 0;
        for (int base = 0; base <= 8 && token[0] == 0; base += 4) {
            if ((size_t) base + 4 > sz) break;
            int32_t len = tx_read_i32(raw, sz, (size_t) base);
            if (len < 4 || len > 96) continue;
            if ((size_t) base + 4 + (size_t) len * 2 > sz) continue;
            const uint8_t *q = raw + base + 4;
            int j = 0;
            bool ok = true;
            for (int i = 0; i < len; i++) {
                uint16_t c = (uint16_t) (q[i * 2] | (q[i * 2 + 1] << 8));
                if (c < 32 || c > 126) { ok = false; break; }
                if (j < cap - 1) token[j++] = (char) c;
            }
            if (!ok) continue;
            token[j] = 0;
            *argOffOut = (size_t) base + 4 + (((size_t) len * 2 + 3) & ~(size_t) 3);
            break;
        }
        if (token[0] == 0) {
            char tmp[120];
            size_t ao = 0;
            if (tx_find_camera_utf16(raw, sz, tmp, (int) sizeof(tmp), &ao)) {
                snprintf(token, cap, "%s", tmp);
                *argOffOut = ao;
            }
        }
    }
    g_parcel_setpos(data, save);
}

// g_tx_lock 仍为 1（防止 cam_note_any 内部再触发 binder 递归）。
static void tx_after(int handle, uint32_t code, const void *data, void *reply,
                     size_t argOff, const char *token, int32_t ret) {
    bool cam = token[0] != 0 && strstr(token, "ICamera") != nullptr;
    int total = __sync_add_and_fetch(&g_tx_total, 1);
    int ex = 999, svc = -999, r0 = 0, r1 = 0, r2 = 0;
    if (reply != nullptr && g_parcel_data && g_parcel_pos && g_parcel_size
        && g_parcel_setpos) {
        size_t save = g_parcel_pos(reply);
        g_parcel_setpos(reply, 0);
        const uint8_t *rb = g_parcel_data(reply);
        size_t sz = g_parcel_size(reply);
        r0 = tx_read_i32(rb, sz, 0);
        r1 = tx_read_i32(rb, sz, 4);
        r2 = tx_read_i32(rb, sz, 8);
        // Status::writeToParcel: int32 exception; 若非 0 则 String16 msg + trace，
        // EX_SERVICE_SPECIFIC(-8) 时再跟 int32 serviceSpecificErrorCode。
        ex = r0;
        if (ex == -8) {
            size_t off = 4;
            int32_t slen = tx_read_i32(rb, sz, off);
            off += 4;
            if (slen > 0 && slen < 4096) off += (((size_t) slen * 2 + 3) & ~(size_t) 3);
            int32_t hdr = tx_read_i32(rb, sz, off);
            off += 4;
            if (hdr > 0 && hdr < 4096) off += (size_t) hdr;
            svc = tx_read_i32(rb, sz, off);
        }
        g_parcel_setpos(reply, save);
    }
    if (!cam) {
        // setup17 窗口内的所有非相机事务（ServiceManager / vivo 权限服务等）
        if (g_in_setup17 > 0 && g_in17_logs < 80) {
            g_in17_logs++;
            char ibuf[560];
            snprintf(ibuf, sizeof(ibuf),
                     "[CAMTX] in17#%d tok=%.48s code=%u ret=%d ex=%d svc=%d r0=%d r1=%d r2=%d %s",
                     g_in17_logs, token[0] != 0 ? token : "-", (unsigned) code,
                     (int) ret, ex, svc, r0, r1, r2, g_tx_dbg);
            cam_note_any(ibuf);
        }
        int n = __sync_fetch_and_add(&g_tx_probes, 1);
        if (n < 6) {
            char pbuf[440];
            snprintf(pbuf, sizeof(pbuf), "[CAMTX] probe#%d/%d code=%u ret=%d tok=%.48s %s",
                     n, total, (unsigned) code, (int) ret,
                     token[0] != 0 ? token : "-", g_tx_dbg);
            cam_note_any(pbuf);
        }
        return;
    }
    if (g_cam_tx_logs >= 240) return;
    g_cam_tx_logs++;
    int a0 = 0, a1 = 0, a2 = 0;
    if (g_parcel_data && g_parcel_pos && g_parcel_size && g_parcel_setpos
        && data != nullptr && argOff > 0) {
        size_t save = g_parcel_pos(data);
        g_parcel_setpos(data, 0);
        const uint8_t *raw = g_parcel_data(data);
        size_t sz = g_parcel_size(data);
        a0 = tx_read_i32(raw, sz, argOff);
        a1 = tx_read_i32(raw, sz, argOff + 4);
        a2 = tx_read_i32(raw, sz, argOff + 8);
        g_parcel_setpos(data, save);
    }
    char buf[420];
    snprintf(buf, sizeof(buf),
             "[CAMTX] %.44s code=%u ret=%d tid=%d a0=%d a1=%d a2=%d ex=%d svc=%d r0=%d r1=%d r2=%d",
             token, (unsigned) code, (int) ret, (int) syscall(__NR_gettid),
             a0, a1, a2, ex, svc, r0, r1, r2);
    cam_note_any(buf);
    // 原始字节摊开（仅前 24 条相机事务，防止 trace 膨胀）
    if (g_cam_tx_logs <= 24) {
        static const char *hd = "0123456789abcdef";
        char hex[2 * 150 + 1];
        int hp = 0;
        if (g_parcel_data && g_parcel_pos && g_parcel_size && g_parcel_setpos
            && data != nullptr) {
            size_t save = g_parcel_pos(data);
            g_parcel_setpos(data, 0);
            const uint8_t *raw = g_parcel_data(data);
            size_t sz = g_parcel_size(data);
            size_t n = sz < 150 ? sz : 150;
            for (size_t i = 0; raw != nullptr && i < n; i++) {
                hex[hp++] = hd[raw[i] >> 4];
                hex[hp++] = hd[raw[i] & 0xf];
            }
            g_parcel_setpos(data, save);
        }
        hex[hp] = 0;
        snprintf(buf, sizeof(buf), "[CAMTX] req ok=%d code=%u h=%.300s",
                 data != nullptr ? 1 : 0, (unsigned) code, hex);
        cam_note_any(buf);
        hp = 0;
        size_t rsz = 0;
        if (reply != nullptr && g_parcel_data && g_parcel_pos && g_parcel_size
            && g_parcel_setpos) {
            size_t save = g_parcel_pos(reply);
            g_parcel_setpos(reply, 0);
            const uint8_t *rb = g_parcel_data(reply);
            rsz = g_parcel_size(reply);
            size_t n = rsz < 64 ? rsz : 64;
            for (size_t i = 0; rb != nullptr && i < n; i++) {
                hex[hp++] = hd[rb[i] >> 4];
                hex[hp++] = hd[rb[i] & 0xf];
            }
            g_parcel_setpos(reply, save);
        }
        hex[hp] = 0;
        snprintf(buf, sizeof(buf), "[CAMTX] rsp sz=%d h=%.128s", (int) rsz, hex);
        cam_note_any(buf);
    }
}

static int32_t my_ipc_transact(void *self, int32_t handle, uint32_t code,
                               const void *data, void *reply, uint32_t flags) {
    if (g_orig_transact == nullptr) return -999;
    if (g_tx_lock != 0) {
        return g_orig_transact(self, handle, code, data, reply, flags);
    }
    g_tx_lock = 1;
    char token[120];
    size_t argOff = 0;
    tx_scan(data, token, (int) sizeof(token), &argOff);
    int32_t ret = g_orig_transact(self, handle, code, data, reply, flags);
    tx_after(handle, code, data, reply, argOff, token, ret);
    g_tx_lock = 0;
    return ret;
}

// BpBinder 的 handle 不在入参里，统一记 -1；靠 token + code 区分。
static int32_t my_bp_transact(void *self, uint32_t code, const void *data,
                              void *reply, uint32_t flags) {
    if (g_orig_bp_transact == nullptr) return -999;
    if (g_tx_lock != 0) {
        return g_orig_bp_transact(self, code, data, reply, flags);
    }
    g_tx_lock = 1;
    char token[120];
    size_t argOff = 0;
    tx_scan(data, token, (int) sizeof(token), &argOff);
    int32_t ret = g_orig_bp_transact(self, code, data, reply, flags);
    tx_after(-1, code, data, reply, argOff, token, ret);
    g_tx_lock = 0;
    return ret;
}

static void init_cam_tx_spy() {
    void *bl = xdl_open("libbinder.so", XDL_DEFAULT);
    if (bl == nullptr) {
        cam_note_any("[CAMTX] libbinder.so not found");
        return;
    }
    g_parcel_data = (const uint8_t *(*)(const void *)) xdl_sym(
            bl, "_ZNK7android6Parcel4dataEv", nullptr);
    g_parcel_pos = (size_t (*)(const void *)) xdl_sym(
            bl, "_ZNK7android6Parcel12dataPositionEv", nullptr);
    g_parcel_size = (size_t (*)(const void *)) xdl_sym(
            bl, "_ZNK7android6Parcel8dataSizeEv", nullptr);
    g_parcel_setpos = (void (*)(const void *, size_t)) xdl_sym(
            bl, "_ZNK7android6Parcel15setDataPositionEm", nullptr);
    void *tr = xdl_sym(bl, "_ZN7android14IPCThreadState8transactEijRKNS_6ParcelEPS1_j", nullptr);
    void *bp = xdl_sym(bl, "_ZN7android8BpBinder8transactEjRKNS_6ParcelEPS1_j", nullptr);
    char buf[300];
    if (g_parcel_data == nullptr || g_parcel_pos == nullptr
        || g_parcel_size == nullptr || g_parcel_setpos == nullptr) {
        snprintf(buf, sizeof(buf),
                 "[CAMTX] parcel sym missing data=%d pos=%d size=%d setpos=%d",
                 g_parcel_data != nullptr, g_parcel_pos != nullptr,
                 g_parcel_size != nullptr, g_parcel_setpos != nullptr);
        cam_note_any(buf);
    } else {
        int r1 = -1, r2 = -1;
        if (tr != nullptr) {
            r1 = DobbyHook(tr, (void *) my_ipc_transact, (void **) &g_orig_transact);
        }
        if (bp != nullptr) {
            r2 = DobbyHook(bp, (void *) my_bp_transact, (void **) &g_orig_bp_transact);
        }
        snprintf(buf, sizeof(buf),
                 "[CAMTX] hooks ipc=%d(addr=%p) bp=%d(addr=%p) orig=%p/%p",
                 r1, tr, r2, bp, (void *) g_orig_transact, (void *) g_orig_bp_transact);
        cam_note_any(buf);
    }
    xdl_close(bl);
}

// ---------------------------------------------------------------- 20261218p/r: libcamera_client 只读探针
// 20261218pq: 直接用 DobbyHook 钩 libcamera_client 导出符号会自伤——build q 在
// BpCameraService::getCameraInfo 首次命中后，SIGSEGV 于 libcamera_client.so+0x3c33c，
// si_addr 恰为 Dobby orig trampoline（0x70b5848214），属 Dobby 重定位/跳板问题。
// 20261218r 起**只做只读 ELF 解析，不再对 libcamera_client 打任何 Dobby 钩子**：
//  - [CAM1] csym   列出 Camera*connect*/getCameraInfo 导出符号与首两条指令；
//  - [CAM1] cthunk 解码 BTI 前缀 + B/BL thunk 的真实内部目标地址（[bti c; b tgt]），
//    并解析目标命中的最近动态符号，后续再决定安全探测方式。
static uintptr_t g_cam_connect_export = 0;
static uintptr_t g_cam_bconnect_export = 0;
static uintptr_t g_cam_as_read_addr = 0;

static int cam_sym_scan_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void) sz;
    (void) arg;
    const char *nm = info->dlpi_name;
    if (nm == nullptr || strstr(nm, "libcamera_client.so") == nullptr) {
        return 0;
    }
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (ElfW(Dyn) *) (bias + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (dyn == nullptr) {
        cam_note_any("[CAM1] csym no PT_DYNAMIC");
        return 1;
    }
    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    const uint32_t *sysv = nullptr;
    const uint32_t *gnu = nullptr;
    for (ElfW(Dyn) *e = dyn; e->d_tag != DT_NULL; e++) {
        if (e->d_tag == DT_SYMTAB) symtab = (const ElfW(Sym) *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_STRTAB) strtab = (const char *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_HASH) sysv = (const uint32_t *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_GNU_HASH) gnu = (const uint32_t *) (bias + e->d_un.d_ptr);
    }
    if (symtab == nullptr || strtab == nullptr) {
        cam_note_any("[CAM1] csym symtab missing");
        return 1;
    }
    size_t cnt = 0;
    if (sysv != nullptr) {
        cnt = sysv[1];
    } else if (gnu != nullptr) {
        uint32_t nbuckets = gnu[0];
        uint32_t symoffset = gnu[1];
        uint32_t bloom_sz = gnu[2];
        const uint32_t *buckets = gnu + 4 + bloom_sz * (sizeof(ElfW(Addr)) / 4);
        const uint32_t *chains = buckets + nbuckets;
        uint32_t maxidx = 0;
        for (uint32_t i = 0; i < nbuckets; i++) {
            if (buckets[i] > maxidx) maxidx = buckets[i];
        }
        if (maxidx < symoffset) {
            cnt = symoffset;
        } else {
            uint32_t idx = maxidx;
            while (!(chains[idx - symoffset] & 1u) && idx < 200000) idx++;
            cnt = (size_t) idx + 1;
        }
    }
    if (cnt == 0 || cnt > 200000) {
        cam_note_any("[CAM1] csym count invalid");
        return 1;
    }
    int found = 0;
    int shown = 0;
    int stub_logs = 0;
    for (size_t i = 0; i < cnt; i++) {
        const ElfW(Sym) &s = symtab[i];
        if (s.st_name == 0 || s.st_name > (1u << 20)) continue;
        const char *name = strtab + s.st_name;
        if (strnlen(name, 240) >= 200) continue;
        if (strstr(name, "Camera") == nullptr) continue;
        bool isConn = strstr(name, "connect") != nullptr
                      && strstr(name, "disconnect") == nullptr;
        bool isInfo = strstr(name, "getCameraInfo") != nullptr;
        if (!isConn && !isInfo) continue;
        found++;
        void *addr = (void *) (bias + s.st_value);
        if (strcmp(name,
                   "_ZN7android6Camera7connectEiiRKNS_7content3res23CameraCompatibilityInfoEbRKNS1_22AttributionSourceStateEi")
            == 0) {
            g_cam_connect_export = (uintptr_t) addr;
        }
        if (strcmp(name,
                   "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE7connectEiiRKNS_7content3res23CameraCompatibilityInfoEbRKNS5_22AttributionSourceStateEi")
            == 0) {
            g_cam_bconnect_export = (uintptr_t) addr;
        }
        uint32_t i0 = 0, i1 = 0;
        if (s.st_value != 0 && s.st_size >= 4) {
            memcpy(&i0, addr, sizeof(i0));
            if (s.st_size >= 8) memcpy(&i1, (const char *) addr + 4, sizeof(i1));
        }
        if (shown < 24) {
            shown++;
            char lb[520];
            snprintf(lb, sizeof(lb),
                     "[CAM1] csym %s addr=%p val=0x%lx size=%lu i0=%08x i1=%08x",
                     name, addr, (unsigned long) s.st_value,
                     (unsigned long) s.st_size, i0, i1);
            cam_note_any(lb);
        }
#if defined(__aarch64__)
        // 20261218r: 只读解码 thunk，不再对 libcamera_client 做任何 DobbyHook
        // （build q 钩 BpCameraService::getCameraInfo 后首次命中即 SIGSEGV，
        //  fault addr == Dobby orig trampoline，钩子自身把函数打坏）。
        // API 37 的 8 字节导出多为 [bti {c,j,jc}; b <内部实现>]，B 偏移以第二条指令为基准。
        if (s.st_value != 0 && stub_logs < 12) {
            uint32_t bti = 0;
            uint32_t ins = i0;
            uintptr_t insAddr = (uintptr_t) addr;
            if ((i0 & 0xFFFFFC1Fu) == 0xD503241Fu) {   // bti / bti c / bti j / bti jc
                bti = i0;
                ins = i1;
                insAddr = (uintptr_t) addr + 4;
            }
            uint32_t op = ins & 0xFC000000u;
            if (op == 0x14000000u || op == 0x94000000u) {   // B / BL
                int32_t imm = (int32_t) (ins & 0x03FFFFFFu);
                if (imm & 0x02000000) imm |= (int32_t) 0xFC000000u;
                uintptr_t tgt = (uintptr_t) ((intptr_t) insAddr + (intptr_t) imm * 4);
                const char *tname = "?";
                uintptr_t tval = 0;
                size_t tsize = 0;
                bool exact = false;
                uintptr_t best = 0;
                for (size_t k = 0; k < cnt; k++) {
                    const ElfW(Sym) &t = symtab[k];
                    if (t.st_value == 0 || t.st_name == 0 || t.st_name > (1u << 20)) continue;
                    uintptr_t a = bias + t.st_value;
                    if (a == tgt) {
                        tname = strtab + t.st_name;
                        tval = t.st_value;
                        tsize = t.st_size;
                        exact = true;
                        break;
                    }
                    if (a < tgt && a > best) {
                        best = a;
                        tname = strtab + t.st_name;
                        tval = t.st_value;
                        tsize = t.st_size;
                    }
                }
                stub_logs++;
                char tb[520];
                snprintf(tb, sizeof(tb),
                         "[CAM1] cthunk %s bti=%08x op=%s ins=%08x i1=%08x tgt=0x%lx dval=0x%lx "
                         "%s=%.100s +0x%lx size=%lu",
                         name, bti, op == 0x94000000u ? "BL" : "B", ins, i1,
                         (unsigned long) tgt, (unsigned long) (tgt - bias),
                         exact ? "sym" : "near", tname,
                         (unsigned long) (tgt - (bias + tval)), (unsigned long) tsize);
                cam_note_any(tb);
            }
        }
#endif
    }
    char sb[180];
    snprintf(sb, sizeof(sb), "[CAM1] csym done found=%d shown=%d syms=%lu",
             found, shown, (unsigned long) cnt);
    cam_note_any(sb);
    return 1;
}

static void cam_scan_camera_symbols() {
    dl_iterate_phdr(cam_sym_scan_cb, nullptr);
}

// ---------------------------------------------------------------- 20261218s: GOT 探针
// build r 日志（trace 3128）：setup17 进入→返回 -1 全程 0 条 binder 事务、0 条 JNI 异常
// （marshall-fail 只是因为 attr Parcel 里含 AttributionSourceState 的 binder token，
// native readFromParcel 正常），-1 即 -EPERM，Java 因此落到 "Unknown camera error"。
// 要分清 “Camera::connect 被调用了、返回 null” 还是 “vivo native_setup 在调 connect 前
// 本地早退”，本版仍不补任何 libcamera_client 代码：只在 native_setup 所在模块的
// GOT/重定位表里找 Camera::connect 的槽，把槽值换成 gate（gate 保存并原样传回
// x0..x5 与原 x8 间接返回指针）：记录入参 → 调原函数 → 记录返回值与 sret 槽里的
// sp<Camera> 裸指针。全程只 mprotect + 写数据。仅安装于导出地址已知且槽值
// 与导出地址一致（已 BIND_NOW 解析）时才替换。
#if defined(__aarch64__)
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
extern "C" uintptr_t g_cam_connect_orig = 0;
extern "C" void cam_connect_gate();
extern "C" uintptr_t g_cam_bconnect_orig = 0;
extern "C" void cam_bconnect_gate();
// 20261218w 编译修复: cam_known_name 在 cam_as_gate 定义之前就引用了它，补前置声明。
extern "C" void cam_as_gate();

static int g_cam_connect_entries = 0;
static int g_cam_connect_leaves = 0;
static int g_cam_bconnect_entries = 0;
static int g_cam_bconnect_leaves = 0;

static int cam_patch_ptr_slot(uintptr_t slot, uintptr_t val) {
    long pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) pgsz = 4096;
    uintptr_t pg = slot & ~((uintptr_t) pgsz - 1);
    if (mprotect((void *) pg, (size_t) pgsz, PROT_READ | PROT_WRITE) != 0) return -1;
    memcpy((void *) slot, &val, sizeof(val));
    __sync_synchronize();
    return 0;
}

// 20261218u: CameraBase<Camera>::connect 与 Camera::connect 同签名（6 参 + x8 sret），
// 但不同入口/不同 orig；单独给它一套 gate，确认 native_setup 是否绕过 Camera::connect
// 直接调 CameraBase::connect。
extern "C" void cam_bconnect_pre(uint64_t *f) {
    int n = __sync_add_and_fetch(&g_cam_bconnect_entries, 1);
    if (n <= 48) {
        char buf[520];
        snprintf(buf, sizeof(buf),
                 "[CAM1] cxx bconnect enter#%d x0=%ld x1=0x%lx x2=0x%lx x3=0x%lx x4=0x%lx "
                 "x5=0x%lx x8=0x%lx tid=%d in17=%d",
                 n, (long) f[0], (unsigned long) f[1], (unsigned long) f[2],
                 (unsigned long) f[3], (unsigned long) f[4], (unsigned long) f[5],
                 (unsigned long) f[8], (int) syscall(__NR_gettid), g_in_setup17);
        cam_note_any(buf);
    }
}

extern "C" void cam_bconnect_post(uint64_t *f) {
    int n = __sync_add_and_fetch(&g_cam_bconnect_leaves, 1);
    uint64_t sret = f[8];
    uint64_t camObj = 0;
    if (sret >= 0x1000 && sret < 0x0000800000000000ULL) {
        memcpy(&camObj, (const void *) (uintptr_t) sret, sizeof(camObj));
    }
    if (n <= 48) {
        char buf[340];
        snprintf(buf, sizeof(buf),
                 "[CAM1] cxx bconnect leave#%d x0=0x%lx sret=0x%lx spCam=0x%lx tid=%d",
                 n, (unsigned long) f[0], (unsigned long) sret, (unsigned long) camObj,
                 (int) syscall(__NR_gettid));
        cam_note_any(buf);
    }
}

__asm__(
        ".text\n"
        ".global cam_bconnect_gate\n"
        ".type cam_bconnect_gate, %function\n"
        "cam_bconnect_gate:\n"
        "  bti jc\n"
        "  stp x29, x30, [sp, #-112]!\n"
        "  mov x29, sp\n"
        "  stp x0, x1, [sp, #16]\n"
        "  stp x2, x3, [sp, #32]\n"
        "  stp x4, x5, [sp, #48]\n"
        "  stp x6, x7, [sp, #64]\n"
        "  stp x8, xzr, [sp, #80]\n"
        "  add x0, sp, #16\n"
        "  bl cam_bconnect_pre\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  ldp x2, x3, [sp, #32]\n"
        "  ldp x4, x5, [sp, #48]\n"
        "  ldp x6, x7, [sp, #64]\n"
        "  ldr x8, [sp, #80]\n"
        "  adrp x16, g_cam_bconnect_orig\n"
        "  ldr x16, [x16, :lo12:g_cam_bconnect_orig]\n"
        "  cbz x16, 1f\n"
        "  blr x16\n"
        "  stp x0, x1, [sp, #16]\n"
        "  add x0, sp, #16\n"
        "  bl cam_bconnect_post\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  b 2f\n"
        "1:\n"
        "  mov x0, xzr\n"
        "2:\n"
        "  ldp x29, x30, [sp], #112\n"
        "  ret\n"
        ".size cam_bconnect_gate, .-cam_bconnect_gate\n");


extern "C" void cam_connect_pre(uint64_t *f) {
    int n = __sync_add_and_fetch(&g_cam_connect_entries, 1);
    if (n <= 48) {
        char buf[520];
        snprintf(buf, sizeof(buf),
                 "[CAM1] cxx connect enter#%d x0=%ld x1=0x%lx x2=0x%lx x3=0x%lx x4=0x%lx "
                 "x5=0x%lx x8=0x%lx tid=%d in17=%d",
                 n, (long) f[0], (unsigned long) f[1], (unsigned long) f[2],
                 (unsigned long) f[3], (unsigned long) f[4], (unsigned long) f[5],
                 (unsigned long) f[8], (int) syscall(__NR_gettid), g_in_setup17);
        cam_note_any(buf);
    }
}

extern "C" void cam_connect_post(uint64_t *f) {
    int n = __sync_add_and_fetch(&g_cam_connect_leaves, 1);
    uint64_t sret = f[8];
    uint64_t camObj = 0;
    if (sret >= 0x1000 && sret < 0x0000800000000000ULL) {
        memcpy(&camObj, (const void *) (uintptr_t) sret, sizeof(camObj));
    }
    if (n <= 48) {
        char buf[340];
        snprintf(buf, sizeof(buf),
                 "[CAM1] cxx connect leave#%d x0=0x%lx sret=0x%lx spCam=0x%lx tid=%d",
                 n, (unsigned long) f[0], (unsigned long) sret, (unsigned long) camObj,
                 (int) syscall(__NR_gettid));
        cam_note_any(buf);
    }
}

__asm__(
        ".text\n"
        ".global cam_connect_gate\n"
        ".type cam_connect_gate, %function\n"
        "cam_connect_gate:\n"
        "  bti jc\n"
        "  stp x29, x30, [sp, #-112]!\n"
        "  mov x29, sp\n"
        "  stp x0, x1, [sp, #16]\n"
        "  stp x2, x3, [sp, #32]\n"
        "  stp x4, x5, [sp, #48]\n"
        "  stp x6, x7, [sp, #64]\n"
        "  stp x8, xzr, [sp, #80]\n"
        "  add x0, sp, #16\n"
        "  bl cam_connect_pre\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  ldp x2, x3, [sp, #32]\n"
        "  ldp x4, x5, [sp, #48]\n"
        "  ldp x6, x7, [sp, #64]\n"
        "  ldr x8, [sp, #80]\n"
        "  adrp x16, g_cam_connect_orig\n"
        "  ldr x16, [x16, :lo12:g_cam_connect_orig]\n"
        "  cbz x16, 1f\n"
        "  blr x16\n"
        "  stp x0, x1, [sp, #16]\n"
        "  add x0, sp, #16\n"
        "  bl cam_connect_post\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  b 2f\n"
        "1:\n"
        "  mov x0, xzr\n"
        "2:\n"
        "  ldp x29, x30, [sp], #112\n"
        "  ret\n"
        ".size cam_connect_gate, .-cam_connect_gate\n");

// ---------------------------------------------------------------- 20261218v: 通用调用追踪 + 代码 dump
// trace 18723（build u）实测：native_setup 里 readFromParcel 被调用且 ret=0（as enter#1 ret=0，
// 说明归因源反序列化正常），但没有 binder、没有 Camera::connect 命中就立刻 return -1。
// 本版做两件事定位它在 readFromParcel 之后到底走到哪、从哪返回 -1：
//  1) 对 libandroid_runtime 里另外三个强相关槽（CameraBase::getCameraInfo /
//     CameraCompatibilityInfo_toNative / CameraBase::getNumberOfCameras）装通用 trace gate
//     （保存 x0-x8 + id → 记入参 → 调原函数 → 记返回值）；
//  2) 首次 setup17 把 orig 函数开头 5632 字节按 32-bit 字打到 trace（`[CAM1] ndXX ...`），
//     离线还原反汇编，直接看 readFromParcel 之后的控制流和 -1 返回点。
#define CAM_TRACE_MAX 8
extern "C" uintptr_t g_cam_trace_orig0 = 0;
extern "C" uintptr_t g_cam_trace_orig1 = 0;
extern "C" uintptr_t g_cam_trace_orig2 = 0;
extern "C" void cam_tr_gate0();
extern "C" void cam_tr_gate1();
extern "C" void cam_tr_gate2();

static const char *const kCamTraceSyms[CAM_TRACE_MAX] = {
        "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE13getCameraInfoEiRKNS_7content3res23CameraCompatibilityInfoERKNS5_22AttributionSourceStateEiPNS_8hardware10CameraInfoE",
        "_ZN7android52android_content_res_CameraCompatibilityInfo_toNativeEP7_JNIEnvP8_jobjectPNS_7content3res23CameraCompatibilityInfoE",
        "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE18getNumberOfCamerasERKNS_7content22AttributionSourceStateEi",
        nullptr, nullptr, nullptr, nullptr, nullptr};
static const char *const kCamTraceTags[CAM_TRACE_MAX] = {
        "getCameraInfo", "compatToNative", "getNumberOfCameras", "?", "?", "?", "?", "?"};
static int g_cam_trace_cnt[CAM_TRACE_MAX] = {0};
static uintptr_t g_cam_trace_old[CAM_TRACE_MAX] = {0};

static uintptr_t cam_trace_gate_for(int ti) {
    if (ti == 0) return (uintptr_t) cam_tr_gate0;
    if (ti == 1) return (uintptr_t) cam_tr_gate1;
    if (ti == 2) return (uintptr_t) cam_tr_gate2;
    return 0;
}

static uintptr_t *cam_trace_orig_slot(int ti) {
    if (ti == 0) return &g_cam_trace_orig0;
    if (ti == 1) return &g_cam_trace_orig1;
    if (ti == 2) return &g_cam_trace_orig2;
    return nullptr;
}

extern "C" void cam_trace_pre(uint64_t *f, uint64_t id, uint64_t ip0) {
    if (id >= CAM_TRACE_MAX) return;
    int n = __sync_add_and_fetch(&g_cam_trace_cnt[id], 1);
    if (n <= 24) {
        char buf[540];
        snprintf(buf, sizeof(buf),
                 "[CAM1] tr %s enter#%d x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx x4=0x%lx "
                 "x5=0x%lx ip0=0x%lx tid=%d in17=%d",
                 kCamTraceTags[id], n, (unsigned long) f[0], (unsigned long) f[1],
                 (unsigned long) f[2], (unsigned long) f[3], (unsigned long) f[4],
                 (unsigned long) f[5], (unsigned long) ip0, (int) syscall(__NR_gettid),
                 g_in_setup17);
        cam_note_any(buf);
    }
}

extern "C" void cam_trace_post(uint64_t *f, uint64_t id) {
    if (id >= CAM_TRACE_MAX) return;
    int n = g_cam_trace_cnt[id];
    if (n <= 24) {
        char buf[360];
        snprintf(buf, sizeof(buf), "[CAM1] tr %s leave#%d ret=0x%lx x1=0x%lx tid=%d",
                 kCamTraceTags[id], n, (unsigned long) f[0], (unsigned long) f[1],
                 (int) syscall(__NR_gettid));
        cam_note_any(buf);
    }
}

// 20261218w: 三个 trace gate 各自独立编译成完整门（不再经 x16 传 id / 不再查表）。
// trace 26479 里 tr gate 第一次命中就崩在 `ldr x17,[x17,x16,lsl#3]`（id 寄存器 x16
// 变成了大指针，cam_trace_pre 都没打 enter），所以直接干掉 id 寄存器和全局表：
// 每个门自己 mov x1,#id、自己 adrp+ldr 专属 orig 槽（和 as gate 生效的写法一致），
// 并把入口 x16 当诊断值传给 pre（记 ip0=）。
#define CAM_TR_GATE_BODY(N, ORIG) \
        ".text\n" \
        ".global cam_tr_gate" #N "\n" \
        ".type cam_tr_gate" #N ", %function\n" \
        "cam_tr_gate" #N ":\n" \
        "  bti jc\n" \
        "  sub sp, sp, #176\n" \
        "  stp x29, x30, [sp, #0]\n" \
        "  mov x29, sp\n" \
        "  stp x0, x1, [sp, #16]\n" \
        "  stp x2, x3, [sp, #32]\n" \
        "  stp x4, x5, [sp, #48]\n" \
        "  stp x6, x7, [sp, #64]\n" \
        "  stp x8, x16, [sp, #80]\n" \
        "  add x0, sp, #16\n" \
        "  mov x1, #" #N "\n" \
        "  ldr x2, [sp, #88]\n" \
        "  bl cam_trace_pre\n" \
        "  ldp x0, x1, [sp, #16]\n" \
        "  ldp x2, x3, [sp, #32]\n" \
        "  ldp x4, x5, [sp, #48]\n" \
        "  ldp x6, x7, [sp, #64]\n" \
        "  ldp x8, x16, [sp, #80]\n" \
        "  adrp x17, " #ORIG "\n" \
        "  ldr x17, [x17, :lo12:" #ORIG "]\n" \
        "  cbz x17, 1f\n" \
        "  blr x17\n" \
        "  b 2f\n" \
        "1:\n" \
        "  mov x0, xzr\n" \
        "2:\n" \
        "  stp x0, x1, [sp, #96]\n" \
        "  mov x1, #" #N "\n" \
        "  add x0, sp, #96\n" \
        "  bl cam_trace_post\n" \
        "  ldp x0, x1, [sp, #96]\n" \
        "  ldp x29, x30, [sp], #176\n" \
        "  ret\n" \
        ".size cam_tr_gate" #N ", .-cam_tr_gate" #N "\n"

__asm__(CAM_TR_GATE_BODY(0, g_cam_trace_orig0));
__asm__(CAM_TR_GATE_BODY(1, g_cam_trace_orig1));
__asm__(CAM_TR_GATE_BODY(2, g_cam_trace_orig2));

// ---------------------------------------------------------------- 20261218w: native_setup 调用点探测
// trace 26479 的 nd dump 反汇编出 vivo native_setup 的关键控制流（相对函数入口偏移）：
//   0x98  bl 0x165c   (env, attrParcel, 1, attr@sp+0x38)  -> 走 readFromParcel，返回 0 才继续，否则 -22
//   0xc8  bl 0x180af4 (env, compatObj, compat@sp+0x18)    -> 返回 0 才继续，否则 -22
//   0x10c bl 0x11f124 (env, x1) 返回 bool；false -> 0x2e4 直接 mov w19,#-1（无异常）
//   0x114 bl 0x17ed24 -> w0 当第二参
//   0x13c bl 0x180b24 (id, w0, compat, forceSlow, attr, policy)，x8=&sp<Camera>（sret）
//   ...
// 本版不再靠 gate 猜，直接在首次 setup17 时读这些 bl 指令、解出目标（PLT 槽 + 槽值/名字），
// 并把几个被调 helper 的开头机器码 dump 出来（h_ret1=0x11f124 就是 -1 那个判断的候选）。
struct CamRtRanges {
    uintptr_t lo;
    uintptr_t hi;
    int segs;
};

static int cam_rt_range_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void) sz;
    CamRtRanges *r = (CamRtRanges *) arg;
    if (info->dlpi_name == nullptr || strstr(info->dlpi_name, "libandroid_runtime.so") == nullptr)
        return 0;
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) &p = info->dlpi_phdr[i];
        if (p.p_type != PT_LOAD) continue;
        uintptr_t lo = bias + (uintptr_t) p.p_vaddr;
        uintptr_t hi = lo + (uintptr_t) p.p_memsz;
        if (r->lo == 0 || lo < r->lo) r->lo = lo;
        if (hi > r->hi) r->hi = hi;
        r->segs++;
    }
    return 1;
}

static bool cam_rt_addr_ok(uintptr_t addr, size_t len) {
    if (addr == 0 || len == 0) return false;
    CamRtRanges r;
    memset(&r, 0, sizeof(r));
    dl_iterate_phdr(cam_rt_range_cb, &r);
    if (r.segs <= 0) return false;
    return addr >= r.lo && addr + len >= addr && addr + len <= r.hi;
}

static uint64_t cam_dec_adrp(uint32_t ins, uintptr_t pc) {
    if ((ins & 0x9f000000u) != 0x90000000u) return 0;
    int64_t immlo = (int64_t) ((ins >> 29) & 3u);
    int64_t immhi = (int64_t) ((ins >> 5) & 0x7ffffu);
    int64_t imm = (immhi << 2) | immlo;
    if (imm & (1LL << 20)) imm -= (1LL << 21);
    return (uint64_t) ((pc & ~(uintptr_t) 0xfff) + ((uint64_t) imm << 12));
}

static bool cam_dec_ldr64(uint32_t ins, uint32_t *rt, uint32_t *rn, uint32_t *imm) {
    if ((ins & 0xffc00000u) != 0xf9400000u) return false;
    *imm = ((ins >> 10) & 0xfffu) * 8u;
    *rn = (ins >> 5) & 31u;
    *rt = ins & 31u;
    return true;
}

static uint64_t cam_dec_bl(uint32_t ins, uintptr_t pc) {
    if ((ins & 0xfc000000u) != 0x94000000u) return 0;
    int64_t imm = (int64_t) (ins & 0x03ffffffu);
    if (imm & 0x02000000) imm -= 0x04000000LL;
    return (uint64_t) (pc + (uint64_t) (imm << 2));
}

static const char *cam_known_name(uintptr_t v) {
    if (v == 0) return "";
    if (v == g_cam_connect_export) return "Camera::connect";
    if (v == g_cam_bconnect_export) return "CameraBase::connect";
    if (v == (uintptr_t) cam_connect_gate) return "OURS-connect";
    if (v == (uintptr_t) cam_bconnect_gate) return "OURS-bconnect";
    if (v == (uintptr_t) cam_as_gate) return "OURS-as";
    if (v == (uintptr_t) cam_tr_gate0) return "OURS-tr0(GCI)";
    if (v == (uintptr_t) cam_tr_gate1) return "OURS-tr1(compat)";
    if (v == (uintptr_t) cam_tr_gate2) return "OURS-tr2(num)";
    for (int i = 0; i < 3; i++) {
        if (g_cam_trace_old[i] != 0 && v == g_cam_trace_old[i]) return kCamTraceTags[i];
    }
    return "";
}

static void cam_dump_words_at(uintptr_t fn, uintptr_t off, const char *tag, int nw) {
    uintptr_t a = fn + off;
    if (nw <= 0 || !cam_rt_addr_ok(a, (size_t) nw * 4)) return;
    // 20261218x: 支持多行输出（每行 36 words，off 为实际字节偏移），便于 dump 完整 helper。
    const int per = 36;
    char buf[480];
    for (int base = 0; base < nw; base += per) {
        int cnt = nw - base;
        if (cnt > per) cnt = per;
        int p = snprintf(buf, sizeof(buf), "[CAM1] wd %s off=0x%lx", tag,
                         (unsigned long) (off + (uintptr_t) base * 4));
        for (int k = 0; k < cnt; k++) {
            uint32_t w = 0;
            memcpy(&w, (const void *) (a + (size_t) (base + k) * 4), 4);
            int add = snprintf(buf + p, sizeof(buf) - (size_t) p, " %08x", w);
            if (add <= 0 || p + add >= (int) sizeof(buf) - 1) break;
            p += add;
        }
        cam_note_any(buf);
    }
}

static void cam_probe_callsite(uintptr_t fn, uintptr_t off, const char *tag) {
    uintptr_t pc = fn + off;
    if (!cam_rt_addr_ok(pc, 4)) return;
    uint32_t ins = 0;
    memcpy(&ins, (const void *) pc, 4);
    uint64_t t64 = cam_dec_bl(ins, pc);
    if (t64 == 0) {
        char b[200];
        snprintf(b, sizeof(b), "[CAM1] call %s off=0x%lx ins=%08x notbl", tag,
                 (unsigned long) off, ins);
        cam_note_any(b);
        return;
    }
    uintptr_t t = (uintptr_t) t64;
    uintptr_t slot = 0;
    uintptr_t val = 0;
    bool isPlt = false;
    if (cam_rt_addr_ok(t, 16)) {
        uint32_t i0 = 0, i1 = 0, i2 = 0;
        memcpy(&i0, (const void *) t, 4);
        memcpy(&i1, (const void *) (t + 4), 4);
        memcpy(&i2, (const void *) (t + 8), 4);
        uint64_t page = cam_dec_adrp(i0, t);
        uint32_t rd = i0 & 31u;
        if (page != 0 && rd >= 16u) {
            uint32_t rt = 0, rn = 0, imm = 0;
            if (cam_dec_ldr64(i1, &rt, &rn, &imm) && rn == rd) {
                slot = (uintptr_t) page + (uintptr_t) imm;
                isPlt = true;
            } else if (cam_dec_ldr64(i2, &rt, &rn, &imm) && rn == rd) {
                slot = (uintptr_t) page + (uintptr_t) imm;
                isPlt = true;
            }
        }
    }
    if (isPlt && slot != 0 && cam_rt_addr_ok(slot, 8)) {
        memcpy(&val, (const void *) slot, 8);
        char b[420];
        snprintf(b, sizeof(b),
                 "[CAM1] call %s off=0x%lx -> 0x%lx PLT slot=0x%lx val=0x%lx %s",
                 tag, (unsigned long) off, (unsigned long) t, (unsigned long) slot,
                 (unsigned long) val, cam_known_name((uintptr_t) val));
        cam_note_any(b);
    } else {
        char b[260];
        snprintf(b, sizeof(b), "[CAM1] call %s off=0x%lx -> 0x%lx direct", tag,
                 (unsigned long) off, (unsigned long) t);
        cam_note_any(b);
    }
}

// 20261218y: h_ret1（fn+0x11f124）反汇编为：
//   cls=GetObjectClass(thiz); fid=GetFieldID(cls, <rodata str1>, <rodata str2>);
//   return GetBooleanField(thiz, fid) != 0;
// 说明它读的是 Camera Java 对象上的某个 boolean 字段。这里解出 str1/str2 的运行时地址
// 并把字符串打出来；同时把 helper 入口改成 `mov w0,#1; ret` 强制放行，观察放行后
// 是否走到 Camera::connect（以及后续是否还有别的早退）。
static bool cam_dec_add_imm(uint32_t ins, uint32_t *rd, uint32_t *rn, uint32_t *imm) {
    if ((ins & 0xff800000u) != 0x91000000u) return false;
    uint32_t imm12 = (ins >> 10) & 0xfffu;
    uint32_t sh = (ins >> 22) & 1u;
    *imm = sh ? (imm12 << 12) : imm12;
    *rn = (ins >> 5) & 31u;
    *rd = ins & 31u;
    return true;
}

static uintptr_t cam_read_cstr(uintptr_t a, char *out, int cap) {
    int p = 0;
    if (out == nullptr || cap <= 0) return 0;
    out[0] = 0;
    if (!cam_rt_addr_ok(a, 1)) return 0;
    for (int i = 0; i < cap - 1 && i < 96; i++) {
        unsigned char c = 0;
        memcpy(&c, (const void *) (a + (uintptr_t) i), 1);
        if (c == 0) break;
        if (c < 0x20 || c > 0x7e) c = '.';
        out[p++] = (char) c;
    }
    out[p] = 0;
    return (uintptr_t) p;
}

static bool cam_hret1_decode_field(uintptr_t fn, char *name, int nameCap, char *sig, int sigCap) {
    uintptr_t h = fn + 0x11f124;
    if (name == nullptr || sig == nullptr) return false;
    name[0] = 0;
    sig[0] = 0;
    if (!cam_rt_addr_ok(h, 0x48)) return false;
    uint32_t i2 = 0, i2a = 0, i3 = 0, i3a = 0;
    memcpy(&i2, (const void *) (h + 0x30), 4);
    memcpy(&i2a, (const void *) (h + 0x34), 4);
    memcpy(&i3, (const void *) (h + 0x38), 4);
    memcpy(&i3a, (const void *) (h + 0x3c), 4);
    uint64_t p2 = cam_dec_adrp(i2, h + 0x30);
    uint64_t p3 = cam_dec_adrp(i3, h + 0x38);
    uint32_t rd = 0, rn = 0, imm = 0;
    uintptr_t naddr = 0, saddr = 0;
    if (p2 != 0 && cam_dec_add_imm(i2a, &rd, &rn, &imm)) naddr = (uintptr_t) p2 + (uintptr_t) imm;
    if (p3 != 0 && cam_dec_add_imm(i3a, &rd, &rn, &imm)) saddr = (uintptr_t) p3 + (uintptr_t) imm;
    cam_read_cstr(naddr, name, nameCap);
    cam_read_cstr(saddr, sig, sigCap);
    char b[360];
    snprintf(b, sizeof(b),
             "[CAM1] h_ret1 field ins=%08x %08x %08x %08x nameAddr=0x%lx name=\"%s\" sigAddr=0x%lx sig=\"%s\"",
             i2, i2a, i3, i3a, (unsigned long) naddr, name, (unsigned long) saddr, sig);
    cam_note_any(b);
    return name[0] != 0;
}

static void cam_force_hret1(uintptr_t fn) {
    uintptr_t h = fn + 0x11f124;
    if (!cam_rt_addr_ok(h, 8)) {
        cam_note_any("[CAM1] h_ret1 force skip: bad addr");
        return;
    }
    uint32_t old0 = 0, old1 = 0;
    memcpy(&old0, (const void *) h, 4);
    memcpy(&old1, (const void *) (h + 4), 4);
    long pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) pgsz = 4096;
    uintptr_t pg = h & ~((uintptr_t) pgsz - 1);
    size_t plen = (size_t) pgsz;
    if ((h & ((uintptr_t) pgsz - 1)) + 8 > (uintptr_t) pgsz) plen = (size_t) pgsz * 2;
    if (mprotect((void *) pg, plen, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        char eb[200];
        snprintf(eb, sizeof(eb), "[CAM1] h_ret1 force mprotect FAIL errno=%d addr=0x%lx",
                 errno, (unsigned long) h);
        cam_note_any(eb);
        return;
    }
    // mov w0, #1 ; ret
    uint32_t n0 = 0x52800020u, n1 = 0xd65f03c0u;
    memcpy((void *) h, &n0, 4);
    memcpy((void *) (h + 4), &n1, 4);
    __builtin___clear_cache((char *) h, (char *) (h + 8));
    __sync_synchronize();
    mprotect((void *) pg, plen, PROT_READ | PROT_EXEC);
    char b[240];
    snprintf(b, sizeof(b), "[CAM1] h_ret1 FORCE ret=1 addr=0x%lx old=%08x %08x new=%08x %08x",
             (unsigned long) h, old0, old1, n0, n1);
    cam_note_any(b);
}

// 通过 JNI 正常把 h_ret1 检查的 boolean 字段（vivo: mHasPermission）置 true（优先），字段拿不到再退回代码补丁。
// 20261218z: 改为每次 setup17 调用（字段是每 Camera 实例一份，新建对象默认 false）。
static void cam_hret1_java_fix(JNIEnv *env, jobject thiz) {
    static bool s_ready = false;
    static bool s_broken = false;
    static char s_name[112];
    static char s_sig[64];
    static int s_cnt = 0;
    if (env == nullptr || thiz == nullptr) return;
    uintptr_t fn = (uintptr_t) orig_camera_native_setup17;
    if (!s_ready && !s_broken) {
        if (!cam_hret1_decode_field(fn, s_name, sizeof(s_name), s_sig, sizeof(s_sig))) {
            s_broken = true;
            cam_note_any("[CAM1] h_ret1 field empty -> code patch fallback");
            cam_force_hret1(fn);
        } else {
            s_ready = true;
        }
    }
    if (!s_ready) return;
    jclass cls = env->GetObjectClass(thiz);
    if (cls == nullptr) {
        env->ExceptionClear();
        cam_note_any("[CAM1] h_ret1 GetObjectClass FAIL");
        return;
    }
    jfieldID fid = env->GetFieldID(cls, s_name, s_sig);
    if (env->ExceptionCheck()) {
        jthrowable ex = env->ExceptionOccurred();
        env->ExceptionClear();
        if (ex != nullptr) env->DeleteLocalRef(ex);
    }
    if (fid == nullptr) {
        env->DeleteLocalRef(cls);
        if (!s_broken) {
            s_broken = true;
            cam_note_any("[CAM1] h_ret1 field NOTFOUND -> code patch fallback");
            cam_force_hret1(fn);
        }
        return;
    }
    jboolean before = env->GetBooleanField(thiz, fid);
    if (before != JNI_TRUE) env->SetBooleanField(thiz, fid, JNI_TRUE);
    s_cnt++;
    if (s_cnt <= 4 || before != JNI_TRUE) {
        cam_note(env, "[CAM1] h_ret1 fix#%d name=%s before=%d set=1 obj=%p",
                 s_cnt, s_name, (int) before, (void *) thiz);
    }
    env->DeleteLocalRef(cls);
}

static void cam_probe_native_setup_calls(uintptr_t fn) {
    cam_dump_words_at(fn, 0x11f124, "h_ret1", 256);
    cam_dump_words_at(fn, 0x165c, "h_attr", 12);
    cam_dump_words_at(fn, 0x180af4, "p_c8", 8);
    cam_dump_words_at(fn, 0x180b24, "p_13c", 8);
    cam_dump_words_at(fn, 0x180b3c, "p_148", 8);
    cam_dump_words_at(fn, 0x17ed24, "p_114", 8);
    cam_dump_words_at(fn, 0x180b6c, "p_318", 8);
    static const uint32_t kOffs[] = {0x98, 0xc8, 0x10c, 0x114, 0x13c, 0x148, 0x1ec, 0x208,
                                     0x250, 0x2b4, 0x318, 0x3c8, 0x40c, 0x438, 0x464, 0x498,
                                     0x4c4, 0x578, 0x584, 0x5c0, 0x5e0, 0x604, 0x674};
    char tag[24];
    for (size_t i = 0; i < sizeof(kOffs) / sizeof(kOffs[0]); i++) {
        snprintf(tag, sizeof(tag), "c%lx", (unsigned long) kOffs[i]);
        cam_probe_callsite(fn, (uintptr_t) kOffs[i], tag);
    }
}


// ---------------------------------------------------------------- 20261218t: 值扫描 + 归因源探针
// build s 复测：libandroid_runtime GOT 里 Camera::connect 的 JUMP_SLOT 确实替换成功
// （old==导出地址），但 8 次 setup17 全程 0 次 gate 命中、0 条件 binder → 要么
// native_setup 根本没走到 connect，要么调用走的是 packed reloc 生成的 GLOB_DAT 槽
// （DT_RELA=0/RELASZ=0，重定位打包在 DT_ANDROID_RELA 里，本版未解析）。
// 本版用两条只写数据的路验证：
//  1) 直接按值扫描 libandroid_runtime 的可读非执行段，把所有等于 Camera::connect 导出
//     地址的 8 字节槽都换成 gate（覆盖 GLOB_DAT/任意指针表），并顺带 hook
//     AttributionSourceState::readFromParcel 的槽（记录是否被调、返回什么）；
//  2) 首次 setup17 时用 dlsym 独立解析的 readFromParcel 地址直接解析一遍 attr Parcel
//     （自建零初始化对象），看 Java 写出的 108 字节 AttributionSourceState 能否被 native
//     正常反序列化——若失败，-1 的来源就是归因源解析早退。
extern "C" uintptr_t g_as_read_orig = 0;
extern "C" void cam_as_gate();

static int g_as_entries = 0;

extern "C" void cam_as_pre(uint64_t *f) {
    int n = __sync_add_and_fetch(&g_as_entries, 1);
    if (n <= 24) {
        char buf[360];
        snprintf(buf, sizeof(buf),
                 "[CAM1] as enter#%d this=0x%lx parcel=0x%lx tid=%d in17=%d",
                 n, (unsigned long) f[0], (unsigned long) f[1],
                 (int) syscall(__NR_gettid), g_in_setup17);
        cam_note_any(buf);
    }
}

extern "C" void cam_as_post(uint64_t *f) {
    int n = g_as_entries;
    if (n <= 24) {
        char buf[220];
        snprintf(buf, sizeof(buf), "[CAM1] as leave#%d ret=%d", n, (int) f[0]);
        cam_note_any(buf);
    }
}

__asm__(
        ".text\n"
        ".global cam_as_gate\n"
        ".type cam_as_gate, %function\n"
        "cam_as_gate:\n"
        "  bti jc\n"
        "  stp x29, x30, [sp, #-48]!\n"
        "  mov x29, sp\n"
        "  stp x0, x1, [sp, #16]\n"
        "  add x0, sp, #16\n"
        "  bl cam_as_pre\n"
        "  ldp x0, x1, [sp, #16]\n"
        "  adrp x16, g_as_read_orig\n"
        "  ldr x16, [x16, :lo12:g_as_read_orig]\n"
        "  cbz x16, 1f\n"
        "  blr x16\n"
        "  str w0, [sp, #32]\n"
        "  add x0, sp, #32\n"
        "  bl cam_as_post\n"
        "  ldr w0, [sp, #32]\n"
        "  b 2f\n"
        "1:\n"
        "  mov w0, #-1\n"
        "2:\n"
        "  ldp x29, x30, [sp], #48\n"
        "  ret\n"
        ".size cam_as_gate, .-cam_as_gate\n");

struct CamScanCtx {
    uintptr_t expect;
    uintptr_t gate;
    int hits;
    int patched;
};

static void cam_scan_patch_segments(const struct dl_phdr_info *info, CamScanCtx *sc,
                                    const char *tag) {
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    long pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) pgsz = 4096;
    for (int i = 0; i < info->dlpi_phnum && sc->patched < 12; i++) {
        const ElfW(Phdr) &p = info->dlpi_phdr[i];
        if (p.p_type != PT_LOAD) continue;
        if ((p.p_flags & PF_R) == 0 || (p.p_flags & PF_X) != 0) continue;
        if (p.p_memsz == 0 || p.p_memsz > (64u << 20)) continue;
        uintptr_t lo = bias + (uintptr_t) p.p_vaddr;
        uintptr_t hi = lo + (uintptr_t) p.p_memsz;
        uintptr_t a = (lo + 7) & ~(uintptr_t) 7;
        for (; a + 8 <= hi && sc->patched < 12; a += 8) {
            uintptr_t v = 0;
            memcpy(&v, (const void *) a, sizeof(v));
            if (v != sc->expect) continue;
            sc->hits++;
            uintptr_t pg = a & ~((uintptr_t) pgsz - 1);
            size_t len = (size_t) ((((a + 8) - pg) + (uintptr_t) pgsz - 1) & ~((uintptr_t) pgsz - 1));
            int pr = mprotect((void *) pg, len, PROT_READ | PROT_WRITE);
            if (pr != 0) {
                char eb[240];
                snprintf(eb, sizeof(eb),
                         "[CAM1] got scan mprotect FAIL tag=%s errno=%d slot=0x%lx",
                         tag, errno, (unsigned long) a);
                cam_note_any(eb);
                continue;
            }
            memcpy((void *) a, &sc->gate, sizeof(sc->gate));
            __sync_synchronize();
            sc->patched++;
            char hb[240];
            snprintf(hb, sizeof(hb), "[CAM1] got scan patch tag=%s slot=0x%lx off=0x%lx",
                     tag, (unsigned long) a, (unsigned long) (a - bias));
            cam_note_any(hb);
        }
    }
}

struct CamGotCtx {
    uintptr_t orig_fn;
    uintptr_t expect;
    uintptr_t expect_b;
    int found_module;
    int cam_relocs;
    int logged;
    int patched;
    int patched_b;
};

static bool cam_module_owns(const struct dl_phdr_info *info, uintptr_t addr) {
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) &p = info->dlpi_phdr[i];
        if (p.p_type != PT_LOAD) continue;
        uintptr_t lo = bias + (uintptr_t) p.p_vaddr;
        if (addr >= lo && addr < lo + (uintptr_t) p.p_memsz) return true;
    }
    return false;
}

static void cam_got_one_rela(const ElfW(Rela) *r, const ElfW(Sym) *symtab, const char *strtab,
                             uintptr_t bias, CamGotCtx *ctx, const char *want) {
    uint32_t type = (uint32_t) ELF64_R_TYPE(r->r_info);
    uint32_t symi = (uint32_t) ELF64_R_SYM(r->r_info);
    if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_ABS64)
        return;
    if (symi >= (1u << 20)) return;
    const ElfW(Sym) &s = symtab[symi];
    if (s.st_name == 0 || s.st_name > (1u << 20)) return;
    const char *nm = strtab + s.st_name;
    uintptr_t slot = bias + (uintptr_t) r->r_offset;
    uintptr_t cur = 0;
    memcpy(&cur, (const void *) slot, sizeof(cur));
    for (int ti = 0; ti < CAM_TRACE_MAX; ti++) {
        if (kCamTraceSyms[ti] == nullptr || strcmp(nm, kCamTraceSyms[ti]) != 0) continue;
        uintptr_t *oslot = cam_trace_orig_slot(ti);
        if (oslot == nullptr || *oslot != 0) return;
        uintptr_t gate = cam_trace_gate_for(ti);
        if (cur != 0 && gate != 0) {
            *oslot = cur;
            g_cam_trace_old[ti] = cur;
            if (cam_patch_ptr_slot(slot, gate) == 0) {
                char tb[440];
                snprintf(tb, sizeof(tb),
                         "[CAM1] tr hook OK id=%d tag=%s slot=0x%lx old=0x%lx gate=0x%lx",
                         ti, kCamTraceTags[ti], (unsigned long) slot, (unsigned long) cur,
                         (unsigned long) gate);
                cam_note_any(tb);
            } else {
                *oslot = 0;
                char tb[300];
                snprintf(tb, sizeof(tb),
                         "[CAM1] tr hook mprotect FAIL id=%d tag=%s slot=0x%lx errno=%d",
                         ti, kCamTraceTags[ti], (unsigned long) slot, errno);
                cam_note_any(tb);
            }
        } else {
            char tb[300];
            snprintf(tb, sizeof(tb),
                     "[CAM1] tr hook SKIP id=%d tag=%s slot=0x%lx type=%u cur=0x%lx",
                     ti, kCamTraceTags[ti], (unsigned long) slot, type, (unsigned long) cur);
            cam_note_any(tb);
        }
        return;
    }
    // 20261218u: readFromParcel 在 libandroid_runtime 的 JMPREL 里明明有解析好的槽
    // （trace 29620: slot=0x708a9d4be8 cur=0x70a0098a50），但按 ELF dynsym 反查符号失败
    // （asSym=0x0）。这里直接认重定位符号名，把槽里已解析的 cur 当函数地址，记下并
    // 把该槽换成 cam_as_gate，不再依赖符号表扫描。
    bool isAsRead = strstr(nm, "AttributionSourceState") != nullptr
                    && strstr(nm, "readFromParcel") != nullptr;
    if (isAsRead) {
        char ab[460];
        snprintf(ab, sizeof(ab),
                 "[CAM1] as reloc type=%u slot=0x%lx cur=0x%lx sym=%.120s",
                 type, (unsigned long) slot, (unsigned long) cur, nm);
        cam_note_any(ab);
        if (cur != 0) {
            if (g_cam_as_read_addr == 0) g_cam_as_read_addr = cur;
            if (cur == g_cam_as_read_addr && g_as_read_orig == 0) {
                g_as_read_orig = cur;
                if (cam_patch_ptr_slot(slot, (uintptr_t) cam_as_gate) == 0) {
                    char pb[380];
                    snprintf(pb, sizeof(pb),
                             "[CAM1] as hook OK slot=0x%lx old=0x%lx gate=0x%lx",
                             (unsigned long) slot, (unsigned long) cur,
                             (unsigned long) (uintptr_t) cam_as_gate);
                    cam_note_any(pb);
                } else {
                    char eb[260];
                    snprintf(eb, sizeof(eb), "[CAM1] as hook mprotect FAIL errno=%d slot=0x%lx",
                             errno, (unsigned long) slot);
                    cam_note_any(eb);
                }
            }
        }
        return;
    }
    bool isWant = strcmp(nm, want) == 0;
    bool isWantB = strstr(nm, "CameraBase") != nullptr
                   && strcmp(nm,
                             "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE7connectEiiRKNS_7content3res23CameraCompatibilityInfoEbRKNS5_22AttributionSourceStateEi")
                      == 0;
    if (isWant) {
        if (ctx->patched) return;
        ctx->cam_relocs++;
        if (ctx->expect != 0 && cur == ctx->expect) {
            g_cam_connect_orig = cur;
            if (cam_patch_ptr_slot(slot, (uintptr_t) cam_connect_gate) == 0) {
                ctx->patched = 1;
                char b[460];
                snprintf(b, sizeof(b),
                         "[CAM1] got hook OK slot=0x%lx old=0x%lx gate=0x%lx sym=%.110s",
                         (unsigned long) slot, (unsigned long) cur,
                         (unsigned long) (uintptr_t) cam_connect_gate, nm);
                cam_note_any(b);
            } else {
                char eb[300];
                snprintf(eb, sizeof(eb), "[CAM1] got hook mprotect FAIL errno=%d slot=0x%lx",
                         errno, (unsigned long) slot);
                cam_note_any(eb);
            }
        } else if (ctx->logged < 10) {
            ctx->logged++;
            char b[460];
            snprintf(b, sizeof(b),
                     "[CAM1] got reloc want type=%u slot=0x%lx cur=0x%lx matchExpect=%d sym=%.110s",
                     type, (unsigned long) slot, (unsigned long) cur,
                     (ctx->expect != 0 && cur == ctx->expect) ? 1 : 0, nm);
            cam_note_any(b);
        }
        return;
    }
    if (isWantB) {
        if (ctx->patched_b) return;
        ctx->cam_relocs++;
        if (ctx->expect_b != 0 && cur == ctx->expect_b) {
            g_cam_bconnect_orig = cur;
            if (cam_patch_ptr_slot(slot, (uintptr_t) cam_bconnect_gate) == 0) {
                ctx->patched_b = 1;
                char b[460];
                snprintf(b, sizeof(b),
                         "[CAM1] got bhook OK slot=0x%lx old=0x%lx gate=0x%lx sym=%.110s",
                         (unsigned long) slot, (unsigned long) cur,
                         (unsigned long) (uintptr_t) cam_bconnect_gate, nm);
                cam_note_any(b);
            } else {
                char eb[300];
                snprintf(eb, sizeof(eb), "[CAM1] got bhook mprotect FAIL errno=%d slot=0x%lx",
                         errno, (unsigned long) slot);
                cam_note_any(eb);
            }
        } else {
            char b[460];
            snprintf(b, sizeof(b),
                     "[CAM1] got reloc bconnect type=%u slot=0x%lx cur=0x%lx expect=0x%lx sym=%.110s",
                     type, (unsigned long) slot, (unsigned long) cur,
                     (unsigned long) ctx->expect_b, nm);
            cam_note_any(b);
        }
        return;
    }
    // 20261218t: 顺带列出模块里所有 Camera / Attribution 相关重定位（不只看 connect），
    // 20261218u: 上限 40→100，且 Camera*connect* / getCameraInfo 不受限，便于看
    // CameraBase::connect、getCameraInfo 等是否也有独立槽。
    bool isCamInteresting = strstr(nm, "Camera") != nullptr && strstr(nm, "connect") != nullptr;
    bool isAttrib = strstr(nm, "Attribution") != nullptr;
    bool isCam = strstr(nm, "Camera") != nullptr;
    bool forceLog = isCamInteresting || strstr(nm, "getCameraInfo") != nullptr;
    if ((isCam || isAttrib) && (forceLog || ctx->logged < 100)) {
        ctx->logged++;
        char ob[420];
        snprintf(ob, sizeof(ob),
                 "[CAM1] got other type=%u slot=0x%lx cur=0x%lx sym=%.130s",
                 type, (unsigned long) slot, (unsigned long) cur, nm);
        cam_note_any(ob);
    }
}

static int cam_got_hook_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void) sz;
    CamGotCtx *ctx = (CamGotCtx *) arg;
    if (!cam_module_owns(info, ctx->orig_fn)) return 0;
    ctx->found_module = 1;
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    const char *mname = (info->dlpi_name != nullptr && info->dlpi_name[0] != 0)
                        ? info->dlpi_name : "(exe)";
    char mb[300];
    snprintf(mb, sizeof(mb), "[CAM1] got module=%.100s bias=0x%lx fnOff=0x%lx expect=0x%lx",
             mname, (unsigned long) bias, (unsigned long) (ctx->orig_fn - bias),
             (unsigned long) ctx->expect);
    cam_note_any(mb);
    ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (ElfW(Dyn) *) (bias + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (dyn == nullptr) {
        cam_note_any("[CAM1] got no PT_DYNAMIC");
        return 1;
    }
    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    const ElfW(Rela) *jmprel = nullptr;
    size_t pltrelsz = 0;
    long pltrel = 0;
    const ElfW(Rela) *rela = nullptr;
    size_t relasz = 0;
    const void *andrela = nullptr;
    size_t andrelasz = 0;
    for (ElfW(Dyn) *e = dyn; e->d_tag != DT_NULL; e++) {
        if (e->d_tag == DT_SYMTAB) symtab = (const ElfW(Sym) *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_STRTAB) strtab = (const char *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_JMPREL) jmprel = (const ElfW(Rela) *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_PLTRELSZ) pltrelsz = (size_t) e->d_un.d_val;
        else if (e->d_tag == DT_PLTREL) pltrel = (long) e->d_un.d_val;
        else if (e->d_tag == DT_RELA) rela = (const ElfW(Rela) *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_RELASZ) relasz = (size_t) e->d_un.d_val;
        else if (e->d_tag == 0x60000011) andrela = (const void *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == 0x60000012) andrelasz = (size_t) e->d_un.d_val;
    }
    if (symtab == nullptr || strtab == nullptr) {
        cam_note_any("[CAM1] got symtab/strtab missing");
        return 1;
    }
    char pb[300];
    snprintf(pb, sizeof(pb),
             "[CAM1] got relocs jmprel=%d pltrelsz=%lu pltrel=%ld rela=%d relasz=%lu "
             "androidRela=%d androidRelaSz=%lu asSym=0x%lx",
             jmprel != nullptr ? 1 : 0, (unsigned long) pltrelsz, pltrel,
             rela != nullptr ? 1 : 0, (unsigned long) relasz,
             andrela != nullptr ? 1 : 0, (unsigned long) andrelasz,
             (unsigned long) g_cam_as_read_addr);
    cam_note_any(pb);
    const char *want =
        "_ZN7android6Camera7connectEiiRKNS_7content3res23CameraCompatibilityInfoEbRKNS1_22AttributionSourceStateEi";
    if (jmprel != nullptr && (pltrel == DT_RELA || pltrel == 0)) {
        size_t cnt = pltrelsz / sizeof(ElfW(Rela));
        for (size_t i = 0; i < cnt; i++) {
            cam_got_one_rela(&jmprel[i], symtab, strtab, bias, ctx, want);
        }
    }
    if (rela != nullptr && relasz > 0) {
        size_t cnt = relasz / sizeof(ElfW(Rela));
        for (size_t i = 0; i < cnt; i++) {
            cam_got_one_rela(&rela[i], symtab, strtab, bias, ctx, want);
        }
    }
    // 20261218t: 按值扫描把所有等于 Camera::connect / readFromParcel 地址的槽都换成 gate，
    // 覆盖 packed reloc（GLOB_DAT）或其它非 JUMP_SLOT 槽。
    if (ctx->expect != 0) {
        CamScanCtx sc;
        memset(&sc, 0, sizeof(sc));
        sc.expect = ctx->expect;
        sc.gate = (uintptr_t) cam_connect_gate;
        cam_scan_patch_segments(info, &sc, "connect");
        if (sc.patched > 0 && g_cam_connect_orig == 0) g_cam_connect_orig = ctx->expect;
        ctx->patched += sc.patched;
        char sb[260];
        snprintf(sb, sizeof(sb), "[CAM1] got scan tag=connect hits=%d patched=%d", sc.hits,
                 sc.patched);
        cam_note_any(sb);
    }
    if (ctx->expect_b != 0) {
        CamScanCtx scb;
        memset(&scb, 0, sizeof(scb));
        scb.expect = ctx->expect_b;
        scb.gate = (uintptr_t) cam_bconnect_gate;
        cam_scan_patch_segments(info, &scb, "bconnect");
        if (scb.patched > 0 && g_cam_bconnect_orig == 0) g_cam_bconnect_orig = ctx->expect_b;
        ctx->patched_b += scb.patched;
        char sbb[260];
        snprintf(sbb, sizeof(sbb), "[CAM1] got scan tag=bconnect hits=%d patched=%d", scb.hits,
                 scb.patched);
        cam_note_any(sbb);
    }
    if (g_cam_as_read_addr != 0) {
        g_as_read_orig = g_cam_as_read_addr;
        CamScanCtx sc2;
        memset(&sc2, 0, sizeof(sc2));
        sc2.expect = g_cam_as_read_addr;
        sc2.gate = (uintptr_t) cam_as_gate;
        cam_scan_patch_segments(info, &sc2, "asread");
        char sb2[260];
        snprintf(sb2, sizeof(sb2), "[CAM1] got scan tag=asread hits=%d patched=%d", sc2.hits,
                 sc2.patched);
        cam_note_any(sb2);
    }
    return 1;
}

static void cam_install_connect_got_probe() {
    if (orig_camera_native_setup17 == nullptr) {
        cam_note_any("[CAM1] got skip: native_setup orig null");
        return;
    }
    if (g_cam_connect_export == 0) {
        cam_note_any("[CAM1] got skip: Camera::connect export addr 0");
        return;
    }
    CamGotCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.orig_fn = (uintptr_t) orig_camera_native_setup17;
    ctx.expect = g_cam_connect_export;
    ctx.expect_b = g_cam_bconnect_export;
    dl_iterate_phdr(cam_got_hook_cb, &ctx);
    char b[260];
    snprintf(b, sizeof(b),
             "[CAM1] got done foundMod=%d camRelocs=%d patched=%d patchedB=%d logged=%d "
             "expectB=0x%lx asAddr=0x%lx",
             ctx.found_module, ctx.cam_relocs, ctx.patched, ctx.patched_b, ctx.logged,
             (unsigned long) ctx.expect_b, (unsigned long) g_cam_as_read_addr);
    cam_note_any(b);
}

struct CamAsFindCtx {
    int found;
    int logged;
    uintptr_t addr;
    char name[160];
    char mod[80];
};

static int cam_find_as_read_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void) sz;
    CamAsFindCtx *c = (CamAsFindCtx *) arg;
    const char *mname = info->dlpi_name;
    if (mname == nullptr || mname[0] == 0) return 0;
    if (strstr(mname, "libbinder") == nullptr && strstr(mname, "libandroid_runtime") == nullptr)
        return 0;
    uintptr_t bias = (uintptr_t) info->dlpi_addr;
    ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (ElfW(Dyn) *) (bias + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (dyn == nullptr) return 0;
    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    const uint32_t *sysv = nullptr;
    const uint32_t *gnu = nullptr;
    for (ElfW(Dyn) *e = dyn; e->d_tag != DT_NULL; e++) {
        if (e->d_tag == DT_SYMTAB) symtab = (const ElfW(Sym) *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_STRTAB) strtab = (const char *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_HASH) sysv = (const uint32_t *) (bias + e->d_un.d_ptr);
        else if (e->d_tag == DT_GNU_HASH) gnu = (const uint32_t *) (bias + e->d_un.d_ptr);
    }
    if (symtab == nullptr || strtab == nullptr) return 0;
    size_t cnt = 0;
    if (sysv != nullptr) {
        cnt = sysv[1];
    } else if (gnu != nullptr) {
        uint32_t nbuckets = gnu[0];
        uint32_t symoffset = gnu[1];
        uint32_t bloom_sz = gnu[2];
        const uint32_t *buckets = gnu + 4 + bloom_sz * (sizeof(ElfW(Addr)) / 4);
        const uint32_t *chains = buckets + nbuckets;
        uint32_t maxidx = 0;
        for (uint32_t i = 0; i < nbuckets; i++) {
            if (buckets[i] > maxidx) maxidx = buckets[i];
        }
        if (maxidx < symoffset) {
            cnt = symoffset;
        } else {
            uint32_t idx = maxidx;
            while (!(chains[idx - symoffset] & 1u) && idx < 200000) idx++;
            cnt = (size_t) idx + 1;
        }
    }
    if (cnt == 0 || cnt > 200000) return 0;
    {
        char dbb[220];
        snprintf(dbb, sizeof(dbb), "[CAM1] as scan mod=%.70s syms=%lu", mname,
                 (unsigned long) cnt);
        cam_note_any(dbb);
    }
    for (size_t i = 0; i < cnt; i++) {
        const ElfW(Sym) &s = symtab[i];
        if (s.st_value == 0 || s.st_name == 0 || s.st_name > (1u << 20)) continue;
        const char *name = strtab + s.st_name;
        if (strnlen(name, 260) >= 240) continue;
        if (strstr(name, "AttributionSourceState") == nullptr) continue;
        if (strstr(name, "readFromParcel") == nullptr) continue;
        c->found++;
        uintptr_t a = bias + s.st_value;
        if (c->logged < 4) {
            c->logged++;
            char b[420];
            snprintf(b, sizeof(b), "[CAM1] as sym %s addr=0x%lx mod=%.70s",
                     name, (unsigned long) a, mname);
            cam_note_any(b);
        }
        if (c->addr == 0) {
            c->addr = a;
            snprintf(c->name, sizeof(c->name), "%.150s", name);
            snprintf(c->mod, sizeof(c->mod), "%.70s", mname);
        }
    }
    return 0;
}

static void cam_probe_attribution_once(JNIEnv *env, jobject parcel) {
    CamAsFindCtx c;
    memset(&c, 0, sizeof(c));
    dl_iterate_phdr(cam_find_as_read_cb, &c);
    // 20261218u: dynsym 扫描不可靠，优先用 libandroid_runtime JMPREL 槽里已解析的地址
    if (c.addr == 0 && g_cam_as_read_addr != 0) {
        c.addr = g_cam_as_read_addr;
        char fb[220];
        snprintf(fb, sizeof(fb), "[CAM1] as sym NOTFOUND use got=0x%lx",
                 (unsigned long) c.addr);
        cam_note_any(fb);
    } else if (g_cam_as_read_addr == 0 && c.addr != 0) {
        g_cam_as_read_addr = c.addr;
    }
    if (c.addr == 0) {
        cam_note_any("[CAM1] as readFromParcel NOTFOUND");
        return;
    }
    if (parcel == nullptr) {
        cam_note_any("[CAM1] as parcel=null");
        return;
    }
    jclass pc = env->GetObjectClass(parcel);
    if (pc == nullptr) {
        env->ExceptionClear();
        cam_note_any("[CAM1] as no parcel class");
        return;
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    jfieldID fid = env->GetFieldID(pc, "mNativePtr", "J");
    jmethodID mSetPos = env->GetMethodID(pc, "setDataPosition", "(I)V");
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (fid == nullptr) {
        cam_note_any("[CAM1] as mNativePtr field missing");
        env->DeleteLocalRef(pc);
        return;
    }
    jlong nptr = env->GetLongField(parcel, fid);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (nptr == 0) {
        cam_note_any("[CAM1] as mNativePtr=0");
        env->DeleteLocalRef(pc);
        return;
    }
    uint64_t buf[64];
    memset(buf, 0, sizeof(buf));
    int r = -9999;
    {
        typedef int (*CamAsReadFn)(void *, const void *);
        CamAsReadFn fn = (CamAsReadFn) c.addr;
        r = fn((void *) buf, (const void *) (uintptr_t) nptr);
    }
    if (mSetPos != nullptr) {
        env->CallVoidMethod(parcel, mSetPos, 0);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    char wb[260];
    int wp = 0;
    wb[0] = 0;
    for (int i = 0; i < 12 && wp < (int) sizeof(wb) - 20; i++) {
        wp += snprintf(wb + wp, sizeof(wb) - (size_t) wp, " %lx", (unsigned long) buf[i]);
    }
    char rb[520];
    snprintf(rb, sizeof(rb),
             "[CAM1] as readFromParcel ret=%d sym=%.80s mod=%.50s nptr=0x%lx words=%s",
             r, c.name, c.mod, (unsigned long) nptr, wb);
    cam_note_any(rb);
    env->DeleteLocalRef(pc);
}

#else
static void cam_probe_attribution_once(JNIEnv *env, jobject parcel) {
    (void) env;
    (void) parcel;
    cam_note_any("[CAM1] as skip: non-aarch64");
}
static void cam_install_connect_got_probe() {
    cam_note_any("[CAM1] got skip: non-aarch64");
}
// 20261218w 编译修复: armeabi-v7a 没有 callsite 探针实现，补桩避免链接失败。
static void cam_probe_native_setup_calls(uintptr_t fn) {
    (void) fn;
    cam_note_any("[CAM1] callsite skip: non-aarch64");
}
static void cam_hret1_java_fix(JNIEnv *env, jobject thiz) {
    (void) env;
    (void) thiz;
    cam_note_any("[CAM1] hret1-fix skip: non-aarch64");
}
#endif

void CameraHook::init(JNIEnv *env) {
    if (env == nullptr) {
        return;
    }
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    if (g_vm == nullptr) {
        env->GetJavaVM(&g_vm);
    }

    void *camlib = xdl_open("libcamera_client.so", XDL_DEFAULT);
    if (camlib != nullptr) {
        hook_cxx_symbol(camlib,
                        "_ZN7android6Camera7connectEiiibRKNS_22AttributionSourceStateEi",
                        "Camera::connect");
        hook_cxx_symbol(camlib,
                        "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE7connectEiiibRKNS_22AttributionSourceStateEi",
                        "CameraBase::connect");
        hook_cxx_symbol(camlib,
                        "_ZN7android6Camera13getCameraInfoEiiRKNS_22AttributionSourceStateEiPNS_8hardware10CameraInfoE",
                        "Camera::getCameraInfo");
        hook_cxx_symbol(camlib,
                        "_ZN7android10CameraBaseINS_6CameraENS_12CameraTraitsIS1_EEE13getCameraInfoEiiRKNS_22AttributionSourceStateEiPNS_8hardware10CameraInfoE",
                        "CameraBase::getCameraInfo");
        xdl_close(camlib);
    } else {
        cam_note_any("[CAM1] libcamera_client.so not found");
    }

    bool ok17 = JniHook::HookJniFun(
            env, "android/hardware/Camera", "native_setup",
            "(Ljava/lang/Object;ILandroid/content/res/CameraCompatibilityInfo;ZLandroid/os/Parcel;I)I",
            (void *) new_camera_native_setup17,
            (void **) &orig_camera_native_setup17, false);
    cam_note(env, "[CAM1] hook setup17 %s sig=(Object,int,CameraCompatibilityInfo,boolean,Parcel,int)I",
             ok17 ? "installed" : "FAILED");
    if (ok17) {
        init_cam_tx_spy();
        return;
    }
    bool okLegacy = JniHook::HookJniFun(
            env, "android/hardware/Camera", "native_setup",
            "(Ljava/lang/Object;IILjava/lang/String;)I",
            (void *) new_camera_native_setupLegacy,
            (void **) &orig_camera_native_setupLegacy, false);
    cam_note(env, "[CAM1] hook legacy %s sig=(Object,int,int,String)I",
             okLegacy ? "installed" : "FAILED");
    init_cam_tx_spy();
}
