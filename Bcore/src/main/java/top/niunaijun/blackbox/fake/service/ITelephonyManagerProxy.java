package top.niunaijun.blackbox.fake.service;

import android.content.Context;
import android.os.IBinder;
import android.telephony.TelephonyManager;
import android.util.Log;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.List;

import black.android.os.BRServiceManager;
import black.com.android.internal.telephony.BRITelephonyStub;
import top.niunaijun.blackbox.BlackBoxCore;
import top.niunaijun.blackbox.app.BActivityThread;
import top.niunaijun.blackbox.entity.location.BCell;
import top.niunaijun.blackbox.fake.frameworks.BLocationManager;
import top.niunaijun.blackbox.fake.hook.BinderInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.Md5Utils;


public class ITelephonyManagerProxy extends BinderInvocationStub {
    public static final String TAG = "ITelephonyManagerProxy";

    public ITelephonyManagerProxy() {
        super(BRServiceManager.get().getService(Context.TELEPHONY_SERVICE));
    }

    @Override
    protected Object getWho() {
        IBinder telephony = BRServiceManager.get().getService(Context.TELEPHONY_SERVICE);
        return BRITelephonyStub.get().asInterface(telephony);
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        replaceSystemService(Context.TELEPHONY_SERVICE);
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    /** 20261231: 按 userId 派生格式合法的稳定伪值（IMEI 15位数字+Luhn、MEID 14位hex、
     *  IMSI 46000 开头15位数字，三者互不相同），避免真实硬件 ID 被服务端关联；
     *  如需回退到透传真值，把 DEV_FP_ISOLATE 置 false 即可。 */
    private static final boolean DEV_FP_ISOLATE = false;

    private static Object realIdentityOrFallback(Method method, Object who, Object[] args, String what) {
        if (DEV_FP_ISOLATE) {
            String fake = null;
            if ("getDeviceId".equals(what) || "getDeviceIdWithFeature".equals(what) || "getImei".equals(what)) {
                fake = top.niunaijun.blackbox.utils.DeviceFingerprint.imei();
            } else if ("getMeid".equals(what)) {
                fake = top.niunaijun.blackbox.utils.DeviceFingerprint.meid();
            } else if ("getSubscriberId".equals(what)) {
                fake = top.niunaijun.blackbox.utils.DeviceFingerprint.imsi();
            }
            if (fake != null) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[FP] " + what + " -> " + fake
                        + " uid=" + top.niunaijun.blackbox.utils.DeviceFingerprint.userId());
                return fake;
            }
        }
        try {
            Object result = method.invoke(who, args);
            if (result != null) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[ID] " + what + " real");
                return result;
            }
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ID] " + what + " real-EX: " + t);
        }
        top.niunaijun.blackbox.core.CrashFileReporter.note("[ID] " + what + " fallback-md5");
        return Md5Utils.md5(BlackBoxCore.getHostPkg());
    }

    @ProxyMethod("getDeviceId")
    public static class GetDeviceId extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return realIdentityOrFallback(method, who, args, "getDeviceId");
        }
    }

    @ProxyMethod("getImeiForSlot")
    public static class getImeiForSlot extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return realIdentityOrFallback(method, who, args, "getImei");
        }
    }

    @ProxyMethod("getMeidForSlot")
    public static class GetMeidForSlot extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return realIdentityOrFallback(method, who, args, "getMeid");
        }
    }

    @ProxyMethod("isUserDataEnabled")
    public static class IsUserDataEnabled extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return true;
        }
    }


    @ProxyMethod("getLine1NumberForDisplay")
    public static class getLine1NumberForDisplay extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            // 手机号是移动系企业 App 业务接口的常用签名原料，透传真值
            try {
                Object result = method.invoke(who, args);
                top.niunaijun.blackbox.core.CrashFileReporter.note("[ID] getLine1Number real=" + (result != null));
                return result;
            } catch (Throwable t) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[ID] getLine1Number EX: " + t);
                return null;
            }
        }
    }

    @ProxyMethod("getSubscriberId")
    public static class GetSubscriberId extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return realIdentityOrFallback(method, who, args, "getSubscriberId");
        }
    }

    @ProxyMethod("getDeviceIdWithFeature")
    public static class GetDeviceIdWithFeature extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return realIdentityOrFallback(method, who, args, "getDeviceIdWithFeature");
        }
    }

    @ProxyMethod("getCellLocation")
    public static class GetCellLocation extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            Log.d(TAG, "getCellLocation");
            if (BLocationManager.isFakeLocationEnable()) {
                BCell cell = BLocationManager.get().getCell(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                if (cell != null) {
                    
                    return null;
                }
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getAllCellInfo")
    public static class GetAllCellInfo extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                List<BCell> cell = BLocationManager.get().getAllCell(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                
                return cell;
            }
            try {
                return method.invoke(who, args);
            } catch (Throwable e) {
                return null;
            }
        }
    }

    @ProxyMethod("getNetworkOperator")
    public static class GetNetworkOperator extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            Log.d(TAG, "getNetworkOperator");
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getNetworkTypeForSubscriber")
    public static class GetNetworkTypeForSubscriber extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            try {
                return method.invoke(who, args);
            } catch (Throwable e) {
                return 0;
            }
        }
    }

    @ProxyMethod("getNeighboringCellInfo")
    public static class GetNeighboringCellInfo extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            Log.d(TAG, "getNeighboringCellInfo");
            if (BLocationManager.isFakeLocationEnable()) {
                List<BCell> cell = BLocationManager.get().getNeighboringCell(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                
                return null;
            }
            return method.invoke(who, args);
        }
    }
}
