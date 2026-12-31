



#ifndef VIRTUAL_APP_JNIHOOK_H
#define VIRTUAL_APP_JNIHOOK_H

#include "ArtMethod.h"

#define HOOK_JNI(ret, func, ...) \
  ret (*orig_##func)(__VA_ARGS__); \
  ret new_##func(__VA_ARGS__)

class JniHook {
public:
    static void InitJniHook(JNIEnv *env, int api_level);
    static bool HookJniFun(JNIEnv *env, const char *class_name, const char *method_name, const char *sign, void * new_fun, void ** orig_fun,
                           bool is_static);
    // 20261230a: 允许直接传 jclass（客体 App 的类需经其 ClassLoader.loadClass 取得，
    // env->FindClass 在系统 ClassLoader 下找不到），避免重复查找。
    static bool HookJniFun(JNIEnv *env, jclass clazz, const char *method_name, const char *sign,
                           void *new_fun, void **orig_fun, bool is_static);
    static bool HookJniFun(JNIEnv *env, jobject java_method, void *new_fun, void **orig_fun, bool is_static);
};

#endif 
