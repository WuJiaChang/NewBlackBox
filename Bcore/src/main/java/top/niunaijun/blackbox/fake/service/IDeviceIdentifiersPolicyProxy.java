package top.niunaijun.blackbox.fake.service;


import java.lang.reflect.Method;

import black.android.os.BRIDeviceIdentifiersPolicyServiceStub;
import black.android.os.BRServiceManager;
import top.niunaijun.blackbox.BlackBoxCore;
import top.niunaijun.blackbox.fake.hook.BinderInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.Md5Utils;


public class IDeviceIdentifiersPolicyProxy extends BinderInvocationStub {

    public IDeviceIdentifiersPolicyProxy() {
        super(BRServiceManager.get().getService("device_identifiers"));
    }

    @Override
    protected Object getWho() {
        return BRIDeviceIdentifiersPolicyServiceStub.get().asInterface(BRServiceManager.get().getService("device_identifiers"));
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        replaceSystemService("device_identifiers");
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    @ProxyMethod("getSerialForPackage")
    public static class x extends MethodHook {
        // 20261231c: 默认透传真机 serial；置 true 可恢复按 userId 隔离
        private static final boolean DEV_FP_ISOLATE = false;

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (DEV_FP_ISOLATE) {
                String fake = top.niunaijun.blackbox.utils.DeviceFingerprint.serial();
                top.niunaijun.blackbox.core.CrashFileReporter.note("[FP] getSerialForPackage -> " + fake
                        + " uid=" + top.niunaijun.blackbox.utils.DeviceFingerprint.userId());
                return fake;
            }
            return method.invoke(who, args);
        }
    }
}
