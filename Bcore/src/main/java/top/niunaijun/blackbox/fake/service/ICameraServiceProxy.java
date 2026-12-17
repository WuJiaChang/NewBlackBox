package top.niunaijun.blackbox.fake.service;

import android.os.IBinder;
import android.os.Process;

import java.lang.reflect.Method;

import black.android.os.BRServiceManager;
import top.niunaijun.blackbox.fake.hook.BinderInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.Slog;

/**
 * 相机服务（media.camera）诊断代理：
 * 活体认证 SDK 打开相机走系统 CameraService（native，按宿主 UID 校验权限）。
 * 这里只做全量日志 + connect 失败原因抓取，不改行为。
 */
public class ICameraServiceProxy extends BinderInvocationStub {
    public static final String TAG = "ICameraServiceProxy";
    public static final String CAMERA_SERVICE = "media.camera";

    public ICameraServiceProxy() {
        super(BRServiceManager.get().getService(CAMERA_SERVICE));
    }

    @Override
    protected Object getWho() {
        try {
            IBinder b = BRServiceManager.get().getService(CAMERA_SERVICE);
            if (b == null) return null;
            for (String cls : new String[]{
                    "android.hardware.ICameraService$Stub",
                    "android.hardware.camera2.ICameraService$Stub"}) {
                try {
                    Class<?> stub = Class.forName(cls);
                    Method asInterface = stub.getMethod("asInterface", IBinder.class);
                    return asInterface.invoke(null, b);
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        replaceSystemService(CAMERA_SERVICE);
        top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] ICameraServiceProxy injected");
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        StringBuilder call = new StringBuilder("[CAM] call ")
                .append(method.getName())
                .append(" pid=").append(Process.myPid())
                .append(" uid=").append(Process.myUid())
                .append(" hostUid=").append(top.niunaijun.blackbox.BlackBoxCore.getHostUid())
                .append(" hostPkg=").append(top.niunaijun.blackbox.BlackBoxCore.getHostPkg())
                .append(" args=");
        if (args == null) {
            call.append("null");
        } else {
            call.append('[');
            for (int i = 0; i < args.length; i++) {
                if (i > 0) call.append(", ");
                call.append(i).append(':').append(describeArgument(args[i]));
            }
            call.append(']');
        }
        top.niunaijun.blackbox.core.CrashFileReporter.note(call.toString());
        try {
            return super.invoke(proxy, method, args);
        } catch (Throwable t) {
            Throwable root = t;
            while (root.getCause() != null && root.getCause() != root) root = root.getCause();
            top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] EX " + method.getName()
                    + " type=" + root.getClass().getName() + " message=" + safeMessage(root));
            throw t;
        }
    }

    private static String safeMessage(Throwable t) {
        String message = t.getMessage();
        if (message == null) return "";
        return message.length() > 240 ? message.substring(0, 240) : message;
    }

    private static String describeArgument(Object value) {
        if (value == null) return "null";
        if (value instanceof Number || value instanceof Boolean) return String.valueOf(value);
        if (value instanceof String) {
            String s = (String) value;
            return "String(" + (s.length() > 128 ? s.substring(0, 128) : s) + ")";
        }
        Class<?> type = value.getClass();
        if ("android.content.AttributionSource".equals(type.getName())) {
            return "AttributionSource{uid=" + readAttributionField(value, "getUid")
                    + ", package=" + readAttributionField(value, "getPackageName")
                    + ", tag=" + readAttributionField(value, "getAttributionTag") + "}";
        }
        return type.getName();
    }

    private static String readAttributionField(Object source, String methodName) {
        try {
            Object value = source.getClass().getMethod(methodName).invoke(source);
            return String.valueOf(value);
        } catch (Throwable ignored) {
            return "unavailable";
        }
    }

    @ProxyMethod("connect")
    public static class Connect extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] connect");
            try {
                return method.invoke(who, args);
            } catch (Throwable t) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] connect-EX " + t
                        + (t.getCause() != null ? " cause=" + t.getCause() : ""));
                throw t;
            }
        }
    }

    @ProxyMethod("getNumberOfCameras")
    public static class GetNumberOfCameras extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            try {
                Object r = method.invoke(who, args);
                top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] getNumberOfCameras -> " + r);
                return r;
            } catch (Throwable t) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] getNumberOfCameras-EX " + t);
                throw t;
            }
        }
    }
}
