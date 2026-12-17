#include <sys/system_properties.h>
#include <cstring>
#include "./xdl.h"
#include <android/log.h>
#include <dlfcn.h>
#include "Dobby/dobby.h"


#define LOG_TAG "VirtualSpoof"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

struct SpoofedProp {
    const char* key;
    const char* value;
};

SpoofedProp spoofed_props[] = {
        {"ro.product.model", "Pixel 6"},
        {"ro.product.brand", "google"},
        {"ro.product.manufacturer", "Google"},
        {"ro.product.device", "oriole"},
        {"ro.build.fingerprint", "google/oriole/oriole:12/SP1A.210812.015/7679548:user/release-keys"},
        {"ro.build.version.release", "12"},
        {"ro.build.version.security_patch", "2022-01-05"},
        {"ro.serialno", "1A2B3C4D5E6F"},
        {"ro.hardware", "qcom"},
        {"ro.boot.hardware", "qcom"},
        {"ro.product.board", "lahaina"},
        {"ro.product.cpu.abi", "arm64-v8a"},
        {"ro.build.type", "user"},
        {"ro.build.tags", "release-keys"},
        {"ro.kernel.qemu", "0"},
        {"ro.kernel.android.qemud", ""},
        {"ro.hardware.egl", "adreno"},
        {"ro.boot.qemu", "0"},
    {nullptr, nullptr} 
};


static int (*orig_system_property_get)(const char *name, char *value) = nullptr;

/* 20261216f: 伪装开关。默认开（保持既有行为）；客体 com.mobile.zcfwnew 由 Java 侧
 * 在 handleBindApplication 里关掉（setVirtualSpoof(0)）—— 伪装与 zygote 定死的
 * Java Build.* 数值不一致，被活体 SDK 的环境风控判为改机 => EnvUnsafeQuit。 */
static volatile int g_spoof_enabled = 1;

/* 关闭伪装时，每个名字只记一次敏感属性读取（W 级 -> 会被 trace feeder 收走） */
static char g_logged_props[128][64];
static int g_logged_n = 0;

static bool prop_interesting(const char *n) {
    if (!n) return false;
    return strstr(n, "ro.build") || strstr(n, "ro.product") || strstr(n, "ro.debuggable")
        || strstr(n, "ro.secure") || strstr(n, "ro.kernel") || strstr(n, "qemu")
        || strstr(n, "serial") || strstr(n, "ro.hardware") || strstr(n, "ro.boot")
        || strstr(n, "ro.misctrl") || strstr(n, "frida") || strstr(n, "xposed")
        || strstr(n, "ro.vivo") || strstr(n, "persist.vivo") || strstr(n, "ro.rom");
}

static bool prop_first_read(const char *name) {
    if (!prop_interesting(name)) return false;
    for (int i = 0; i < g_logged_n; ++i) {
        if (strncmp(g_logged_props[i], name, 63) == 0) return false;
    }
    if (g_logged_n >= 128) return false;
    strncpy(g_logged_props[g_logged_n], name, 63);
    g_logged_props[g_logged_n][63] = 0;
    g_logged_n++;
    return true;
}


int my_system_property_get(const char *name, char *value) {
    if (g_spoof_enabled) {
        for (int i = 0; spoofed_props[i].key != nullptr; ++i) {
            if (strcmp(name, spoofed_props[i].key) == 0) {
                strcpy(value, spoofed_props[i].value);
                 LOGD("[spoof] %s = %s", name, value);
                return strlen(value);
            }
        }
        if (orig_system_property_get) {
            return orig_system_property_get(name, value);
        }
        value[0] = '\0';
        return 0;
    }
    int r = orig_system_property_get ? orig_system_property_get(name, value) : 0;
    if (!orig_system_property_get) value[0] = '\0';
    if (prop_first_read(name)) {
        /* W 级：CrashFileReporter feeder 会收进 trace。这是 SDK 环境风控读了什么属性的直接证据 */
        __android_log_print(ANDROID_LOG_WARN, "VirtualSpoof", "[ENV] prop %s = %s",
                            name, r > 0 ? value : "(empty)");
    }
    return r;
}

extern "C" void virtual_spoof_set_enabled(int on) {
    g_spoof_enabled = on ? 1 : 0;
    __android_log_print(ANDROID_LOG_WARN, "VirtualSpoof", "[ENV] VirtualSpoof enabled=%d", on);
}

void install_property_get_hook() {
    void* handle = xdl_open("libc.so", XDL_DEFAULT);
    void* target = xdl_dsym(handle, "__system_property_get", nullptr);
    if (target) {
        if (DobbyHook(target, (void*)my_system_property_get, (void**)&orig_system_property_get) == 0) {
            LOGD("Spoof installed successfully");
        } else {
            LOGD("Spoof hook failed");
        }
        xdl_close(handle);
    } else{
        xdl_close(handle);
    }

}


__attribute__((constructor)) void init_virtual_spoof()
{
    install_property_get_hook();
    LOGD("VirtualSpoof: __system_property_get hook loaded");
}
