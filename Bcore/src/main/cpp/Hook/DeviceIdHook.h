#ifndef BLACKBOX_DEVICEIDHOOK_H
#define BLACKBOX_DEVICEIDHOOK_H

#include <jni.h>

/**
 * 20261231: 隔离客体 App 上报的 deviceId（device_prefs 中的持久 UUID）。
 * 由 SelfGuard 心跳线程每秒调用一次 tick()，首次定位成功即改写缓存与持久化值，
 * 之后只做轻量守护；目标类/方法/字段通过运行时解密 DEX 特征扫描定位，
 * 客体 App 升级混淆后仍可自动适配。
 */
class DeviceIdHook {
public:
    static void tick(JNIEnv *env);
};

#endif
