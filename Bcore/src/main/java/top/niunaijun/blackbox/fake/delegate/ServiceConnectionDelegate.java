package top.niunaijun.blackbox.fake.delegate;

import android.app.IServiceConnection;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;

import java.util.HashMap;
import java.util.Map;

import black.android.app.BRIServiceConnectionO;
import top.niunaijun.blackbox.utils.Slog;
import top.niunaijun.blackbox.utils.compat.BuildCompat;


/**
 * 双重身份的绑定代理：
 *
 * 1) IServiceConnection.Stub —— 替换传给 AMS 的连接对象（args[4]），在 Binder 层接管
 *    connected 报文（Android 15+ 的 4 参报文直接解析，绕开 Stub 方法派发的 AbstractMethodError）；
 *
 * 2) android.content.ServiceConnection —— BindServiceCommon 同时把 ServiceDispatcher.mConnection
 *    替换为本对象，框架 LoadedApk$ServiceDispatcher.doConnected 的最后一跳因此落在这里。
 *
 * Android 16/17 起 doConnected 调用的是新增的三参默认方法
 * onServiceConnected(ComponentName, IBinder, IBinderSession)。若本类没有实现
 * android.content.ServiceConnection，invoke-interface 直接抛
 * IncompatibleClassChangeError（真机实测：克隆 App 启动后首个 bindService 即闪退）。
 * 实现该接口后，三参默认方法自动转发到两参实现；再由本类显式以两参签名转发给应用
 * 原始 ServiceConnection —— 应用侧即使是旧式动态代理（Unity JNIBridge 一类）也只收到
 * 旧签名，规避 NoSuchMethodError。
 */
public class ServiceConnectionDelegate extends IServiceConnection.Stub implements ServiceConnection {
    private static final String TAG = "ServiceConnDelegate";
    /** framework IServiceConnection 的接口描述符，跨版本稳定。 */
    private static final String DESCRIPTOR = "android.app.IServiceConnection";

    private static final Map<IBinder, ServiceConnectionDelegate> sServiceConnectDelegate = new HashMap<>();
    private final IServiceConnection mConn;
    private final ComponentName mComponentName;
    /** 应用原始 ServiceConnection（在 mConnection 被换成本对象之前从 ServiceDispatcher 取出）。 */
    private volatile ServiceConnection mAppConn;

    private ServiceConnectionDelegate(IServiceConnection mConn, ComponentName targetComponent, ServiceConnection appConn) {
        this.mConn = mConn;
        this.mComponentName = targetComponent;
        this.mAppConn = appConn;
    }

    public static ServiceConnectionDelegate getDelegate(IBinder iBinder) {
        return sServiceConnectDelegate.get(iBinder);
    }

    public static IServiceConnection createProxy(IServiceConnection base, Intent intent, ServiceConnection appConn) {
        final IBinder iBinder = base.asBinder();
        ServiceConnectionDelegate delegate = sServiceConnectDelegate.get(iBinder);
        if (delegate == null) {
            try {
                iBinder.linkToDeath(new IBinder.DeathRecipient() {
                    @Override
                    public void binderDied() {
                        sServiceConnectDelegate.remove(iBinder);
                        iBinder.unlinkToDeath(this, 0);
                    }
                }, 0);
            } catch (RemoteException e) {
                e.printStackTrace();
            }
            delegate = new ServiceConnectionDelegate(base, intent.getComponent(), appConn);
            sServiceConnectDelegate.put(iBinder, delegate);
        } else if (delegate.mAppConn == null && appConn != null) {
            delegate.mAppConn = appConn;
        }
        return delegate;
    }

    @Override
    public void connected(ComponentName name, IBinder service) throws RemoteException {
        connected(name, service, false);
    }

    public void connected(ComponentName name, IBinder service, boolean dead) throws RemoteException {
        dispatchConnected(name, service, null, dead);
    }

