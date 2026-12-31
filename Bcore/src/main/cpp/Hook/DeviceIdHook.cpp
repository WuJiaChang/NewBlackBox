// 20261231: 客体 App 上报 deviceId 隔离（自适应版本升级）
// 反编译 com.iwhalecloud.nmc.oms.network.interceptor.b 证实：
//   - 公共头 deviceId / traceId、打卡表单 deviceId 均来自 utils.b.h(Context)
//   - X-SIGN 签名串只取 x-lx-* 与 x-b-auth/x-b-target-id/app-id，deviceId 不参与验签
//   - h(Context) 先读静态缓存 String 字段（非空直接返回），否则读 device_prefs.device_uuid
// 因此把静态缓存字段持续改写为按 userId 派生的稳定 UUID，4 个调用点全部拿到干净值；
// device_prefs.xml 实测为爱加密加密存储，不直接写明文以免破坏原配置；
// 不依赖 ART 方法替换（黑盒 Java Hook 仅支持 Binder Proxy）。
// 目标类/方法/缓存在运行时解密的 [anon:dalvik-DEX data] 中按特征定位，
// 客体 App 更新改名/换包名后只要仍使用 device_uuid 持久化键即可自动适配。
#include "DeviceIdHook.h"

#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern "C" const char *sg_get_log_path();

static void dev_log(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_WARN, "BBoxDevId", "%s", buf);
    const char *path = sg_get_log_path();
    if (path != nullptr && path[0] != 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            dprintf(fd, "[DEVID] %s\n", buf);
            close(fd);
        }
    }
}

static uint32_t fnv1a(const char *s, uint32_t init) {
    uint32_t h = init;
    for (; *s != 0; s++) {
        h ^= (uint8_t) *s;
        h *= 16777619u;
    }
    return h;
}

// 32 位无横线小写 hex，与 App 自身 UUID.randomUUID().toString().replace("-", "") 格式一致
static void make_fake_uuid(int uid, char out[33]) {
    char seed[160];
    snprintf(seed, sizeof(seed), "blackbox.zcfw.device.v1.u%d", uid);
    snprintf(out, 33, "%08x%08x%08x%08x",
             fnv1a(seed, 0x811c9dc5u), fnv1a(seed, 0x9e3779b9u),
             fnv1a(seed, 0x85ebca6bu), fnv1a(seed, 0xc2b2ae35u));
    out[32] = 0;
}

