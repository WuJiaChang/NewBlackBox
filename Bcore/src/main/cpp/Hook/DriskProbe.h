#ifndef BLACKBOX_DRISKPROBE_H
#define BLACKBOX_DRISKPROBE_H

#include <jni.h>

/**
 * 20261230a: 纯诊断——记录爱加密 drisk（libijmdetect-drisk.so）的
 * NativeToolH.ncirv() / CmftLiveRiskCheck.getPhoneRiskInfo() 等返回值与上报字段。
 * 由 SelfGuard 心跳线程每秒调用一次 tick()，不主动改任何业务行为。
 */
class DriskProbe {
public:
    static void tick(JNIEnv *env);
};

#endif
