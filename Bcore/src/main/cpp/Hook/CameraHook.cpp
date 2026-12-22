#include "CameraHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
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
        env->ExceptionClear();
        cam_note(env, "[CAM1] %s parcel size=%d pos=%d marshall-fail", tag, (int) size, (int) pos);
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
static void cam_scan_camera_symbols();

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
    if (!g_cam_sym_scanned) {
        g_cam_sym_scanned = true;
        cam_scan_camera_symbols();
    }
    g_in_setup17++;
    jint ret = orig_camera_native_setup17(env, thiz, camera_this, cameraId, compatInfo,
                                          forceSlowJpeg, attributionParcel, devicePolicy);
    g_in_setup17--;
    if (env->ExceptionCheck()) {
        cam_note(env, "[CAM1] setup17 id=%d orig-threw-exception", (int) cameraId);
        env->ExceptionDescribe();
        env->ExceptionClear();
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

// ---------------------------------------------------------------- 20261218p: libcamera_client 符号探针
// 20261218o 复测：Camera1 setup17 恒 ret=-1，但 setup17 窗口内零 binder 事务 → 失败在
// libcamera_client.so 本地（Camera::connect 之前/内部早退），且旧版按猜的 mangled 名
// xdl_sym 全部 NOTFOUND（vivo API 37 签名与 AOSP main 不同）。本版直接扫
// libcamera_client.so 的 .dynsym，枚举名字含 Camera 且含 connect / getCameraInfo 的导出
// 符号记 [CAM1] csym，并用 8 参通用 trampoline 挂钩，记录每次调用的参数/返回值
// [CAM1] cxx connect-call ... in17=.. -> 0x..，确认 Camera::connect 到底有没有被调、返回什么。
#if defined(__aarch64__)
typedef uintptr_t (*CamGeneric8)(uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                 uintptr_t, uintptr_t, uintptr_t, uintptr_t);
struct CamProbeSlot {
    char name[128];
    void *addr;
    CamGeneric8 orig;
    int kind;
};
static CamProbeSlot g_probe_slots[6];
static int g_probe_slot_cnt = 0;
static int g_probe_calls = 0;

static uintptr_t cam_probe_call(int slot, uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5,
                                uintptr_t a6, uintptr_t a7) {
    CamProbeSlot *s = &g_probe_slots[slot];
    int n = __sync_add_and_fetch(&g_probe_calls, 1);
    // 20261218q: 先记进入再调 orig —— 若 orig 内部崩溃，上一轮只有返回后的日志会全丢。
    if (n <= 120) {
        char buf[460];
        snprintf(buf, sizeof(buf),
                 "[CAM1] cxx hit#%d slot=%d sym=%.80s a0=0x%lx a1=0x%lx a2=0x%lx a3=0x%lx "
                 "a4=0x%lx a5=0x%lx a6=0x%lx a7=0x%lx in17=%d",
                 n, slot, s->name, (unsigned long) a0, (unsigned long) a1,
                 (unsigned long) a2, (unsigned long) a3, (unsigned long) a4,
                 (unsigned long) a5, (unsigned long) a6, (unsigned long) a7,
                 g_in_setup17);
        cam_note_any(buf);
    }
    uintptr_t ret = 0;
    if (s->orig != nullptr) {
        ret = s->orig(a0, a1, a2, a3, a4, a5, a6, a7);
    }
    if (n <= 120) {
        char buf[260];
        snprintf(buf, sizeof(buf), "[CAM1] cxx ret#%d slot=%d -> 0x%lx",
                 n, slot, (unsigned long) ret);
        cam_note_any(buf);
    }
    return ret;
}

static uintptr_t cam_probe_t0(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(0, a0, a1, a2, a3, a4, a5, a6, a7);
}
static uintptr_t cam_probe_t1(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(1, a0, a1, a2, a3, a4, a5, a6, a7);
}
static uintptr_t cam_probe_t2(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(2, a0, a1, a2, a3, a4, a5, a6, a7);
}
static uintptr_t cam_probe_t3(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(3, a0, a1, a2, a3, a4, a5, a6, a7);
}
static uintptr_t cam_probe_t4(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(4, a0, a1, a2, a3, a4, a5, a6, a7);
}
static uintptr_t cam_probe_t5(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                              uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7) {
    return cam_probe_call(5, a0, a1, a2, a3, a4, a5, a6, a7);
}
#endif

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
        // 20261218q: 只钩“体积够大 + 参数<=8”的符号。
        //  - build p 对 size=8 的 thunk（Camera::connect / CameraBase::connect 仅隔 8 字节）
        //    做 DobbyHook，16 字节补丁互相压坏邻函数，疑似就是本轮“点相机即闪退”元凶；
        //  - BpCameraService::connect 是 this+8=9 个参数（第 9 个 out 指针在栈上），
        //    8 参 trampoline 转发不了，orig 会拿到垃圾指针。
        // 这两类只记 stub 反汇编线索（B/BL 目标），不挂钩。
        bool skipBig9 = strstr(name, "BpCameraService7connect") != nullptr;
        bool tooSmall = s.st_size > 0 && s.st_size < 32;
        if (s.st_value != 0 && (tooSmall || skipBig9) && stub_logs < 8) {
            uint32_t op = i0 & 0xFC000000u;
            if (op == 0x14000000u || op == 0x94000000u) {   // B / BL
                int32_t imm = (int32_t) (i0 & 0x03FFFFFFu);
                if (imm & 0x02000000) imm |= (int32_t) 0xFC000000u;
                uintptr_t tgt = (uintptr_t) ((intptr_t) addr + (intptr_t) imm * 4);
                const char *tname = "?";
                for (size_t k = 0; k < cnt; k++) {
                    const ElfW(Sym) &t = symtab[k];
                    if (t.st_value == 0 || t.st_name == 0 || t.st_name > (1u << 20)) continue;
                    if (bias + t.st_value == tgt) {
                        tname = strtab + t.st_name;
                        break;
                    }
                }
                stub_logs++;
                char tb[420];
                snprintf(tb, sizeof(tb),
                         "[CAM1] cstub %s op=%s i1=%08x target=0x%lx sym=%.140s",
                         name, op == 0x94000000u ? "BL" : "B", i1,
                         (unsigned long) tgt, tname);
                cam_note_any(tb);
            } else {
                // 非 B/BL（例如 br xN 或 adrp+add 加载目标）：只记指令字
                stub_logs++;
                char tb[260];
                snprintf(tb, sizeof(tb), "[CAM1] cstub %s non-branch i0=%08x i1=%08x",
                         name, i0, i1);
                cam_note_any(tb);
            }
        }
        if (s.st_value != 0 && !tooSmall && !skipBig9 && g_probe_slot_cnt < 6) {
            int slot = g_probe_slot_cnt;
            CamProbeSlot *ps = &g_probe_slots[slot];
            snprintf(ps->name, sizeof(ps->name), "%s", name);
            ps->addr = addr;
            ps->kind = isConn ? 0 : 1;
            ps->orig = nullptr;
            void *tramp = (void *) cam_probe_t0;
            switch (slot) {
                case 0: tramp = (void *) cam_probe_t0; break;
                case 1: tramp = (void *) cam_probe_t1; break;
                case 2: tramp = (void *) cam_probe_t2; break;
                case 3: tramp = (void *) cam_probe_t3; break;
                case 4: tramp = (void *) cam_probe_t4; break;
                default: tramp = (void *) cam_probe_t5; break;
            }
            void *orig = nullptr;
            int r = DobbyHook(addr, tramp, &orig);
            ps->orig = (CamGeneric8) orig;
            g_probe_slot_cnt++;
            char hb[420];
            snprintf(hb, sizeof(hb), "[CAM1] cxx ghook slot=%d %s r=%d name=%.150s orig=%p",
                     slot, r == 0 ? "ok" : "FAIL", r, name, orig);
            cam_note_any(hb);
        } else if (s.st_value != 0) {
            char kb[320];
            snprintf(kb, sizeof(kb), "[CAM1] cxx skip %s size=%lu sym=%.140s",
                     tooSmall ? "small" : (skipBig9 ? "args9" : "slotfull"),
                     (unsigned long) s.st_size, name);
            cam_note_any(kb);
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
