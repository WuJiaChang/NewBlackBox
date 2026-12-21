package top.niunaijun.blackbox.fake.service;

import android.app.ActivityManager;
import android.content.Intent;
import android.os.IBinder;

import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

import black.android.app.BRActivityClient;
import black.android.app.BRActivityClientActivityClientControllerSingleton;
import black.android.util.BRSingleton;
import top.niunaijun.blackbox.core.CrashFileReporter;
import top.niunaijun.blackbox.fake.frameworks.BActivityManager;
import top.niunaijun.blackbox.fake.hook.ClassInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.fake.hook.ScanClass;
import top.niunaijun.blackbox.utils.compat.TaskDescriptionCompat;


@ScanClass(ActivityManagerCommonProxy.class)
public class IActivityClientProxy extends ClassInvocationStub {
    public static final String TAG = "IActivityClientProxy";
    private final Object who;
    private static volatile IActivityClientProxy sLast;
    private static final java.util.concurrent.atomic.AtomicBoolean sCamTestRunning =
            new java.util.concurrent.atomic.AtomicBoolean(false);

    public IActivityClientProxy(Object who) {
        this.who = who;
        sLast = this;
    }

    private static String clsName(Object o) {
        return o == null ? "null" : o.getClass().getName();
    }

    private static void note(String s) {
        try {
            CrashFileReporter.note("[HOOK] " + s);
        } catch (Throwable ignored) {
        }
    }

    @Override
    protected Object getWho() {
        if (who != null) {
            return who;
        }
        // Android 14+ 优先走 ActivityClient.getActivityClientController()；
        // 旧路径（Singleton.mInstance）在新版 Singleton 已不再被 mKnownInstance 检查使用。
        try {
            Object controller = BRActivityClient.get().getActivityClientController();
            if (controller != null) {
                return controller;
            }
        } catch (Throwable t) {
            note("aclient getController ERR " + t);
        }
        Object instance = BRActivityClient.get().getInstance();
        Object singleton = BRActivityClient.get(instance).INTERFACE_SINGLETON();
        return BRSingleton.get(singleton).get();
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        Object instance = BRActivityClient.get().getInstance();
        Object singleton = BRActivityClient.get(instance).INTERFACE_SINGLETON();
        // Android 14+：ActivityClient.getActivityClientController() 优先读 mKnownInstance
        // （system server 经 setActivityClientController 预先写入），只写 Singleton.mInstance
        // 会被忽略 → 代理不生效。两个字段都写，双保险。
        boolean a = false;
        boolean b = false;
        try {
            BRSingleton.get(singleton)._set_mInstance(proxyInvocation);
            a = true;
        } catch (Throwable t) {
            note("aclient set-mInstance FAIL " + t);
        }
        try {
            BRActivityClientActivityClientControllerSingleton.get(singleton)
                    ._set_mKnownInstance(proxyInvocation);
            b = true;
        } catch (Throwable t) {
            note("aclient set-mKnownInstance FAIL " + t);
        }
        Object now = null;
        try {
            now = BRActivityClient.get().getActivityClientController();
        } catch (Throwable ignored) {
        }
        note("aclient inject mInstance=" + a + " mKnown=" + b
                + " active=" + clsName(now) + " activeIsProxy=" + (now instanceof Proxy));
    }

    @Override
    public void injectHook() {
        try {
            Object cur = BRActivityClient.get().getActivityClientController();
            if (cur != null && cur instanceof Proxy && cur == getProxyInvocation()) {
                return; // 已是在位代理，避免重复包裹
            }
        } catch (Throwable ignored) {
        }
        try {
            super.injectHook();
            Object p = getProxyInvocation();
            note("aclient injectHook ok who=" + clsName(getBase())
                    + " proxy=" + clsName(p) + " isProxy=" + (p instanceof Proxy));
        } catch (Throwable t) {
            note("aclient injectHook FAIL " + t + " who=" + clsName(who));
        }
    }

    @Override
    public boolean isBadEnv() {
        // 20261217: 必须真正校验代理是否还在位。framework 在 bind 之后可能调用
        // ActivityClient.setActivityClientController() 把 mKnownInstance 覆盖回真实控制器，
        // 旧的 false 让 HookManager.checkEnv() 永远不重装 → finish 调用栈一条都抓不到。
        try {
            Object controller = BRActivityClient.get().getActivityClientController();
            return controller == null
                    || !(controller instanceof Proxy)
                    || controller != getProxyInvocation();
        } catch (Throwable t) {
            note("aclient isBadEnv EX " + t);
            return true;
        }
    }

