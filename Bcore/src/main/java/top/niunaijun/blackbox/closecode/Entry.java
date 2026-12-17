package top.niunaijun.blackbox.closecode;


import java.io.File;

import top.niunaijun.blackbox.app.configuration.AppLifecycleCallback;
import top.niunaijun.blackbox.BlackBoxCore;

public class Entry {
    private static final String TAG = "Lib Injection";
    private static final String targetpackagename = "com.whatever";

    /**
     * Android 14+ Safer DCL / Android 17 native DCL：System.load() 加载的文件必须为只读，
     * 否则直接抛 UnsatisfiedLinkError。加载前统一置只读。
     */
    private static void loadReadOnly(String libPath) {
        java.io.File file = new File(libPath);
        if (!file.exists()) {
            top.niunaijun.blackbox.utils.Slog.d(TAG, "Failed to inject because lib not found");
            return;
        }
        //noinspection ResultOfMethodCallIgnored
        file.setReadOnly();
        System.load(libPath);
        top.niunaijun.blackbox.utils.Slog.d(TAG, "Injected native lib: " + libPath + " for package: " + targetpackagename);
    }

    public static void attach() {
        BlackBoxCore.get().addAppLifecycleCallback(new AppLifecycleCallback() {
            @Override
            public void beforeMainApplicationAttach(android.app.Application app, android.content.Context context) {
                if (app != null && app.getPackageName().equals(targetpackagename)) {
                    String dataDir = app.getFilesDir().getAbsolutePath();
                    String libPath = dataDir + "/" + "inject.so";
                    try {
                        loadReadOnly(libPath);
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.utils.Slog.e(TAG, "Failed to inject native lib before Application created: " + libPath + " for package: " + targetpackagename, t);
                    }
                }
            }

            @Override
            public void afterMainActivityOnCreate(android.app.Activity activity) {
                if (activity != null && activity.getPackageName().equals(targetpackagename)) {
                    String dataDir = activity.getFilesDir().getAbsolutePath();
                    String libPath = dataDir + "/" + "inject.so";
                    try {
                        loadReadOnly(libPath);
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.utils.Slog.e(TAG, "Failed to inject native lib after main activity onCreate: " + libPath + " for package: " + targetpackagename, t);
                    }
                }
            }

        });
        top.niunaijun.blackbox.utils.Slog.d(TAG, "Custom closed code initialized!");
    }
}
