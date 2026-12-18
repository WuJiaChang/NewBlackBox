#include "CameraHook.h"
#include "JniHook/JniHook.h"
#include "Log.h"

#include <stdarg.h>
#include <stdio.h>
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

HOOK_JNI(jint, camera_native_setup, JNIEnv *env, jobject thiz, jobject camera_this,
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
    jint ret = orig_camera_native_setup(env, thiz, camera_this, cameraId, halVersion, packageName);
    cam_note(env, "[CAM1] native_setup id=%d hal=%d pkg=%s uid=%d euid=%d pid=%d tid=%d -> ret=%d",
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
    bool ok = JniHook::HookJniFun(env, "android/hardware/Camera", "native_setup",
                                  "(Ljava/lang/Object;IILjava/lang/String;)I",
                                  (void *) new_camera_native_setup,
                                  (void **) &orig_camera_native_setup, false);
    cam_note(env, "[CAM1] native_setup hook %s sig=(Object,int,int,String)I",
             ok ? "installed" : "FAILED");
}
