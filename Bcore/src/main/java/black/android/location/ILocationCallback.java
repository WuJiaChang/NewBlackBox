package black.android.location;

import android.os.IBinder;
import android.os.IInterface;

import top.niunaijun.blackreflection.annotation.BClassName;
import top.niunaijun.blackreflection.annotation.BMethod;
import top.niunaijun.blackreflection.annotation.BStaticMethod;

@BClassName("android.location.ILocationCallback")
public interface ILocationCallback {
    @BMethod
    void onLocationResult(Object LocationResult0);

    @BClassName("android.location.ILocationCallback$Stub")
    interface Stub {
        @BStaticMethod
        IInterface asInterface(IBinder IBinder0);
    }
}
