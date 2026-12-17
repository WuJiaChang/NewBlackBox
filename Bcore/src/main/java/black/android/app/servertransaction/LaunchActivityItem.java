package black.android.app.servertransaction;

import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.os.IBinder;

import top.niunaijun.blackreflection.annotation.BClassName;
import top.niunaijun.blackreflection.annotation.BField;

@BClassName("android.app.servertransaction.LaunchActivityItem")
public interface LaunchActivityItem {
    @BField
    ActivityInfo mInfo();

    @BField
    Intent mIntent();

    /**
     * Android 17 起 ClientTransaction#mActivityToken 可能被移除，
     * 从 LaunchActivityItem 本体取 token 作为兜底。
     */
    @BField
    IBinder mActivityToken();
}
