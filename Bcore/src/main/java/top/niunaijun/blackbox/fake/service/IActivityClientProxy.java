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
     * 20261218b: SDK 以 CaptureErrorQuit 退出时（CameraHelper#startPreview:140 立即失败），
     * 旁路线程做一次 Camera1 open 自测，把系统真实反馈落 trace：
     *  - 抛 RuntimeException(Fail to connect to camera service)/SecurityException → 宿主 UID 被相机服务拒绝（权限）；
     *  - open OK → 相机服务与权限正常，问题在 SDK 自己的打开参数/时序。
     */
    private static void cameraSelfTest(String why) {
        try {
            int n = android.hardware.Camera.getNumberOfCameras();
            note("aclient camselftest count=" + n + " uid=" + android.os.Process.myUid()
                    + " pid=" + android.os.Process.myPid() + " why=" + why);
        } catch (Throwable t) {
            note("aclient camselftest count-EX " + t);
        }
        try {
            android.hardware.Camera c = android.hardware.Camera.open();
            note("aclient camselftest open OK " + c);
            try {
                c.release();
            } catch (Throwable ignored) {
            }
        } catch (Throwable t) {
            Throwable root = t;
            while (root.getCause() != null && root.getCause() != root) {
                root = root.getCause();
            }
            note("aclient camselftest open FAIL " + t.getClass().getName() + ": " + t.getMessage()
                    + " root=" + root.getClass().getName() + ": " + root.getMessage());
        }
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