// ---------------------------------------------------------------- DEX 轻量解析
static uint16_t rd16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint32_t read_uleb(const uint8_t *p, const uint8_t *end, size_t *adv) {
    uint32_t r = 0;
    int shift = 0;
    size_t i = 0;
    while (p + i < end && i < 5) {
        uint8_t b = p[i++];
        r |= (uint32_t) (b & 0x7f) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    *adv = i;
    return r;
}
static const char *dex_str(const uint8_t *d, size_t len, uint32_t idx) {
    if (idx == 0xffffffffu) return nullptr;
    uint32_t sc = rd32(d + 0x38), so = rd32(d + 0x3c);
    if (idx >= sc) return nullptr;
    uint32_t off = rd32(d + so + idx * 4);
    if (off >= len) return nullptr;
    const uint8_t *p = d + off, *end = d + len;
    size_t adv = 0;
    (void) read_uleb(p, end, &adv);
    p += adv;
    if (p >= end) return nullptr;
    return (const char *) p;
}
static const char *dex_type(const uint8_t *d, size_t len, uint32_t idx) {
    uint32_t tc = rd32(d + 0x40), to = rd32(d + 0x44);
    if (idx >= tc) return nullptr;
    return dex_str(d, len, rd32(d + to + idx * 4));
}

struct DevIdTarget {
    char cls[256];     // JNI 类名 a/b/c
    char method[128];  // 方法名
    char field[128];   // 静态缓存字段名
    bool found;
    DevIdTarget() : cls{0}, method{0}, field{0}, found(false) {}
};

static bool is_target_str(uint32_t idx, const uint8_t *d, size_t len) {
    const char *s = dex_str(d, len, idx);
    if (s == nullptr) return false;
    return strcmp(s, "device_uuid") == 0 || strcmp(s, "device_prefs") == 0;
}

// 方法描述符是否为 (Landroid/content/Context;)Ljava/lang/String;
static bool is_device_id_proto(const uint8_t *d, size_t len, uint32_t proto_idx) {
    uint32_t pc = rd32(d + 0x48), po = rd32(d + 0x4c);
    if (proto_idx >= pc) return false;
    const uint8_t *pr = d + po + proto_idx * 12;
    const char *ret = dex_type(d, len, rd16(pr + 4));
    if (ret == nullptr || strcmp(ret, "Ljava/lang/String;") != 0) return false;
    uint32_t params_off = rd32(pr + 8);
    if (params_off == 0 || params_off + 4 > len) return false;
    uint32_t n = rd32(d + params_off);
    if (n != 1) return false;
    const char *p0 = dex_type(d, len, rd16(d + params_off + 4));
    return p0 != nullptr && strcmp(p0, "Landroid/content/Context;") == 0;
}

static void to_jni_name(const char *desc, char *out, size_t cap) {
    size_t n = strlen(desc);
    if (n < 2 || desc[0] != 'L' || desc[n - 1] != ';') { out[0] = 0; return; }
    size_t k = 0;
    for (size_t i = 1; i + 1 < n && k + 1 < cap; i++) {
        out[k++] = desc[i] == '/' ? '/' : desc[i];
    }
    out[k] = 0;
}

static bool scan_dex(const uint8_t *d, size_t len, DevIdTarget *out) {
    if (len < 0x70 || memcmp(d, "dex\n", 4) != 0) return false;
    uint32_t fs = rd32(d + 0x20);
    if (fs < 0x70 || fs > 24 * 1024 * 1024) return false;
    if (fs < len) len = fs;
    uint32_t sc = rd32(d + 0x38), so = rd32(d + 0x3c);
    uint32_t mc = rd32(d + 0x58), mo = rd32(d + 0x5c);
    uint32_t fc = rd32(d + 0x50), fo = rd32(d + 0x54);
    uint32_t tc = rd32(d + 0x40), to = rd32(d + 0x44);
    uint32_t cc = rd32(d + 0x60), co = rd32(d + 0x64);
    if (so == 0 || mo == 0 || co == 0 || fo == 0 || cc == 0 || sc == 0) return false;

    for (uint32_t ci = 0; ci < cc; ci++) {
        const uint8_t *cd = d + co + ci * 32;
        uint32_t class_idx = rd32(cd);
        uint32_t class_data_off = rd32(cd + 24);
        if (class_data_off == 0 || class_data_off >= len) continue;
        const char *class_desc = dex_type(d, len, class_idx);
        if (class_desc == nullptr || strstr(class_desc, "com/iwhalecloud/nmc/oms/") == nullptr) continue;

        const uint8_t *p = d + class_data_off, *end = d + len;
        size_t adv = 0;
        uint32_t sfs = read_uleb(p, end, &adv); p += adv;
        uint32_t ifs = read_uleb(p, end, &adv); p += adv;
        uint32_t dms = read_uleb(p, end, &adv); p += adv;
        (void) read_uleb(p, end, &adv); p += adv; // virtual methods
        for (uint32_t i = 0; i < sfs + ifs; i++) {
            read_uleb(p, end, &adv); p += adv;
            read_uleb(p, end, &adv); p += adv;
        }
        uint32_t mid = 0;
        for (uint32_t i = 0; i < dms && p + 2 < end; i++) {
            uint32_t diff = read_uleb(p, end, &adv); p += adv;
            uint32_t flags = read_uleb(p, end, &adv); p += adv;
            uint32_t code_off = read_uleb(p, end, &adv); p += adv;
            mid += diff;
            if ((flags & 0x0008) == 0 || code_off == 0 || code_off + 16 >= len || mid >= mc) continue;
            const uint8_t *mi = d + mo + mid * 8;
            uint32_t proto_idx = rd16(mi + 2);
            uint32_t name_idx = rd32(mi + 4);
            if (!is_device_id_proto(d, len, proto_idx)) continue;
            const uint8_t *code = d + code_off;
            uint32_t insns_size = rd32(code + 12);
            if (insns_size == 0 || insns_size > 100000) continue;
            const uint16_t *insns = (const uint16_t *) (code + 16);
            bool hit_str = false;
            uint32_t put_field = 0xffffffffu;
            for (uint32_t k = 0; k + 2 < insns_size; k++) {
                uint8_t op = (uint8_t) (insns[k] & 0xff);
                if (op == 0x1a) { // const-string vAA, string@BBBB
                    if (is_target_str(insns[k + 1], d, len)) hit_str = true;
                    k++;
                } else if (op == 0x1b) { // const-string/jumbo vAA, string@BBBBBBBB
                    uint32_t idx = (uint32_t) insns[k + 1] | ((uint32_t) insns[k + 2] << 16);
                    if (is_target_str(idx, d, len)) hit_str = true;
                    k += 2;
                } else if (op == 0x69) { // sput-object vAA, field@BBBB (21c)
                    if (put_field == 0xffffffffu) put_field = insns[k + 1];
                    k++;
                }
            }
            if (!hit_str) continue;
            const char *mname = dex_str(d, len, name_idx);
            if (mname == nullptr || mname[0] == 0) continue;
            to_jni_name(class_desc, out->cls, sizeof(out->cls));
            snprintf(out->method, sizeof(out->method), "%s", mname);
            out->found = true;
            // 从 sput-object 定位静态 String 缓存字段
            if (put_field < fc) {
                const uint8_t *fi = d + fo + put_field * 8;
                uint32_t tidx = rd16(fi + 2);
                const char *ft = dex_type(d, len, tidx);
                const char *fn = dex_str(d, len, rd32(fi + 4));
                if (ft != nullptr && strcmp(ft, "Ljava/lang/String;") == 0 &&
                    fn != nullptr && fn[0] != 0) {
                    snprintf(out->field, sizeof(out->field), "%s", fn);
                }
            }
            return true;
        }
    }
    return false;
}

static bool scan_maps_for_target(DevIdTarget *out) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (f == nullptr) return false;
    char line[1024];
    uintptr_t segs[16];
    size_t nseg = 0;
    while (fgets(line, sizeof(line), f) != nullptr) {
        if (strstr(line, "[anon:dalvik-DEX data]") == nullptr) continue;
        if (strstr(line, "r--p") == nullptr && strstr(line, "rw-p") == nullptr) continue;
        unsigned long long a = 0, b = 0;
        if (sscanf(line, "%llx-%llx", &a, &b) != 2) continue;
        if (nseg < 16) segs[nseg++] = (uintptr_t) a;
    }
    fclose(f);
    static const size_t MAX_DEX = 16 * 1024 * 1024;
    uint8_t *buf = (uint8_t *) malloc(MAX_DEX);
    if (buf == nullptr) return false;
    int fd = open("/proc/self/mem", O_RDONLY);
    bool ok = false;
    if (fd >= 0) {
        for (size_t i = 0; i < nseg && !ok; i++) {
            ssize_t got = pread(fd, buf, 0x70, (off_t) segs[i]);
            if (got < 0x70 || memcmp(buf, "dex\n", 4) != 0) continue;
            uint32_t fs = rd32(buf + 0x20);
            if (fs < 0x70 || fs > MAX_DEX) continue;
            got = pread(fd, buf, fs, (off_t) segs[i]);
            if ((uint32_t) got == fs) {
                ok = scan_dex(buf, (size_t) got, out);
            }
        }
        close(fd);
    }
    free(buf);
    return ok;
}

