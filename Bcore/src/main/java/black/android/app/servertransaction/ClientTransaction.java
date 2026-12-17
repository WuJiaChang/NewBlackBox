package black.android.app.servertransaction;

import android.os.IBinder;

import java.util.List;

import top.niunaijun.blackreflection.annotation.BClassName;
import top.niunaijun.blackreflection.annotation.BField;

@BClassName("android.app.servertransaction.ClientTransaction")
public interface ClientTransaction {
    @BField
    List<Object> mActivityCallbacks();

    /**
     * Android 16+ 起事务项的正式列表（mActivityCallbacks 已废弃且可能不存在）。
     * LaunchActivityItem 等项均在其中，两个列表持有同一批对象引用。
     */
    @BField
    List<Object> mTransactionItems();

    @BField
    IBinder mActivityToken();

    @BField
    Object mLifecycleStateRequest();
}