    @Override
    public Object getProxyInvocation() {
        return super.getProxyInvocation();
    }

    // 20261217m: 代理调用计数 + 入口探针。
    // probe 只证明 getActivityClientController() 返回了本代理（数据面），不能证明 framework
    // 真会调到它（framework 可能 AOT/内联直接调 Stub$Proxy）。这里统计 invoke 实际命中：
    // 若整场 session invoked=0，说明调用面根本没走代理；若 >=1 但 finish 没日志，再看方法名。
    private static final java.util.concurrent.atomic.AtomicInteger sInvokeCount =
            new java.util.concurrent.atomic.AtomicInteger();

    public static int invokeCount() {
        return sInvokeCount.get();
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        try {
            String n = method != null ? method.getName() : "?";
            int c = sInvokeCount.incrementAndGet();
            if (c <= 30) {
                note("aclient invoke#" + c + " " + n + " argc=" + (args == null ? 0 : args.length)
                        + " thr=" + Thread.currentThread().getName());
            }
            if (n.toLowerCase().contains("finish") && c > 30) {
                note("aclient invoke FINISH " + n + " argc=" + (args == null ? 0 : args.length)
                        + " #" + c + " thr=" + Thread.currentThread().getName());
                if (!n.equals("finishActivityWithKeyEvent") && !n.equals("finishActivity")
                        && !n.equals("finishActivityAffinity") && !n.equals("finishSubActivity")) {
                    // 未知的 finish 族方法（OEM 定制）：至少把调用栈留下来
                    noteFinishCaller("invoke:" + n);
                }
            }
        } catch (Throwable ignored) {
        }
        return super.invoke(proxy, method, args);
    }

    @Override
    public void onlyProxy(boolean o) {
        super.onlyProxy(o);
    }