// ---------------------------------------------------------------- JNI 侧改写
static jobject s_app = nullptr;
static jobject s_loader = nullptr;
static volatile int s_busy = 0;
static char g_fake_uuid[33] = {0};
static char g_cls[256] = {0};
static char g_method[128] = {0};
static char g_field[128] = {0};
static int s_check_n = 0;
static jclass find_class(JNIEnv *env, const char *name);

static void verify_h_return(JNIEnv *env) {
    if (g_cls[0] == 0 || g_method[0] == 0 || s_app == nullptr) return;
    if ((s_check_n++ % 10) != 0) return;
    jclass c = find_class(env, g_cls);
    if (c == nullptr) return;
    jmethodID m = env->GetStaticMethodID(c, g_method, "(Landroid/content/Context;)Ljava/lang/String;");
    if (m == nullptr) { env->ExceptionClear(); env->DeleteLocalRef(c); return; }
    jstring js = (jstring) env->CallStaticObjectMethod(c, m, s_app);
    if (js != nullptr && !env->ExceptionCheck()) {
        const char *s = env->GetStringUTFChars(js, nullptr);
        if (s != nullptr) {
            dev_log("h() self-check=%s expect=%s match=%d", s, g_fake_uuid,
                    (int) (strcmp(s, g_fake_uuid) == 0));
            env->ReleaseStringUTFChars(js, s);
        }
        env->DeleteLocalRef(js);
    } else env->ExceptionClear();
    env->DeleteLocalRef(c);
}

