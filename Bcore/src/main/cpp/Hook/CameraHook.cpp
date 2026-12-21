#include "CameraHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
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
    jint ret = orig_camera_native_setup17(env, thiz, camera_this, cameraId, compatInfo,
                                          forceSlowJpeg, attributionParcel, devicePolicy);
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
        return;
    }
    bool okLegacy = JniHook::HookJniFun(
            env, "android/hardware/Camera", "native_setup",
            "(Ljava/lang/Object;IILjava/lang/String;)I",
            (void *) new_camera_native_setupLegacy,
            (void **) &orig_camera_native_setupLegacy, false);
    cam_note(env, "[CAM1] hook legacy %s sig=(Object,int,int,String)I",
             okLegacy ? "installed" : "FAILED");
}