    @ProxyMethod("finishActivity")
    public static class FinishActivity extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            IBinder token = (IBinder) args[0];
            noteFinishCaller();
            BActivityManager.get().onFinishActivity(token);
            return method.invoke(who, args);
        }
    }

    /**
     * 20261218a: Android 17（vivo API 37）上 Activity.finish() 走的不是 finishActivity，而是
     * IActivityClientController.finishActivityWithKeyEvent（argc=5）。此前只钩 finishActivity，
     * 导致所有 finish（含 jklive 的 EnvUnsafeQuit 退出）都命中不到钩子：既拿不到调用栈，
     * 也没触发 onFinishActivity。这里按方法名钩住并打印全部参数（含 Intent extras）。
     */
    @ProxyMethod("finishActivityWithKeyEvent")
    public static class FinishActivityWithKeyEvent extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            try {
                note("aclient finishKeyEvent argc=" + (args == null ? 0 : args.length)
                        + " args=" + describeArgs(args));
                IActivityClientProxy.noteFinishCaller("finishActivityWithKeyEvent");
                if (args != null && args.length > 0 && args[0] instanceof IBinder) {
                    BActivityManager.get().onFinishActivity((IBinder) args[0]);
                }
                String ex = "";
                Object data = (args != null && args.length > 2) ? args[2] : null;
                if (data instanceof Intent) {
                    try {
                        android.os.Bundle b = ((Intent) data).getExtras();
                        if (b != null) {
                            ex = String.valueOf(b);
                        }
                    } catch (Throwable ignored) {
                    }
                }
                if (ex.contains("CaptureError")) {
                    try {
                        final String why = ex;
                        new Thread(() -> cameraSelfTest(why), "bbox-camtest").start();
                    } catch (Throwable ignored) {
                    }
                }
            } catch (Throwable ignored) {
            }
            return method.invoke(who, args);
        }
    }

    /**
     * 20261218b/c: SDK 以 CaptureErrorQuit 退出时（CameraHelper#startPreview:140 立即失败），
     * 旁路线程延迟后做 Camera1 自测（避开与 SDK 抢相机），并补充 Camera2 openCamera
     * 与上下文/AttributionSource 信息，把系统真实反馈落 trace：
     *  - Camera1 open FAIL 且换了上下文后仍失败 → 宿主 UID 在相机服务侧被拒（权限/归属）；
     *  - Camera1 open 通过但 SDK 失败 → SDK 自身参数/时序；
     *  - Camera2 的 error code / CameraAccessException reason 给出具体原因（in use / disabled / permission）。
     */
    private static void cameraSelfTest(String why) {
        if (!sCamTestRunning.compareAndSet(false, true)) {
            note("aclient camselftest skip(running) why=" + why);
            return;
        }
        try {
            runCameraSelfTest(why);
        } finally {
            sCamTestRunning.set(false);
        }
    }

    private static void runCameraSelfTest(String why) {
        try {
            Thread.sleep(1500);
        } catch (Throwable ignored) {
        }
        note("aclient camselftest begin why=" + why);
        dumpCamEnv();
        dumpCamMethods();
        for (int attempt = 1; attempt <= 2; attempt++) {
            for (int id = 0; id <= 1; id++) {
                try {
                    android.hardware.Camera c = android.hardware.Camera.open(id);
                    note("aclient camselftest#" + attempt + " open(" + id + ") OK " + c);
                    try {
                        c.release();
                    } catch (Throwable ignored) {
                    }
                } catch (Throwable t) {
                    Throwable root = t;
                    while (root.getCause() != null && root.getCause() != root) {
                        root = root.getCause();
                    }
                    note("aclient camselftest#" + attempt + " open(" + id + ") FAIL "
                            + t.getClass().getName() + ": " + t.getMessage()
                            + " root=" + root.getClass().getName() + ": " + root.getMessage());
                }
                try {
                    Thread.sleep(500);
                } catch (Throwable ignored) {
                }
            }
        }
        // 等 SDK 两个 Activity 都销毁（onDestroy 后才释放相机），再测一次空闲状态下的 open
        try {
            Thread.sleep(1200);
        } catch (Throwable ignored) {
        }
        try {
            android.hardware.Camera c = android.hardware.Camera.open();
            note("aclient camselftest#late open OK " + c);
            try {
                c.release();
            } catch (Throwable ignored) {
            }
        } catch (Throwable t) {
            note("aclient camselftest#late open FAIL " + t.getClass().getName() + ": " + t.getMessage());
        }
        // 20261218e: API 37 的 open 签名是 open(int, Context, CameraCompatibilityInfo)，
        // 用宿主上下文再试一次，区分 guest 上下文 Attr 归属与宿主身份问题。
        try {
            android.content.Context hostCtx = top.niunaijun.blackbox.BlackBoxCore.get().getContext();
            if (hostCtx != null) {
                Class<?> camCls = Class.forName("android.hardware.Camera");
                Class<?> compatCls = Class.forName("android.content.res.CameraCompatibilityInfo");
                Object compat = null;
                try {
                    java.lang.reflect.Constructor<?> c0 = compatCls.getDeclaredConstructor();
                    c0.setAccessible(true);
                    compat = c0.newInstance();
                } catch (Throwable t) {
                    note("aclient camselftest#hostctx compat-ctor-EX " + t);
                }
                java.lang.reflect.Method m = camCls.getMethod("open", int.class,
                        android.content.Context.class, compatCls);
                Object c = m.invoke(null, 0, hostCtx, compat);
                note("aclient camselftest#hostctx open(0,hostCtx) OK " + c);
                try {
                    if (c != null) {
                        c.getClass().getMethod("release").invoke(c);
                    }
                } catch (Throwable ignored) {
                }
            } else {
                note("aclient camselftest#hostctx hostCtx=null");
            }
        } catch (Throwable t) {
            Throwable root = t;
            while (root.getCause() != null && root.getCause() != root) {
                root = root.getCause();
            }
            note("aclient camselftest#hostctx open FAIL " + t.getClass().getName() + ": "
                    + t.getMessage() + " root=" + root.getClass().getName() + ": " + root.getMessage());
        }
        try {
            Thread.sleep(400);
        } catch (Throwable ignored) {
        }
        // Camera2 分别用宿主上下文与 guest Application 上下文各开一次：
        // host 成功只是证明相机服务/硬件正常；guest 若失败 → AttributionSource/UID 归属被拒。
        try {
            camera2SelfTest("host", top.niunaijun.blackbox.BlackBoxCore.get().getContext(), 0);
        } catch (Throwable t) {
            note("[CAM2:host] outer-EX " + t);
        }
        try {
            Thread.sleep(600);
        } catch (Throwable ignored) {
        }
        android.content.Context guestCtx = null;
        try {
            Object app = Class.forName("android.app.ActivityThread")
                    .getMethod("currentApplication").invoke(null);
            if (app instanceof android.content.Context) {
                guestCtx = (android.content.Context) app;
            }
        } catch (Throwable ignored) {
        }
        try {
            camera2SelfTest("guest", guestCtx, 0);
        } catch (Throwable t) {
            note("[CAM2:guest] outer-EX " + t);
        }
    }

    private static String callNoArg(Object target, String name) {
        try {
            java.lang.reflect.Method m = target.getClass().getMethod(name);
            m.setAccessible(true);
            return String.valueOf(m.invoke(target));
        } catch (Throwable t) {
            return "EX:" + t;
        }
    }

    /** 20261218d: 把 AttributionSource 的 uid/pkg/tag/next 完整展开（toString 只有对象地址）。 */
    private static String describeAttr(Object attr) {
        if (attr == null) {
            return "null";
        }
        StringBuilder sb = new StringBuilder(attr.getClass().getName()).append('{');
        sb.append("uid=").append(callNoArg(attr, "getUid")).append(' ');
        sb.append("pkg=").append(callNoArg(attr, "getPackageName")).append(' ');
        sb.append("tag=").append(callNoArg(attr, "getAttributionTag")).append(' ');
        try {
            Object next = attr.getClass().getMethod("getNext").invoke(attr);
            sb.append("next=").append(next == null ? "null" : describeAttr(next));
        } catch (Throwable t) {
            sb.append("next=EX:").append(t);
        }
        try {
            Object state = attr.getClass().getMethod("getState").invoke(attr);
            sb.append(" state=").append(state);
        } catch (Throwable ignored) {
        }
        return sb.append('}').toString();
    }

    /** 20261218d: 列出 Camera 的 native/open 方法签名，确认 CameraHook 目标是否命中。 */
    private static void dumpCamMethods() {
        try {
            Class<?> camCls = Class.forName("android.hardware.Camera");
            java.lang.reflect.Method[] ms = camCls.getDeclaredMethods();
            StringBuilder sb = new StringBuilder();
            for (java.lang.reflect.Method m : ms) {
                String n = m.getName();
                if (!n.contains("native") && !n.equals("open") && !n.equals("getNumberOfCameras")) {
                    continue;
                }
                if (sb.length() > 0) {
                    sb.append(" | ");
                }
                if (java.lang.reflect.Modifier.isStatic(m.getModifiers())) {
                    sb.append("static ");
                }
                sb.append(n).append('(');
                Class<?>[] ps = m.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) {
                        sb.append(',');
                    }
                    sb.append(ps[i].getName());
                }
                sb.append(')').append(m.getReturnType().getName());
            }
            String s = sb.toString();
            note("aclient camenv methods " + (s.length() > 1400 ? s.substring(0, 1400) : s));
            dumpCamCompat();
        } catch (Throwable t) {
            note("aclient camenv methods-EX " + t);
        }
    }

    /** 20261218e: 打印 CameraCompatibilityInfo 的构造器/方法，供 #hostctx 反射调用与解读 native_setup 第三参。 */
    private static void dumpCamCompat() {
        try {
            Class<?> cc = Class.forName("android.content.res.CameraCompatibilityInfo");
            StringBuilder sb = new StringBuilder();
            for (java.lang.reflect.Constructor<?> c : cc.getDeclaredConstructors()) {
                if (sb.length() > 0) {
                    sb.append(" | ");
                }
                sb.append("ctor(");
                Class<?>[] ps = c.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) {
                        sb.append(',');
                    }
                    sb.append(ps[i].getName());
                }
                sb.append(')');
            }
            for (java.lang.reflect.Method m : cc.getDeclaredMethods()) {
                if (sb.length() > 0) {
                    sb.append(" | ");
                }
                sb.append(m.getName()).append('(');
                Class<?>[] ps = m.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) {
                        sb.append(',');
                    }
                    sb.append(ps[i].getName());
                }
                sb.append(')').append(m.getReturnType().getName());
            }
            String s = sb.toString();
            note("aclient camenv compat " + (s.length() > 900 ? s.substring(0, 900) : s));
        } catch (Throwable t) {
            note("aclient camenv compat-EX " + t);
        }
    }

    private static void dumpCamEnv() {
        try {
            java.io.BufferedReader br = new java.io.BufferedReader(
                    new java.io.FileReader("/proc/self/status"));
            try {
                String line;
                int n = 0;
                while ((line = br.readLine()) != null && n++ < 200) {
                    if (line.startsWith("Uid:") || line.startsWith("Gid:")
                            || line.startsWith("TracerPid:")) {
                        note("aclient camenv status " + line);
                    }
                }
            } finally {
                br.close();
            }
        } catch (Throwable t) {
            note("aclient camenv status-EX " + t);
        }
        try {
            note("aclient camenv ids myPid=" + android.os.Process.myPid()
                    + " myTid=" + android.os.Process.myTid()
                    + " myUid=" + android.os.Process.myUid());
        } catch (Throwable t) {
            note("aclient camenv ids-EX " + t);
        }
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            note("aclient camenv at currentOpPackageName="
                    + at.getMethod("currentOpPackageName").invoke(null)
                    + " currentPackageName="
                    + at.getMethod("currentPackageName").invoke(null));
        } catch (Throwable t) {
            note("aclient camenv at-EX " + t);
        }
        try {
            Object app = null;
            try {
                Class<?> at = Class.forName("android.app.ActivityThread");
                app = at.getMethod("currentApplication").invoke(null);
            } catch (Throwable ignored) {
            }
            if (app instanceof android.content.Context) {
                android.content.Context c = (android.content.Context) app;
                Object attr = null;
                try {
                    attr = c.getClass().getMethod("getAttributionSource").invoke(c);
                } catch (Throwable ignored) {
                }
                note("aclient camenv appCtx pkg=" + c.getPackageName()
                        + " opPkg=" + c.getOpPackageName()
                        + " attr=" + describeAttr(attr));
                android.content.Context ac = c.getApplicationContext();
                if (ac != null && ac != c) {
                    Object attr2 = null;
                    try {
                        attr2 = ac.getClass().getMethod("getAttributionSource").invoke(ac);
                    } catch (Throwable ignored) {
                    }
                    note("aclient camenv appCtx2 pkg=" + ac.getPackageName()
                            + " opPkg=" + ac.getOpPackageName()
                            + " attr=" + describeAttr(attr2));
                }
            } else {
                note("aclient camenv appCtx=" + app);
            }
        } catch (Throwable t) {
            note("aclient camenv appCtx-EX " + t);
        }
        try {
            android.content.Context hc = top.niunaijun.blackbox.BlackBoxCore.get().getContext();
            if (hc != null) {
                Object attr = null;
                try {
                    attr = hc.getClass().getMethod("getAttributionSource").invoke(hc);
                } catch (Throwable ignored) {
                }
                note("aclient camenv hostCtx pkg=" + hc.getPackageName()
                        + " opPkg=" + hc.getOpPackageName()
                        + " attr=" + describeAttr(attr));
            } else {
                note("aclient camenv hostCtx=null");
            }
        } catch (Throwable t) {
            note("aclient camenv hostCtx-EX " + t);
        }
    }

    /** 20261218c/d: 用 Camera2 打开一次，拿到系统的具体错误码/原因（Camera1 Java 层丢掉了 errno）。 */
    private static void camera2SelfTest(final String tag, android.content.Context ctx, int delayMs) {
        final String p = "[CAM2:" + tag + "] ";
        final android.os.HandlerThread ht = new android.os.HandlerThread("bbox-cam2-" + tag);
        try {
            if (ctx == null) {
                note(p + "ctx=null");
                return;
            }
            final android.hardware.camera2.CameraManager cm =
                    (android.hardware.camera2.CameraManager) ctx.getSystemService(
                            android.content.Context.CAMERA_SERVICE);
            if (cm == null) {
                note(p + "manager=null");
                return;
            }
            final String[] ids = cm.getCameraIdList();
            note(p + "ctxPkg=" + ctx.getPackageName() + " opPkg=" + ctx.getOpPackageName()
                    + " ids=" + (ids == null ? "null" : ids.length));
            if (ids == null || ids.length == 0) {
                return;
            }
            final String id = ids[0];
            ht.start();
            if (delayMs > 0) {
                new android.os.Handler(ht.getLooper()).postDelayed(new Runnable() {
                    @Override
                    public void run() {
                        openCam2(cm, id, p, ht);
                    }
                }, delayMs);
            } else {
                openCam2(cm, id, p, ht);
            }
        } catch (Throwable t) {
            note(p + "openCamera FAIL " + t.getClass().getName() + ": " + t.getMessage()
                    + cam2Reason(t));
            try {
                ht.quitSafely();
            } catch (Throwable ignored) {
            }
        }
    }

    private static String cam2Reason(Throwable t) {
        try {
            if (t instanceof android.hardware.camera2.CameraAccessException) {
                return " reason=" + ((android.hardware.camera2.CameraAccessException) t).getReason();
            }
        } catch (Throwable ignored) {
        }
        return "";
    }

    private static void openCam2(android.hardware.camera2.CameraManager cm, final String id,
                                 final String p, final android.os.HandlerThread ht) {
        try {
            note(p + "openCamera begin id=" + id);
            cm.openCamera(id, cam2Callback(p, ht), new android.os.Handler(ht.getLooper()));
        } catch (Throwable t) {
            Throwable root = t;
            while (root.getCause() != null && root.getCause() != root) {
                root = root.getCause();
            }
            note(p + "openCamera FAIL " + t.getClass().getName() + ": " + t.getMessage()
                    + cam2Reason(t) + " root=" + root.getClass().getName() + ": "
                    + root.getMessage());
            try {
                ht.quitSafely();
            } catch (Throwable ignored) {
            }
        }
    }

    private static android.hardware.camera2.CameraDevice.StateCallback cam2Callback(
            final String p, final android.os.HandlerThread ht) {
        return new android.hardware.camera2.CameraDevice.StateCallback() {
            @Override
            public void onOpened(android.hardware.camera2.CameraDevice camera) {
                note(p + "onOpened id=" + camera.getId());
                try {
                    camera.close();
                } catch (Throwable ignored) {
                }
                try {
                    ht.quitSafely();
                } catch (Throwable ignored) {
                }
            }

            @Override
            public void onDisconnected(android.hardware.camera2.CameraDevice camera) {
                note(p + "onDisconnected id=" + camera.getId());
                try {
                    camera.close();
                } catch (Throwable ignored) {
                }
                try {
                    ht.quitSafely();
                } catch (Throwable ignored) {
                }
            }

            @Override
            public void onError(android.hardware.camera2.CameraDevice camera, int error) {
                note(p + "onError id=" + (camera == null ? "null" : camera.getId())
                        + " code=" + error);
                try {
                    if (camera != null) {
                        camera.close();
                    }
                } catch (Throwable ignored) {
                }
                try {
                    ht.quitSafely();
                } catch (Throwable ignored) {
                }
            }
        };
    }

    private static String describeArgs(Object[] args) {
        if (args == null) {
            return "null";
        }
        StringBuilder sb = new StringBuilder("[");
        for (int i = 0; i < args.length; i++) {
            if (i > 0) {
                sb.append(", ");
            }
            Object a = args[i];
            if (a == null) {
                sb.append(i).append("=null");
                continue;
            }
            sb.append(i).append('=').append(a.getClass().getSimpleName());
            if (a instanceof Intent) {
                try {
                    sb.append("{flags=0x").append(Integer.toHexString(((Intent) a).getFlags()))
                            .append(" extras=").append(((Intent) a).getExtras()).append('}');
                } catch (Throwable t) {
                    sb.append("{?}");
                }
            } else if (a instanceof IBinder) {
                sb.append('@').append(Integer.toHexString(System.identityHashCode(a)));
            } else if (a instanceof Integer || a instanceof Boolean || a instanceof String) {
                sb.append('(').append(a).append(')');
            }
        }
        return sb.append(']').toString();
    }

    /** Activity.finishAffinity() 走 finishActivityAffinity，同样记录调用栈 */
    @ProxyMethod("finishActivityAffinity")
    public static class FinishActivityAffinity extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            noteFinishCaller("finishActivityAffinity");
            return method.invoke(who, args);
        }
    }

    /** finishSubActivity：部分 SDK 用它关闭由 startActivityForResult 拉起的子页面 */
    @ProxyMethod("finishSubActivity")
    public static class FinishSubActivity extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            noteFinishCaller("finishSubActivity");
            return method.invoke(who, args);
        }
    }

    /** 20261217: 记录应用侧调用 finish() 的 Java 调用栈，用于定位 jklive EnvUnsafeQuit 判定位置。 */
    public static void noteFinishCaller() {
        noteFinishCaller("finishActivity");
    }

    public static void noteFinishCaller(String via) {
        try {
            StackTraceElement[] st = Thread.currentThread().getStackTrace();
            StringBuilder sb = new StringBuilder("[ACT] finish caller(" + via + "):");
            int kept = 0;
            for (StackTraceElement e : st) {
                String cn = e.getClassName();
                if (cn.startsWith("java.lang.Thread")
                        || cn.startsWith("top.niunaijun.blackbox.fake.hook.")
                        || cn.startsWith("top.niunaijun.blackbox.fake.service.")
                        || cn.startsWith("java.lang.reflect.")
                        || cn.startsWith("$Proxy")) {
                    continue;
                }
                if (kept >= 20) {
                    sb.append(" ...");
                    break;
                }
                sb.append(' ').append(e.getClassName()).append('#').append(e.getMethodName())
                        .append(':').append(e.getLineNumber());
                kept++;
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note(sb.toString());
        } catch (Throwable ignored) {
        }
    }

    /**
     * 20261217l: 当前进程 ActivityClient 代理状态快照（写入 trace）。
     * 用于确认 guest 进程里代理到底装没装、是否被 framework 换回真实控制器。
     */
    public static void probe(String where) {
        try {
            Object ctl = null;
            String ctlErr = null;
            try {
                ctl = BRActivityClient.get().getActivityClientController();
            } catch (Throwable t) {
                ctlErr = String.valueOf(t);
            }
            String known = "?";
            try {
                Object instance = BRActivityClient.get().getInstance();
                Object singleton = BRActivityClient.get(instance).INTERFACE_SINGLETON();
                Object k = BRActivityClientActivityClientControllerSingleton.get(singleton)
                        .mKnownInstance();
                known = clsName(k);
            } catch (Throwable t) {
                known = "EX " + t;
            }
            IActivityClientProxy inst = sLast;
            boolean same = inst != null && ctl != null && inst.getProxyInvocation() == ctl;
            note("aclient probe[" + where + "] ctl=" + (ctlErr != null ? "ERR " + ctlErr : clsName(ctl))
                    + " isProxy=" + (ctl instanceof Proxy)
                    + " sameAsOurs=" + same
                    + " known=" + known
                    + " hasInst=" + (inst != null)
                    + " invoked=" + sInvokeCount.get()
                    + " black=" + top.niunaijun.blackbox.BlackBoxCore.get().isBlackProcess()
                    + " server=" + top.niunaijun.blackbox.BlackBoxCore.get().isServerProcess());
        } catch (Throwable t) {
            note("aclient probe[" + where + "] EX " + t);
        }
    }

    /**
     * 20261217l: 惰性兜底安装 —— 不依赖 HookManager.init() 是否执行到注册点，
     * 只要当前 controller 不是本类代理就直接装一次。
     */
    public static void ensureInstalled(String where) {
        try {
            Object cur = BRActivityClient.get().getActivityClientController();
            IActivityClientProxy inst = sLast;
            if (cur != null && inst != null && cur == inst.getProxyInvocation()) {
                return;
            }
            if (inst == null) {
                inst = new IActivityClientProxy(null);
            }
            inst.injectHook();
            note("aclient ensure[" + where + "] done");
        } catch (Throwable t) {
            note("aclient ensure[" + where + "] EX " + t);
        }
    }

    @ProxyMethod("activityResumed")
    public static class ActivityResumed extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            IBinder token = (IBinder) args[0];
            BActivityManager.get().onActivityResumed(token);
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("activityDestroyed")
    public static class ActivityDestroyed extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            IBinder token = (IBinder) args[0];
            BActivityManager.get().onActivityDestroyed(token);
            return method.invoke(who, args);
        }
    }

    
    @ProxyMethod("setTaskDescription")
    public static class SetTaskDescription extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            ActivityManager.TaskDescription td = (ActivityManager.TaskDescription) args[1];
            args[1] = TaskDescriptionCompat.fix(td);
            return method.invoke(who, args);
        }
    }
}