static void resolve_context(JNIEnv *env) {
    if (s_loader != nullptr) return;
    jclass at = env->FindClass("android/app/ActivityThread");
    if (at == nullptr) { env->ExceptionClear(); return; }
    jmethodID ca = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
    if (ca != nullptr) {
        jobject app = env->CallStaticObjectMethod(at, ca);
        if (app != nullptr && !env->ExceptionCheck()) {
            s_app = env->NewGlobalRef(app);
            jclass ac = env->GetObjectClass(app);
            jmethodID gc = env->GetMethodID(ac, "getClassLoader", "()Ljava/lang/ClassLoader;");
            if (gc != nullptr) {
                jobject loader = env->CallObjectMethod(app, gc);
                if (loader != nullptr && !env->ExceptionCheck()) {
                    s_loader = env->NewGlobalRef(loader);
                    env->DeleteLocalRef(loader);
                } else env->ExceptionClear();
            }
            env->DeleteLocalRef(ac);
            env->DeleteLocalRef(app);
        } else env->ExceptionClear();
    }
    env->DeleteLocalRef(at);
}

static jclass find_class(JNIEnv *env, const char *name) {
    jclass out = nullptr;
    if (s_loader != nullptr) {
        jclass cl = env->FindClass("java/lang/ClassLoader");
        if (cl != nullptr) {
            jmethodID lm = env->GetMethodID(cl, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
            jstring jn = env->NewStringUTF(name);
            if (lm != nullptr && jn != nullptr) {
                jobject o = env->CallObjectMethod(s_loader, lm, jn);
                if (o != nullptr && !env->ExceptionCheck()) out = (jclass) o;
                else env->ExceptionClear();
            }
            if (jn != nullptr) env->DeleteLocalRef(jn);
            env->DeleteLocalRef(cl);
        }
    }
    if (out == nullptr) {
        out = env->FindClass(name);
        if (out == nullptr) env->ExceptionClear();
    }
    return out;
}

// 从宿主虚拟数据目录提取 userId；取不到按 0 处理
static int current_user_id(JNIEnv *env) {
    if (s_app == nullptr) return 0;
    jclass ac = env->GetObjectClass(s_app);
    jmethodID gm = env->GetMethodID(ac, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;");
    if (gm == nullptr) { env->ExceptionClear(); env->DeleteLocalRef(ac); return 0; }
    jobject ai = env->CallObjectMethod(s_app, gm);
    env->DeleteLocalRef(ac);
    if (ai == nullptr || env->ExceptionCheck()) { env->ExceptionClear(); return 0; }
    jclass aic = env->GetObjectClass(ai);
    jfieldID fd = env->GetFieldID(aic, "dataDir", "Ljava/lang/String;");
    int uid = 0;
    if (fd != nullptr) {
        jstring js = (jstring) env->GetObjectField(ai, fd);
        if (js != nullptr) {
            const char *dd = env->GetStringUTFChars(js, nullptr);
            if (dd != nullptr) {
                const char *p = strstr(dd, "/blackbox/data/user/");
                if (p != nullptr) uid = atoi(p + strlen("/blackbox/data/user/"));
                env->ReleaseStringUTFChars(js, dd);
            }
            env->DeleteLocalRef(js);
        }
    }
    env->DeleteLocalRef(aic);
    env->DeleteLocalRef(ai);
    if (env->ExceptionCheck()) env->ExceptionClear();
    return uid >= 0 ? uid : 0;
}

static bool apply_cache(JNIEnv *env, const char *cls, const char *field, const char *fake) {
    if (cls[0] == 0 || field[0] == 0) return false;
    jclass c = find_class(env, cls);
    if (c == nullptr) return false;
    jfieldID fid = env->GetStaticFieldID(c, field, "Ljava/lang/String;");
    if (fid == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(c);
        return false;
    }
    jstring js = env->NewStringUTF(fake);
    if (js == nullptr) { env->DeleteLocalRef(c); return false; }
    env->SetStaticObjectField(c, fid, js);
    bool ok = !env->ExceptionCheck();
    if (!ok) env->ExceptionClear();
    env->DeleteLocalRef(js);
    env->DeleteLocalRef(c);
    return ok;
}

static bool cache_matches(JNIEnv *env, const char *cls, const char *field, const char *fake) {
    jclass c = find_class(env, cls);
    if (c == nullptr) return false;
    jfieldID fid = env->GetStaticFieldID(c, field, "Ljava/lang/String;");
    if (fid == nullptr) { env->ExceptionClear(); env->DeleteLocalRef(c); return false; }
    jstring js = (jstring) env->GetStaticObjectField(c, fid);
    bool same = false;
    if (js != nullptr) {
        const char *s = env->GetStringUTFChars(js, nullptr);
        if (s != nullptr) { same = strcmp(s, fake) == 0; env->ReleaseStringUTFChars(js, s); }
        env->DeleteLocalRef(js);
    }
    env->DeleteLocalRef(c);
    if (env->ExceptionCheck()) env->ExceptionClear();
    return same;
}

void DeviceIdHook::tick(JNIEnv *env) {
    if (env == nullptr || s_busy != 0) return;
    s_busy = 1;
    resolve_context(env);
    if (s_app == nullptr || s_loader == nullptr) { s_busy = 0; return; }
    if (g_cls[0] == 0) {
        make_fake_uuid(current_user_id(env), g_fake_uuid);
        // 快速路径：当前版本已知类名/方法/缓存字段
        DevIdTarget t;
        snprintf(t.cls, sizeof(t.cls), "com/iwhalecloud/nmc/oms/utils/b");
        snprintf(t.method, sizeof(t.method), "h");
        snprintf(t.field, sizeof(t.field), "f11136a");
        t.found = true;
        jclass probe = find_class(env, t.cls);
        jmethodID mid = nullptr;
        if (probe != nullptr) {
            mid = env->GetStaticMethodID(probe, "h", "(Landroid/content/Context;)Ljava/lang/String;");
            if (mid == nullptr) env->ExceptionClear();
            env->DeleteLocalRef(probe);
        }
        bool ok = (mid != nullptr) && apply_cache(env, t.cls, t.field, g_fake_uuid);
        if (!ok) {
            // 自适应路径：扫运行时解密 DEX，按 device_uuid/device_prefs + 方法签名 + sput-object 定位
            DevIdTarget scanned;
            if (scan_maps_for_target(&scanned) && scanned.found) {
                t = scanned;
                dev_log("dex locate cls=%s method=%s field=%s", t.cls, t.method, t.field);
                ok = apply_cache(env, t.cls, t.field, g_fake_uuid);
            }
        }
        if (ok) {
            snprintf(g_cls, sizeof(g_cls), "%s", t.cls);
            snprintf(g_method, sizeof(g_method), "%s", t.method);
            snprintf(g_field, sizeof(g_field), "%s", t.field);
            dev_log("cache set cls=%s method=%s field=%s fake=%s uid=%d",
                    g_cls, g_method, g_field, g_fake_uuid, current_user_id(env));
        } else {
            static int s_fail_n = 0;
            if (s_fail_n++ < 6) {
                dev_log("apply_cache FAILED cls=%s field=%s fastMid=%d", t.cls, t.field, mid != nullptr);
            }
            s_busy = 0;
            return;
        }
    }
    // 轻量守护：若 App 自己把缓存刷新成旧 UUID，立刻改回（device_prefs 为加密存储，不写明文）
    if (!cache_matches(env, g_cls, g_field, g_fake_uuid)) {
        bool ok = apply_cache(env, g_cls, g_field, g_fake_uuid);
        dev_log("guard re-set cache ok=%d", (int) ok);
    }
    verify_h_return(env);
    s_busy = 0;
}
