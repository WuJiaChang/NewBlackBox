package top.niunaijun.blackbox.fake.service;

import android.content.Context;
import android.location.Location;
import android.location.LocationManager;
import android.os.IBinder;
import android.os.IInterface;
import android.util.Log;

import java.lang.reflect.Method;
import java.util.Arrays;
import java.util.Objects;

import black.android.location.BRILocationListener;
import black.android.location.BRILocationManagerStub;
import black.android.location.provider.BRProviderProperties;
import black.android.location.provider.ProviderProperties;
import black.android.os.BRServiceManager;
import top.niunaijun.blackbox.app.BActivityThread;
import top.niunaijun.blackbox.entity.location.BLocation;
import top.niunaijun.blackbox.fake.frameworks.BLocationManager;
import top.niunaijun.blackbox.fake.hook.BinderInvocationStub;
import top.niunaijun.blackbox.fake.hook.MethodHook;
import top.niunaijun.blackbox.fake.hook.ProxyMethod;
import top.niunaijun.blackbox.utils.MethodParameterUtils;


public class ILocationManagerProxy extends BinderInvocationStub {
    public static final String TAG = "ILocationManagerProxy";

    public ILocationManagerProxy() {
        super(BRServiceManager.get().getService(Context.LOCATION_SERVICE));
    }

    @Override
    protected Object getWho() {
        return BRILocationManagerStub.get().asInterface(BRServiceManager.get().getService(Context.LOCATION_SERVICE));
    }

    @Override
    protected void inject(Object baseInvocation, Object proxyInvocation) {
        replaceSystemService(Context.LOCATION_SERVICE);
    }

    @Override
    public boolean isBadEnv() {
        return false;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {

        MethodParameterUtils.replaceFirstAppPkg(args);
        // 全量诊断：所有未被 @ProxyMethod 拦截的 ILocationManager 调用都写进 trace
        top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] call " + method.getName());
        
        
        String packageName = BActivityThread.getAppPackageName();
        if (packageName != null && packageName.equals("com.google.android.gms")) {
            
            if (method.getName().equals("getLastLocation") || 
                method.getName().equals("getLastKnownLocation") ||
                method.getName().equals("requestLocationUpdates")) {
                Log.w(TAG, "Blocking location request from Google Play Services to prevent crash");
                return null;
            }
        }
        
        return super.invoke(proxy, method, args);
    }

