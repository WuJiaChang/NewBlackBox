#include "CameraHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>

static jclass gReporterCls = nullptr;
static jmethodID gReporterNote = nullptr;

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

void CameraHook::init(JNIEnv *env) {
    if (env == nullptr) {
        return;
    }
    static bool done = false;
    if (done) {
        return;
    }
    done = true;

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
