package top.niunaijun.blackbox.core;

import top.niunaijun.blackbox.BlackBoxCore;


public class CrashHandler implements Thread.UncaughtExceptionHandler {
    private Thread.UncaughtExceptionHandler mDefaultHandler;

    public static void create() {
        new CrashHandler();
    }

    public CrashHandler() {
        mDefaultHandler = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(this);
    }

    @Override
    public void uncaughtException(Thread t, Throwable e) {
        // 先落盘（幂等），避免崩溃堆栈随进程死亡丢失
        try {
            top.niunaijun.blackbox.core.CrashFileReporter.logCrash(t, e);
        } catch (Throwable ignored) {
        }
        if (BlackBoxCore.get().getExceptionHandler() != null) {
            BlackBoxCore.get().getExceptionHandler().uncaughtException(t, e);
        }
        mDefaultHandler.uncaughtException(t, e);
    }
}