    @ProxyMethod("getCurrentLocation")
    public static class GetCurrentLocation extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] getCurrentLocation fake=" + BLocationManager.isFakeLocationEnable());
            if (BLocationManager.isFakeLocationEnable()) {
                BLocation fake = BLocationManager.get().getLocation(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                if (fake != null) {
                    Location loc = fake.convert2SystemLocation();
                    for (Object a : args) {
                        if (a instanceof IInterface) {
                            try {
                                Class<?> lrClass = Class.forName("android.location.LocationResult");
                                java.lang.reflect.Method create = lrClass.getDeclaredMethod("create", java.util.List.class);
                                Object locationResult = create.invoke(null, java.util.Collections.singletonList(loc));
                                java.lang.reflect.Method deliver = a.getClass().getMethod("onLocationResult", lrClass);
                                deliver.invoke(a, locationResult);
                                Log.w(TAG, "getCurrentLocation: delivered fake fix");
                                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] getCurrentLocation delivered ok");
                            } catch (Throwable t) {
                                Log.w(TAG, "getCurrentLocation: delivery failed, swallow to avoid system reject: " + t);
                                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] getCurrentLocation DELIVER-FAIL: " + t);
                            }
                            return null;
                        }
                    }
                }
            }
            // 不放行真实调用：系统会按虚拟 UID 拒绝并弹"未授权该应用定位权限"
            return null;
        }
    }

    @ProxyMethod("isLocationEnabled")
    public static class IsLocationEnabled extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                return true;
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("isProviderEnabled")
    public static class IsProviderEnabled extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            String provider = (String) args[0];
            if (BLocationManager.isFakeLocationEnable()) {
                return LocationManager.GPS_PROVIDER.equals(provider)
                        || LocationManager.NETWORK_PROVIDER.equals(provider);
            }
            return method.invoke(who, args);
        }
    }

    // Android 高版本真名：addGnssMeasurementsListener（客体 5 次调用全落到真系统了）
    @ProxyMethod("addGnssMeasurementsListener")
    public static class AddGnssMeasurementsListener extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] addGnssMeasurementsListener stubbed");
            return 0;
        }
    }

    @ProxyMethod("removeGnssMeasurementsListener")
    public static class RemoveGnssMeasurementsListener extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return 0;
        }
    }

    @ProxyMethod("unregisterGnssStatusCallback")
    public static class UnregisterGnssStatusCallback extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return 0;
        }
    }

    @ProxyMethod("removeNmeaListener")
    public static class RemoveNmeaListener extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return 0;
        }
    }

    @ProxyMethod("isLocationEnabledForUser")
    public static class IsLocationEnabledForUser extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] isLocationEnabledForUser -> true (fake)");
                return true;
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("registerGnssMeasurementsCallback")
    public static class RegisterGnssMeasurementsCallback extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return true; // 登记成功但不给数据，避免走真实系统
        }
    }

    @ProxyMethod("addNmeaListener")
    public static class AddNmeaListener extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return true;
        }
    }

    @ProxyMethod("registerGnssStatusCallback")
    public static class RegisterGnssStatusCallback extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            
            return true;
        }
    }

    @ProxyMethod("getLastLocation")
    public static class GetLastLocation extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                BLocation fake = BLocationManager.get().getLocation(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                if (fake != null) {
                    return fake.convert2SystemLocation();
                }
            }
            
            
            try {
                return method.invoke(who, args);
            } catch (Exception e) {
                if (e.getCause() instanceof SecurityException) {
                    Log.w(TAG, "Location permission denied, returning null for getLastLocation");
                    return null;
                }
                throw e;
            }
        }
    }

    @ProxyMethod("getLastKnownLocation")
    public static class GetLastKnownLocation extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] getLastKnownLocation fake=" + BLocationManager.isFakeLocationEnable());
            if (BLocationManager.isFakeLocationEnable()) {
                BLocation fake = BLocationManager.get().getLocation(BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                if (fake != null) {
                    return fake.convert2SystemLocation();
                }
            }
            
            
            try {
                return method.invoke(who, args);
            } catch (Exception e) {
                if (e.getCause() instanceof SecurityException) {
                    Log.w(TAG, "Location permission denied, returning null for getLastKnownLocation");
                    return null;
                }
                throw e;
            }
        }
    }

    @ProxyMethod("requestLocationUpdates")
    public static class RequestLocationUpdates extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] requestLocationUpdates fake=" + BLocationManager.isFakeLocationEnable());
            if (BLocationManager.isFakeLocationEnable()) {
                if (args[1] instanceof IInterface) {
                    IInterface listener = (IInterface) args[1];
                    BLocationManager.get().requestLocationUpdates(listener.asBinder());
                    return 0;
                }
            }
            
            
            try {
                return method.invoke(who, args);
            } catch (Exception e) {
                if (e.getCause() instanceof SecurityException) {
                    Log.w(TAG, "Location permission denied for requestLocationUpdates, returning 0");
                    return 0;
                }
                throw e;
            }
        }
    }

    // 曾经被转发给真系统的 listener（fake=false 期间注册的）—— 真系统会一直给它发真实 GPS
    private static final java.util.Set<IBinder> sRealListeners =
            java.util.Collections.synchronizedSet(new java.util.HashSet<IBinder>());

    /** 对真系统注销一个 listener。返回 true=调用未抛异常。 */
    private static boolean realUnregister(Object who, IInterface listener) {
        if (who == null || listener == null) {
            return false;
        }
        boolean ok = false;
        try {
            for (Method m : who.getClass().getMethods()) {
                if ("unregisterLocationListener".equals(m.getName()) && m.getParameterCount() == 1) {
                    try {
                        m.setAccessible(true);
                    } catch (Throwable ignored) {
                    }
                    try {
                        m.invoke(who, listener);
                        ok = true;
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] real-unregister-EX " + t);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return ok;
    }

    /** fake=true 时：把之前泄漏进真系统的所有 listener 全部注销（真系统会持续给它们发真实 GPS）。 */
    private static int sweepLeakedRealListeners(Object who) {
        int n = 0;
        try {
            java.util.Map<IBinder, IInterface> copy;
            synchronized (sRealIfaces) {
                copy = new java.util.HashMap<>(sRealIfaces);
                sRealIfaces.clear();
                sRealListeners.clear();
            }
            for (java.util.Map.Entry<IBinder, IInterface> en : copy.entrySet()) {
                try {
                    if (realUnregister(who, en.getValue())) {
                        n++;
                    }
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable ignored) {
        }
        if (n > 0) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] sweep real registrations cleaned=" + n);
        }
        return n;
    }

    // 当初 fake=false 转发给真系统的 listener 接口对象（注销时必须传回同一个 IInterface）
    private static final java.util.Map<IBinder, IInterface> sRealIfaces =
            java.util.Collections.synchronizedMap(new java.util.HashMap<IBinder, IInterface>());

    // Android 高版本 binder 真名：requestLocationUpdates -> registerLocationListener
    @ProxyMethod("registerLocationListener")
    public static class RegisterLocationListener extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] registerLocationListener fake=" + BLocationManager.isFakeLocationEnable());
            if (BLocationManager.isFakeLocationEnable()) {
                for (Object a : args) {
                    if (a instanceof IInterface) {
                        IInterface li = (IInterface) a;
                        // fake=true = 我们是唯一位置来源：之前 fake=false 期泄漏进真系统的 listener
                        // 会持续收到真实 GPS（定位页来回跳的根因）→ 全部注销
                        try {
                            sweepLeakedRealListeners(who);
                        } catch (Throwable ignored) {
                        }
                        BLocationManager.get().requestLocationUpdates(li.asBinder());
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] mock-routed registerLocationListener");
                        // 客体进程内直投（不跨 binder / 不走 hiddenapi 反射）—— 主投递通道
                        startLocalPump(li);
                        return 0;
                    }
                }
            }
            try {
                Object r = method.invoke(who, args);
                for (Object a : args) {
                    if (a instanceof IInterface) {
                        sRealListeners.add(((IInterface) a).asBinder());
                        sRealIfaces.put(((IInterface) a).asBinder(), (IInterface) a);
                    }
                }
                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] real-registered (fake=false)");
                return r;
            } catch (Exception e) {
                if (e.getCause() instanceof SecurityException) {
                    Log.w(TAG, "registerLocationListener permission denied, returning 0");
                    return 0;
                }
                throw e;
            }
        }
    }

    @ProxyMethod("unregisterLocationListener")
    public static class UnregisterLocationListener extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            for (Object a : args) {
                if (a instanceof IInterface) {
                    IBinder b = ((IInterface) a).asBinder();
                    // 一律转发真系统：fake=false 期间注册进真系统的 listener 若不转发注销，
                    // 会永远持续收到真实 GPS → 定位在真实/虚拟之间来回跳
                    boolean fwd = false;
                    try {
                        method.invoke(who, args);
                        fwd = true;
                    } catch (Throwable ignored) {
                    }
                    sRealListeners.remove(b);
                    sRealIfaces.remove(b);
                    sPumps.remove(b);
                    BLocationManager.get().removeUpdates(b);
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] unregister forwarded=" + fwd + " +cleaned");
                    return 0;
                }
            }
            return method.invoke(who, args);
        }
    }

    // ------------------------------------------------------------------
    // 客体进程内直投：监听器对象就在本进程，直接反射调它的 onLocationChanged，
    // 绕开「守护进程跨 binder 调回 + hiddenapi 限制 + BlackReflection 吞异常」三重坑。
    // ------------------------------------------------------------------
    private static final java.util.Map<IBinder, Boolean> sPumps =
            java.util.Collections.synchronizedMap(new java.util.HashMap<IBinder, Boolean>());

    static void startLocalPump(final IInterface listener) {
        try {
            final IBinder binder = listener.asBinder();
            synchronized (sPumps) {
                if (sPumps.containsKey(binder)) {
                    return;
                }
                sPumps.put(binder, Boolean.TRUE);
            }
            Thread t = new Thread(() -> {
                Location last = null;
                long lastT = 0;
                int iter = 0;
                boolean logged = false;
                try {
                    while (binder.pingBinder() && sPumps.containsKey(binder) && iter < 7200) {
                        try {
                            if (!logged) {
                                logged = true;
                                dumpListenerMethods(listener);
                            }
                            BLocation fake = BLocationManager.get().getLocation(
                                    BActivityThread.getUserId(), BActivityThread.getAppPackageName());
                            if (fake != null) {
                                Location loc = fake.convert2SystemLocation();
                                boolean changed = last == null
                                        || loc.getLatitude() != last.getLatitude()
                                        || loc.getLongitude() != last.getLongitude()
                                        || (System.currentTimeMillis() - lastT) > 3000;
                                if (changed) {
                                    // 投递到主线程（LocationListener 常假定 main looper）
                                    final Location floc = loc;
                                    final int fit = iter;
                                    new android.os.Handler(android.os.Looper.getMainLooper()).post(() -> {
                                        boolean ok = directDeliver(listener, floc);
                                        top.niunaijun.blackbox.core.CrashFileReporter.note(
                                                "[LOC] pump-deliver ok=" + ok + " iter=" + fit
                                                        + " loc=" + floc.getLatitude() + "," + floc.getLongitude());
                                    });
                                    last = loc;
                                    lastT = System.currentTimeMillis();
                                }
                            }
                        } catch (Throwable ex) {
                            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] pump-EX " + ex);
                        }
                        iter++;
                        try {
                            Thread.sleep(1000);
                        } catch (InterruptedException ie) {
                            break;
                        }
                    }
                } catch (Throwable ex) {
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] pump-EX2 " + ex);
                } finally {
                    sPumps.remove(binder);
                }
            }, "bb-loc-pump");
            t.setDaemon(true);
            t.start();
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] pump-start-EX " + t);
        }
    }

    private static void dumpListenerMethods(IInterface listener) {
        try {
            StringBuilder sb = new StringBuilder();
            for (Method m : listener.getClass().getMethods()) {
                if (m.getName().toLowerCase().contains("location")) {
                    sb.append(m.getName()).append("(");
                    for (Class<?> c : m.getParameterTypes()) {
                        sb.append(c.getSimpleName()).append(",");
                    }
                    sb.append(") ");
                }
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note(
                    "[LOC] pump-methods " + listener.getClass().getName() + " :: " + sb);
        } catch (Throwable ignored) {
        }
    }

    private static boolean directDeliver(IInterface listener, Location loc) {
        for (Method m : listener.getClass().getMethods()) {
            if (!"onLocationChanged".equals(m.getName())) {
                continue;
            }
            Class<?>[] ps = m.getParameterTypes();
            try {
                m.setAccessible(true);
                // Android 17 真签名：onLocationChanged(List<Location>, IRemoteCallback)
                if (ps.length == 2 && java.util.List.class.isAssignableFrom(ps[0])) {
                    m.invoke(listener, java.util.Collections.singletonList(loc), null);
                    return true;
                }
                if (ps.length == 1 && ps[0] == Location.class) {
                    m.invoke(listener, loc);
                    return true;
                }
                if (ps.length == 1 && java.util.List.class.isAssignableFrom(ps[0])) {
                    m.invoke(listener, java.util.Collections.singletonList(loc));
                    return true;
                }
                if (ps.length == 2 && ps[0] == Location.class) {
                    m.invoke(listener, loc, null);
                    return true;
                }
            } catch (Throwable t) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] direct-invoke-EX " + m + " :: " + t);
            }
        }
        return false;
    }

    @ProxyMethod("isProviderEnabledForUser")
    public static class IsProviderEnabledForUser extends MethodHook {
        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[LOC] isProviderEnabledForUser -> true (fake)");
                return true;
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("removeUpdates")
    public static class RemoveUpdates extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (args[0] instanceof IInterface) {
                IInterface listener = (IInterface) args[0];
                BLocationManager.get().removeUpdates(listener.asBinder());
                return 0;
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getProviderProperties")
    public static class GetProviderProperties extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            Object providerProperties = method.invoke(who, args);
            if (BLocationManager.isFakeLocationEnable() && providerProperties != null) {
                BRProviderProperties.get(providerProperties)._set_mHasNetworkRequirement(false);
                if (BLocationManager.get().getCell(BActivityThread.getUserId(), BActivityThread.getAppPackageName()) == null) {
                    BRProviderProperties.get(providerProperties)._set_mHasCellRequirement(false);
                }
                return providerProperties; // 返回修改后的对象（原实现二次 invoke 丢了修改）
            }
            return providerProperties;
        }
    }

    @ProxyMethod("removeGpsStatusListener")
    public static class RemoveGpsStatusListener extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            
            return 0;
        }
    }

    @ProxyMethod("getBestProvider")
    public static class GetBestProvider extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            if (BLocationManager.isFakeLocationEnable()) {
                return LocationManager.GPS_PROVIDER;
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("getAllProviders")
    public static class GetAllProviders extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return Arrays.asList(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER);
        }
    }

    @ProxyMethod("isProviderEnabledForUser")
    public static class isProviderEnabledForUser extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            String provider = (String) args[0];
            if (BLocationManager.isFakeLocationEnable()) {
                // 虚拟定位开启时 GPS/network 都报可用，否则室内地图 SDK 判定定位关闭
                return LocationManager.GPS_PROVIDER.equals(provider)
                        || LocationManager.NETWORK_PROVIDER.equals(provider);
            }
            return method.invoke(who, args);
        }
    }

    @ProxyMethod("setExtraLocationControllerPackageEnabled")
    public static class setExtraLocationControllerPackageEnabled extends MethodHook {

        @Override
        protected Object hook(Object who, Method method, Object[] args) throws Throwable {
            return 0;
        }
    }
}
