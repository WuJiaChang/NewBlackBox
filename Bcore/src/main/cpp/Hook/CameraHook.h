#ifndef BLACKBOX_CAMERAHOOK_H
#define BLACKBOX_CAMERAHOOK_H

#include <jni.h>

/**
 * 20261218d: 钩住 android.hardware.Camera#native_setup（Camera1 原生入口）。
 * Java 层把 native_setup 的返回值映射成 "Unknown camera error" 吞掉了真实 errno，
 * 这里原样记录 errno、传入的 packageName、以及 native 视角的 uid/tid，供 trace 判读。
 */
class CameraHook {
public:
    static void init(JNIEnv *env);
};

#endif