    /**
     * 统一向前方（客户端真正的 ServiceConnection）转发。
     * Android 15+ 的 IServiceConnection 报文为 (name, service, IBinderSession, isDead)，
     * 直接按新格式重组报文 transact；旧系统仍走历史的 2/3 参数路径。
     */
    private void dispatchConnected(ComponentName name, IBinder service, IBinder session, boolean dead) throws RemoteException {
        if (BuildCompat.isVanillaIceCream()) {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                ComponentName outName = mComponentName != null ? mComponentName : name;
                if (outName != null) {
                    data.writeInt(1);
                    outName.writeToParcel(data, 0);
                } else {
                    data.writeInt(0);
                }
                data.writeStrongBinder(service);
                data.writeStrongBinder(session);
                data.writeInt(dead ? 1 : 0);
                mConn.asBinder().transact(IBinder.FIRST_CALL_TRANSACTION, data, reply, 0);
                reply.readException();
            } finally {
                data.recycle();
                reply.recycle();
            }
        } else if (BuildCompat.isOreo()) {
            BRIServiceConnectionO.get(mConn).connected(mComponentName, service, dead);
        } else {
            mConn.connected(name, service);
        }
    }

    /**
     * Android 15+（issue #60）：framework 的 IServiceConnection.Stub 会派发 4 参数
     * connected(ComponentName, IBinder, IBinderSession, boolean)，本类（编译期基于旧
     * 2 参数 AIDL）没有该方法，抛 AbstractMethodError —— 应用启动后绑定服务的瞬间闪退。
     * 这里直接接管 onTransact，新旧报文格式统一按 (name, service, [session], dead) 容错解析
     * （旧格式多读的字段返回 null/false），彻底绕开 framework Stub 的方法派发。
     */
    @Override
    public boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code >= IBinder.FIRST_CALL_TRANSACTION && code <= IBinder.FIRST_CALL_TRANSACTION + 2) {
            try {
                data.enforceInterface(DESCRIPTOR);
                ComponentName name = null;
                if (data.readInt() != 0) {
                    name = ComponentName.CREATOR.createFromParcel(data);
                }
                IBinder service = data.readStrongBinder();
                IBinder session = data.readStrongBinder();
                boolean dead = data.readInt() != 0;
                dispatchConnected(name, service, session, dead);
                if (reply != null) {
                    reply.writeNoException();
                }
                return true;
            } catch (Throwable t) {
                Slog.w(TAG, "transaction parse failed, fallback to super", t);
            }
        }
        try {
            return super.onTransact(code, data, reply, flags);
        } catch (AbstractMethodError e) {
            Slog.w(TAG, "IServiceConnection overload missing, swallowed", e);
            return true;
        }
    }

    // ------------------------------------------------------------------
    // android.content.ServiceConnection —— doConnected 的最后一跳。
    // 统一取 mComponentName 作为回调组件名（虚拟服务的真实组件），并显式按旧签名
    // 转发给应用原始连接。
    // ------------------------------------------------------------------

    private ComponentName outName(ComponentName name) {
        return mComponentName != null ? mComponentName : name;
    }

    @Override
    public void onServiceConnected(ComponentName name, IBinder service) {
        ServiceConnection app = mAppConn;
        ComponentName out = outName(name);
        Slog.w(TAG, "onServiceConnected -> " + out + ", appConn="
                + (app != null ? app.getClass().getName() : "null"));
        if (app != null) {
            try {
                app.onServiceConnected(out, service);
            } catch (Throwable t) {
                Slog.w(TAG, "app onServiceConnected threw", t);
            }
        }
    }

    @Override
    public void onServiceDisconnected(ComponentName name) {
        ServiceConnection app = mAppConn;
        ComponentName out = outName(name);
        Slog.w(TAG, "onServiceDisconnected -> " + out);
        if (app != null) {
            try {
                app.onServiceDisconnected(out);
            } catch (Throwable t) {
                Slog.w(TAG, "app onServiceDisconnected threw", t);
            }
        }
    }

    @Override
    public void onBindingDied(ComponentName name) {
        ServiceConnection app = mAppConn;
        ComponentName out = outName(name);
        Slog.w(TAG, "onBindingDied -> " + out);
        if (app != null) {
            try {
                app.onBindingDied(out);
            } catch (Throwable t) {
                Slog.w(TAG, "app onBindingDied threw", t);
            }
        }
    }

    @Override
    public void onNullBinding(ComponentName name) {
        ServiceConnection app = mAppConn;
        ComponentName out = outName(name);
        Slog.w(TAG, "onNullBinding -> " + out);
        if (app != null) {
            try {
                app.onNullBinding(out);
            } catch (Throwable t) {
                Slog.w(TAG, "app onNullBinding threw", t);
            }
        }
    }
}
