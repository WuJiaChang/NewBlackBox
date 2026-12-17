package top.niunaijun.blackbox.fake.service;

import android.app.ActivityManager;
import android.os.IBinder;

import java.lang.reflect.Method;

import black.android.app.BRActivityClient;
import black.android.app.BRActivityClientActivityClientControllerSingleton;
import black.android.util.BRSingleton;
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

    @Override
    protected Object getWho() {
        if (who != null) {
            return who;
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
        BRSingleton.get(singleton)._set_mInstance(proxyInvocation);
        try {
            BRActivityClientActivityClientControllerSingleton.get(singleton)
                    ._set_mKnownInstance(proxyInvocation);
        } catch (Throwable ignored) {
        }
    }

    @Override
    public boolean isBadEnv() {
        return false;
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
            noteFinishCaller();
            return method.invoke(who, args);
        }
    }

    /** 20261217: 记录应用侧调用 finish() 的 Java 调用栈，用于定位 jklive EnvUnsafeQuit 判定位置。 */
    public static void noteFinishCaller() {
        try {
            StackTraceElement[] st = Thread.currentThread().getStackTrace();
            StringBuilder sb = new StringBuilder("[ACT] finish caller:");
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
