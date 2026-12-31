package top.niunaijun.blackbox.fake.service;

import android.content.pm.PackageManager;
import android.os.IBinder;

import java.lang.reflect.Method;

import black.android.os.BRServiceManager;
import top.niunaijun.blackbox.fake.hook.BinderInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.Slog;

/**
 * Android 11+ 的权限检查主通道是 PermissionManager（"permissionmgr" 服务），
 * Context.checkSelfPermission / checkCallingOrSelfPermission 最终都落在这里。
 * 客体包的权限授权表在容器内是空的 → 一律回 DENIED →
 *   1) WebView.setBlockNetworkLoads(false) 抛 "missing INTERNET permission"（网络全灭）
 *   2) 定位权限检查失败（"没有定位权限"）
 * 这里把 manifest 里声明过的普通权限族直接放行，还原直装语义。
 */
public class IPermissionManagerProxy extends BinderInvocationStub {

    private static final String[] SERVICE_NAMES = {"permissionmgr", "permission", "permissions"};
    private static final String[] STUB_CLASSES = {
            "android.permission.IPermissionManager$Stub",
            "android.os.IPermissionManager$Stub",
            "com.android.internal.permission.IPermissionManager$Stub"
    };

    private static Object sService;

    public IPermissionManagerProxy() {
        super(resolveBinder());
    }

    private static IBinder resolveBinder() {
        for (String name : SERVICE_NAMES) {
            try {
                IBinder b = BRServiceManager.get().getService(name);
                if (b != null) {
                    return b;
                }
            } catch (Throwable ignored) {
            }
        }
        return null;
    }

    private static Object asService(IBinder binder) {
        if (binder == null) {
            return null;
        }
        for (String cls : STUB_CLASSES) {
            try {
                Class<?> stub = Class.forName(cls);
                Method asInterface = stub.getMethod("asInterface", IBinder.class);
                return asInterface.invoke(null, binder);
            } catch (Throwable ignored) {
            }
        }
        return null;
    }

    @Override
    protected Object getWho() {
        if (sService == null) {
            sService = asService(resolveBinder());
        }
        return sService;
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        replaceSystemService("permissionmgr");
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        try {
            StringBuilder sb = new StringBuilder("[PERM] mgr* ").append(method.getName()).append("(");
            if (args != null) {
                for (Object a : args) {
                    String t = String.valueOf(a);
                    sb.append(t.length() > 60 ? t.substring(0, 60) : t).append(",");
                }
            }
            sb.append(")");
            top.niunaijun.blackbox.core.CrashFileReporter.note(sb.toString());
        } catch (Throwable ignored) {
        }
        // 宽网：任何 check* 方法，只要参数里出现权限族字符串就放行
        try {
            String mn = method.getName();
            if (mn.contains("check") || mn.contains("Check")) {
                if (findPermArg(args) != null && isGrantedFamily(findPermArg(args))) {
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[PERM] mgr* GRANT " + mn + " " + findPermArg(args));
                    return PackageManager.PERMISSION_GRANTED;
                }
            }
        } catch (Throwable ignored) {
        }
        return super.invoke(proxy, method, args);
    }

    static boolean isGrantedFamily(String permission) {
        if (permission == null) {
            return false;
        }
        return IPackageManagerProxy.isNetworkPermission(permission)
                || permission.equals(android.Manifest.permission.ACCESS_FINE_LOCATION)
                || permission.equals(android.Manifest.permission.ACCESS_COARSE_LOCATION)
                || permission.equals(android.Manifest.permission.ACCESS_BACKGROUND_LOCATION)
                || permission.equals(android.Manifest.permission.ACTIVITY_RECOGNITION)
                || permission.equals("android.permission.ACCESS_LOCATION_EXTRA_COMMANDS")
                || permission.equals(android.Manifest.permission.RECORD_AUDIO)
                || permission.equals(android.Manifest.permission.CAMERA)
                || permission.equals("android.permission.CAMERA_OPEN_CLOSE_LISTENER")
                || permission.equals(android.Manifest.permission.READ_EXTERNAL_STORAGE)
                || permission.equals(android.Manifest.permission.WRITE_EXTERNAL_STORAGE)
                || permission.equals(android.Manifest.permission.READ_MEDIA_IMAGES)
                || permission.equals(android.Manifest.permission.READ_MEDIA_VIDEO)
                || permission.equals(android.Manifest.permission.READ_MEDIA_AUDIO)
                || permission.equals(android.Manifest.permission.POST_NOTIFICATIONS)
                || permission.equals(android.Manifest.permission.READ_PHONE_STATE)
                || permission.equals(android.Manifest.permission.ACCESS_BACKGROUND_LOCATION);
    }

    private static String findPermArg(Object[] args) {
        if (args == null) {
            return null;
        }
        for (Object a : args) {
            if (a instanceof String) {
                String s = (String) a;
                if (s.startsWith("android.permission.") || s.startsWith("com.android.")) {
                    return s;
                }
            }
        }
        // 兜底：任意命中国内名单的字符串参数
        for (Object a : args) {
            if (a instanceof String && isGrantedFamily((String) a)) {
                return (String) a;
            }
        }
        return args.length > 0 ? String.valueOf(args[0]) : null;
    }

    private static Object handle(String tag, Object who, Method method, Object[] args) throws Throwable {
        String perm = findPermArg(args);
        if (perm != null && isGrantedFamily(perm)) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[PERM] mgr." + tag + " GRANT " + perm);
            return PackageManager.PERMISSION_GRANTED;
        }
        Object r = method.invoke(who, args);
        top.niunaijun.blackbox.core.CrashFileReporter.note("[PERM] mgr." + tag + " " + perm + " -> " + r);
        return r;
    }

    @ProxyMethod("checkPermission")
    public static class CheckPermission extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return handle("checkPermission", who, method, args);
        }
    }

    @ProxyMethod("checkPermissionForDataDelivery")
    public static class CheckPermissionForDataDelivery extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return handle("checkPermissionForDataDelivery", who, method, args);
        }
    }

    @ProxyMethod("checkPermissionForPreflight")
    public static class CheckPermissionForPreflight extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return handle("checkPermissionForPreflight", who, method, args);
        }
    }

    @ProxyMethod("checkUidPermission")
    public static class CheckUidPermission extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return handle("checkUidPermission", who, method, args);
        }
    }

    @ProxyMethod("checkDevicePermission")
    public static class CheckDevicePermission extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return handle("checkDevicePermission", who, method, args);
        }
    }
}
