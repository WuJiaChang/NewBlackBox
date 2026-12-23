#ifndef BLACKBOX_CAMERAHOOK_H
#define BLACKBOX_CAMERAHOOK_H

#include <jni.h>

/**
 * 20261218d/e: 钩住 android.hardware.Camera#native_setup（Camera1 原生入口）。
 * Java 层把 native_setup 的返回值映射成 "Unknown camera error" 吞掉了真实 errno，
 * 这里原样记录返回值、参数与 uid/tid，供 trace 判读。
 * 20261218e: API 37 签名换成 (Object, int, CameraCompatibilityInfo, boolean, Parcel, int)，
 * 同时快照 Parcel 里的 AttributionSourceState（uid/pkg 归属）。
 */
class CameraHook {
public:
    static void init(JNIEnv *env);
};

#endif
