package top.niunaijun.blackbox.fake.service;

import android.app.ActivityManager;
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

    public IActivityClientProxy(Object who) {
        this.who = who;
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
