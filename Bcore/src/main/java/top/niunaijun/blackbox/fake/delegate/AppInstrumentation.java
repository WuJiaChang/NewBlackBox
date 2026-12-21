package top.niunaijun.blackbox.fake.delegate;

import android.app.Activity;
import android.app.Application;
import android.app.Instrumentation;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.webkit.WebChromeClient;
import android.webkit.WebSettings;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebResourceError;
import android.webkit.SslErrorHandler;
import android.webkit.ClientCertRequest;
import android.webkit.RenderProcessGoneDetail;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.os.Bundle;
import android.os.PersistableBundle;
import android.util.Log;

import java.lang.reflect.Field;

import black.android.app.BRActivity;
import black.android.app.BRActivityThread;
import top.niunaijun.blackbox.BlackBoxCore;
import top.niunaijun.blackbox.app.BActivityThread;
import top.niunaijun.blackbox.fake.hook.HookManager;
import top.niunaijun.blackbox.fake.hook.IInjectHook;
import top.niunaijun.blackbox.fake.service.HCallbackProxy;
import top.niunaijun.blackbox.fake.service.IActivityClientProxy;
import top.niunaijun.blackbox.utils.HackAppUtils;
import top.niunaijun.blackbox.utils.compat.ActivityCompat;
import top.niunaijun.blackbox.utils.compat.ActivityManagerCompat;
import top.niunaijun.blackbox.utils.compat.ContextCompat;

public final class AppInstrumentation extends BaseInstrumentationDelegate implements IInjectHook {

    private static final String TAG = AppInstrumentation.class.getSimpleName();

    private static AppInstrumentation sAppInstrumentation;

    public static AppInstrumentation get() {
        if (sAppInstrumentation == null) {
            synchronized (AppInstrumentation.class) {
                if (sAppInstrumentation == null) {
                    sAppInstrumentation = new AppInstrumentation();
                }
            }
        }
        return sAppInstrumentation;
    }

    public AppInstrumentation() {
    }

    @Override
    public void injectHook() {
        try {
            Instrumentation mInstrumentation = getCurrInstrumentation();
            if (mInstrumentation == this || checkInstrumentation(mInstrumentation))
                return;
            mBaseInstrumentation = (Instrumentation) mInstrumentation;
            BRActivityThread.get(BlackBoxCore.mainThread())._set_mInstrumentation(this);
        } catch (Exception e) {
            e.printStackTrace();
        }
    }

    private Instrumentation getCurrInstrumentation() {
        Object currentActivityThread = BlackBoxCore.mainThread();
        return BRActivityThread.get(currentActivityThread).mInstrumentation();
    }

    @Override
    public boolean isBadEnv() {
        return !checkInstrumentation(getCurrInstrumentation());
    }

    private boolean checkInstrumentation(Instrumentation instrumentation) {
        if (instrumentation instanceof AppInstrumentation) {
            return true;
        }
        Class<?> clazz = instrumentation.getClass();
        if (Instrumentation.class.equals(clazz)) {
            return false;
        }
        do {
            assert clazz != null;
            Field[] fields = clazz.getDeclaredFields();
            for (Field field : fields) {
                if (Instrumentation.class.isAssignableFrom(field.getType())) {
                    field.setAccessible(true);
                    try {
                        Object obj = field.get(instrumentation);
                        if ((obj instanceof AppInstrumentation)) {
                            return true;
                        }
                    } catch (Exception e) {
                        return false;
                    }
                }
            }
            clazz = clazz.getSuperclass();
        } while (!Instrumentation.class.equals(clazz));
        return false;
    }

    private void checkHCallback() {
        HookManager.get().checkEnv(HCallbackProxy.class);
    }

    /** 把当前窗口树里所有可见 TextView 的文本落 trace（抓「认证失败」等弹窗原文）。 */
    static void dumpUiTexts(Activity activity, String tag) {
        try {
            if (activity == null || activity.getWindow() == null) {
                return;
            }
            android.view.View root = activity.getWindow().getDecorView();
            if (root == null) {
                return;
            }
            final StringBuilder sb = new StringBuilder();
            walkTexts(root, sb, 0);
            top.niunaijun.blackbox.core.CrashFileReporter.note("[UI] " + tag + " texts="
                    + (sb.length() > 0 ? sb.toString() : "(none)"));
        } catch (Throwable ignored) {
        }
        // Dialog/弹窗在独立 window：从 WindowManagerGlobal.mViews 里把没见过的窗口也扫一遍
        try {
            final StringBuilder dsb = new StringBuilder();
            Class<?> wmg = Class.forName("android.view.WindowManagerGlobal");
            java.lang.reflect.Method getInstance = wmg.getMethod("getInstance");
            Object inst = getInstance.invoke(null);
            java.lang.reflect.Field mViews = wmg.getDeclaredField("mViews");
            mViews.setAccessible(true);
            Object views = mViews.get(inst);
            if (views instanceof java.util.List) {
                java.util.List<?> list = (java.util.List<?>) views;
                synchronized (list) {
                    android.view.View selfRoot = activity.getWindow() != null ? activity.getWindow().getDecorView() : null;
                    for (Object o : list) {
                        if (o instanceof android.view.View && o != selfRoot) {
                            String cn = o.getClass().getName();
                            if (cn.contains("DecorView") || cn.contains("PopupWindow")) {
                                // 跳过 activity 自己的根（上面已扫过）
                                android.view.View rv = (android.view.View) o;
                                StringBuilder one = new StringBuilder();
                                walkTexts(rv, one, 0);
                                if (one.length() > 0) {
                                    if (dsb.length() > 0) {
                                        dsb.append(" || ");
                                    }
                                    dsb.append(one);
                                }
                            }
                        }
                    }
                }
            }
            if (dsb.length() > 0) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[UI] " + tag + " windows=" + dsb);
            }
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[UI] windows-EX " + t);
        }
    }

    private static void walkTexts(android.view.View v, StringBuilder sb, int depth) {
        if (v == null || depth > 24 || sb.length() > 600) {
            return;
        }
        try {
            if (v instanceof android.widget.TextView) {
                CharSequence t = ((android.widget.TextView) v).getText();
                if (t != null && t.length() > 0 && v.getVisibility() == android.view.View.VISIBLE) {
                    String tx = t.toString().replace('\n', ' ').trim();
                    if (tx.length() > 0) {
                        if (sb.length() > 0) {
                            sb.append(" | ");
                        }
                        sb.append(tx.length() > 80 ? tx.substring(0, 80) : tx);
                    }
                }
            }
            if (v instanceof android.view.ViewGroup && depth < 24) {
                android.view.ViewGroup g = (android.view.ViewGroup) v;
                int n = g.getChildCount();
                for (int i = 0; i < n && sb.length() < 600; i++) {
                    walkTexts(g.getChildAt(i), sb, depth + 1);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private void checkActivity(Activity activity) {
        Log.d(TAG, "callActivityOnCreate: " + activity.getClass().getName());
        top.niunaijun.blackbox.core.CrashFileReporter.note("[ACT] create " + activity.getClass().getName());
        try {
            android.content.Intent it = activity.getIntent();
            if (it != null) {
                StringBuilder sb = new StringBuilder();
                sb.append("[ACT] intent data=").append(it.getDataString() != null ? it.getDataString() : "-");
                android.os.Bundle ex = it.getExtras();
                if (ex != null) {
                    for (String k : ex.keySet()) {
                        Object v = ex.get(k);
                        if (v instanceof String && ((String) v).length() > 0) {
                            String val = (String) v;
                            sb.append(" ").append(k).append("=").append(val.length() > 200 ? val.substring(0, 200) : val);
                        }
                    }
                }
                top.niunaijun.blackbox.core.CrashFileReporter.note(sb.toString());
            }
        } catch (Throwable ignored) {
        }
        try {
            probePermissions(activity);
        } catch (Throwable ignored) {
        }
        try {
            if (activity.getClass().getName().startsWith("com.cmft.jklive")) {
                envSnapshot(activity);
                startJkliveStackSampler();
                startJkliveFastSampler();
                new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(() -> {
                    try {
                        int st = androidx.core.content.ContextCompat.checkSelfPermission(
                                activity, android.Manifest.permission.CAMERA);
                        top.niunaijun.blackbox.core.CrashFileReporter.note(
                                "[CAM] probe jklive ctxCamPerm=" + (st == 0 ? "GRANT" : "DENY(" + st + ")"));
                        try {
                            android.content.Context hostCtx =
                                    top.niunaijun.blackbox.BlackBoxCore.get().getContext();
                            int hostCam = hostCtx.checkSelfPermission(android.Manifest.permission.CAMERA);
                            int hostCamPm = hostCtx.getPackageManager().checkPermission(
                                    android.Manifest.permission.CAMERA, hostCtx.getPackageName());
                            android.app.AppOpsManager ops = (android.app.AppOpsManager)
                                    hostCtx.getSystemService(android.content.Context.APP_OPS_SERVICE);
                            int hostOp = ops != null ? ops.unsafeCheckOpNoThrow(
                                    "android:camera", android.os.Process.myUid(), hostCtx.getPackageName())
                                    : -999;
                            top.niunaijun.blackbox.core.CrashFileReporter.note(
                                    "[CAM] hostCamPerm check=" + hostCam + " pm=" + hostCamPm
                                            + " appOp=" + hostOp + " hostPkg=" + hostCtx.getPackageName());
                        } catch (Throwable t) {
                            top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] host-perm-EX " + t);
                        }
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] probe-perm-EX " + t);
                    }
                    try {
                        android.hardware.camera2.CameraManager cm =
                                (android.hardware.camera2.CameraManager) activity.getSystemService(
                                        android.content.Context.CAMERA_SERVICE);
                        String[] ids = cm.getCameraIdList();
                        top.niunaijun.blackbox.core.CrashFileReporter.note(
                                "[CAM] probe jklive ids=" + (ids == null ? "null" : ids.length));
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[CAM] probe-ids-EX " + t);
                    }
                }, 700);
            }
        } catch (Throwable ignored) {
        }
        try {
            // 所有 Activity：700/1500/2500ms 三次抓 UI 文本（失败弹窗/提示原文）
            for (final int delay : new int[]{700, 1500, 2500}) {
                new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(() -> {
                    try {
                        if (!activity.isFinishing()) {
                            dumpUiTexts(activity, delay + "ms " + activity.getClass().getSimpleName());
                        }
                    } catch (Throwable ignored) {
                    }
                }, delay);
            }
        } catch (Throwable ignored) {
        }
        try {
            android.view.View decor = activity.getWindow() != null ? activity.getWindow().getDecorView() : null;
            if (decor != null) {
                new android.os.Handler(android.os.Looper.getMainLooper()).postAtFrontOfQueue(() -> tryWrapWebViews(activity, 0));
                decor.postDelayed(() -> {
                    try {
                        java.util.List<WebView> out = new java.util.ArrayList<>();
                        collectWebViews(activity.getWindow().getDecorView(), out);
                        for (WebView w : out) {
                            top.niunaijun.blackbox.core.CrashFileReporter.note(
                                    "[WEB] progress=" + w.getProgress() + " url=" + w.getUrl());
                        }
                    } catch (Throwable ignored) {
                    }
                }, 500);
            }
        } catch (Throwable ignored) {
        }
        HackAppUtils.enableQQLogOutput(activity.getPackageName(), activity.getClassLoader());
        checkHCallback();
        try {
            // 20261217k: isBadEnv() 现在会真正校验 ActivityClient 代理是否被 framework 覆盖，
            // 被覆盖则在此重装（每次 Activity 创建时检查，早于 onResume 的 SDK 风控）。
            HookManager.get().checkEnv(IActivityClientProxy.class);
            // 20261217l: 兜底安装（防止 HookManager.init 没注册到该代理时 checkEnv 静默 no-op）
            // 并落一条状态探针，确认 guest 进程里代理是否在位。
            IActivityClientProxy.ensureInstalled("create");
            IActivityClientProxy.probe("create");
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[HOOK] checkEnv aclient EX " + t);
        }
        ActivityInfo info = BRActivity.get(activity).mActivityInfo();
        ContextCompat.fix(activity);
        ActivityCompat.fix(activity);
        if (info.theme != 0) {
            activity.getTheme().applyStyle(info.theme, true);
        }
        ActivityManagerCompat.setActivityOrientation(activity, info.screenOrientation);
    }

    @Override
    public Application newApplication(ClassLoader cl, String className, Context context) throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        ContextCompat.fix(context);

        return super.newApplication(cl, className, context);
    }

    @Override
    public void callActivityOnCreate(Activity activity, Bundle icicle, PersistableBundle persistentState) {
        checkActivity(activity);
        super.callActivityOnCreate(activity, icicle, persistentState);
    }

    @Override
    public void callActivityOnCreate(Activity activity, Bundle icicle) {
        checkActivity(activity);
        super.callActivityOnCreate(activity, icicle);
    }

    @Override
    public void callApplicationOnCreate(Application app) {
        checkHCallback();
        super.callApplicationOnCreate(app);
    }

    @Override
    public void callActivityOnDestroy(Activity activity) {
        try {
            // SDK 把失败码/原因通过 setResult 传回 → destroy 时反射读出
            int rc = Integer.MIN_VALUE;
            Object rd = null;
            try {
                java.lang.reflect.Field f = android.app.Activity.class.getDeclaredField("mResultCode");
                f.setAccessible(true);
                rc = f.getInt(activity);
            } catch (Throwable ignored) {
            }
            try {
                java.lang.reflect.Field f2 = android.app.Activity.class.getDeclaredField("mResultData");
                f2.setAccessible(true);
                rd = f2.get(activity);
            } catch (Throwable ignored) {
            }
            StringBuilder exs = new StringBuilder();
            try {
                if (rd instanceof Intent) {
                    android.os.Bundle b = ((Intent) rd).getExtras();
                    if (b != null) {
                        for (String k : b.keySet()) {
                            Object v = b.get(k);
                            exs.append(" ").append(k).append("=").append(v);
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note(
                    "[ACT] destroy " + activity.getClass().getName()
                            + " resultCode=" + rc + " data=" + rd + " extras=" + exs
                            + " finishing=" + activity.isFinishing()
                            + " aclientInvoked=" + IActivityClientProxy.invokeCount());
        } catch (Throwable ignored) {
        }
        try {
            IActivityClientProxy.probe("destroy");
        } catch (Throwable ignored) {
        }
        super.callActivityOnDestroy(activity);
    }

    // 20261217m: 生命周期细粒度记录 —— 谁在什么时候 finish / 代理调用计数变化。
    @Override
    public void callActivityOnResume(Activity activity) {
        try {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ACT] resume "
                    + activity.getClass().getName()
                    + " aclientInvoked=" + IActivityClientProxy.invokeCount());
        } catch (Throwable ignored) {
        }
        super.callActivityOnResume(activity);
    }

    @Override
    public void callActivityOnPause(Activity activity) {
        try {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ACT] pause "
                    + activity.getClass().getName()
                    + " finishing=" + activity.isFinishing()
                    + " aclientInvoked=" + IActivityClientProxy.invokeCount());
        } catch (Throwable ignored) {
        }
        super.callActivityOnPause(activity);
    }

    @Override
    public void callActivityOnStop(Activity activity) {
        try {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ACT] stop "
                    + activity.getClass().getName()
                    + " finishing=" + activity.isFinishing()
                    + " aclientInvoked=" + IActivityClientProxy.invokeCount());
        } catch (Throwable ignored) {
        }
        super.callActivityOnStop(activity);
    }

    private static volatile boolean sStackSamplerStarted = false;

    /** 20261217: jklive 环境风控栈采样 —— 每 150ms 抓各线程 Java 栈，只保留
     *  com.cmft./com.mobile./com.iwhalecloud. 帧，帧集合变化时落盘，最多 20 秒。
     *  用于定位 EnvUnsafeQuit 判定发生在 SDK 的哪个类/方法。 */
    private static void startJkliveStackSampler() {
        if (sStackSamplerStarted) {
            return;
        }
        sStackSamplerStarted = true;
        final long start = android.os.SystemClock.elapsedRealtime();
        Thread t = new Thread(() -> {
            String last = "";
            try {
                // 20261217k: 150ms 采样会漏掉同步执行的 EnvUnsafeQuit 判定（<150ms 内完成），
                // 加密到 60ms、覆盖 ~19s。
                for (int i = 0; i < 320; i++) {
                    Thread.sleep(60);
                    StringBuilder sig = new StringBuilder();
                    java.util.Map<Thread, StackTraceElement[]> all = Thread.getAllStackTraces();
                    for (java.util.Map.Entry<Thread, StackTraceElement[]> en : all.entrySet()) {
                        String threadName = en.getKey().getName();
                        if (threadName != null && threadName.startsWith("Binder:")) {
                            continue;
                        }
                        for (StackTraceElement e : en.getValue()) {
                            String cn = e.getClassName();
                            if (cn.startsWith("com.cmft.") || cn.startsWith("com.mobile.")
                                    || cn.startsWith("com.iwhalecloud.")) {
                                if (sig.length() > 0) {
                                    sig.append(" <- ");
                                }
                                sig.append(cn).append('#').append(e.getMethodName())
                                        .append(':').append(e.getLineNumber());
                                if (sig.length() > 480) {
                                    break;
                                }
                            }
                        }
                    }
                    String cur = sig.toString();
                    if (cur.length() > 0 && !cur.equals(last)) {
                        last = cur;
                        long dt = android.os.SystemClock.elapsedRealtime() - start;
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[STK] +" + dt + "ms " + cur);
                    }
                }
            } catch (Throwable ignored) {
            }
        }, "bbox-stk");
        t.setDaemon(true);
        try {
            t.start();
        } catch (Throwable ignored) {
        }
    }

    private static volatile boolean sFastSamplerStarted = false;
    private static volatile long sFastSamplerDeadline = 0;
    private static volatile int sFastSamplerNotes = 0;

    /**
     * 20261217m: 主线程高频栈采样（约 2ms 一次），覆盖 jklive 存活期。
     * 背景：jklive 在 onCreate 末尾极短时间内同步执行 setResult(EnvUnsafeQuit)+finish，
     * 60ms 的 [STK] 采样和所有 binder 边界钩子都抓不到那一瞬。这里从旁路线程直接抓主线程
     * Java 栈，只保留含 SDK 帧（com.cmft./com.mobile./com.iwhalecloud.）或 Activity.finish/
     * setResult 帧的采样，签名变化时落盘 [FT]。
     * 20261218a: 采样窗口改为按 jklive 页面创建续期的滚动 deadline（每次 create +15s）。
     * 上一轮 LoadingActivity create 后 14s 窗口在 24.25s 就结束了，而 MainActivity 的
     * onResume 在 27.077s、finish 在 27.165s → 关键瞬间完全没有采样；改为续期后，
     * MainActivity create（21.686s）把 deadline 推到 36.686s，覆盖 resume→finish。
     */
    private static void startJkliveFastSampler() {
        sFastSamplerDeadline = android.os.SystemClock.elapsedRealtime() + 30000;
        if (sFastSamplerStarted) {
            return;
        }
        sFastSamplerStarted = true;
        final long start = android.os.SystemClock.elapsedRealtime();
        Thread t = new Thread(() -> {
            String last = "";
            try {
                Thread main = android.os.Looper.getMainLooper().getThread();
                while (sFastSamplerNotes < 420) {
                    Thread.sleep(2);
                    if (android.os.SystemClock.elapsedRealtime() > sFastSamplerDeadline) {
                        break;
                    }
                    StackTraceElement[] st;
                    try {
                        st = main.getStackTrace();
                    } catch (Throwable e) {
                        continue;
                    }
                    if (st == null || st.length == 0) {
                        continue;
                    }
                    boolean hit = false;
                    StringBuilder sig = new StringBuilder();
                    for (StackTraceElement e : st) {
                        String cn = e.getClassName();
                        boolean sdk = cn.startsWith("com.cmft.") || cn.startsWith("com.mobile.")
                                || cn.startsWith("com.iwhalecloud.");
                        boolean act = cn.equals("android.app.Activity")
                                && (e.getMethodName().startsWith("finish")
                                || e.getMethodName().equals("setResult"));
                        if (!sdk && !act) {
                            continue;
                        }
                        hit = true;
                        if (sig.length() < 520) {
                            sig.append(sdk ? cn : "ACT").append('#').append(e.getMethodName())
                                    .append(':').append(e.getLineNumber()).append(" <- ");
                        }
                    }
                    if (!hit || sig.length() == 0) {
                        continue;
                    }
                    String cur = sig.toString();
                    if (!cur.equals(last)) {
                        last = cur;
                        long dt = android.os.SystemClock.elapsedRealtime() - start;
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[FT] +" + dt
                                + "ms " + cur + " | top=" + st[0].getClassName() + "#"
                                + st[0].getMethodName() + ":" + st[0].getLineNumber());
                        sFastSamplerNotes++;
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                sFastSamplerStarted = false;
            }
        }, "bbox-ft");
        t.setDaemon(true);
        try {
            t.start();
        } catch (Throwable ignored) {
        }
    }

    private static boolean sEnvSnapDone = false;

    /** 20261216f: jklive 环境快照 —— SDK 风控判定 EnvUnsafeQuit 时，guest 侧实际能看到什么。 */
    private static void envSnapshot(Activity activity) {
        if (sEnvSnapDone) {
            return;
        }
        sEnvSnapDone = true;
        try {
            top.niunaijun.blackbox.core.CrashFileReporter.note(
                    "[ENV] snap MODEL=" + android.os.Build.MODEL
                            + " BRAND=" + android.os.Build.BRAND
                            + " MFR=" + android.os.Build.MANUFACTURER
                            + " SDK=" + android.os.Build.VERSION.SDK_INT
                            + " REL=" + android.os.Build.VERSION.RELEASE
                            + " ID=" + android.os.Build.ID
                            + " FP=" + android.os.Build.FINGERPRINT);
        } catch (Throwable ignored) {
        }
        try {
            String[] keys = {"ro.product.model", "ro.product.brand", "ro.product.manufacturer",
                    "ro.build.fingerprint", "ro.build.version.release", "ro.build.version.sdk",
                    "ro.build.id", "ro.debuggable", "ro.secure", "ro.kernel.qemu", "ro.serialno"};
            StringBuilder sb = new StringBuilder();
            try {
                Class<?> sp = Class.forName("android.os.SystemProperties");
                java.lang.reflect.Method get = sp.getMethod("get", String.class, String.class);
                for (String k : keys) {
                    Object v = get.invoke(null, k, "");
                    sb.append(" ").append(k).append("=").append(v);
                }
            } catch (Throwable t) {
                sb.append(" EX=").append(t);
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ENV] props" + sb);
        } catch (Throwable ignored) {
        }
        try {
            android.content.pm.ApplicationInfo ai = activity.getApplicationInfo();
            top.niunaijun.blackbox.core.CrashFileReporter.note(
                    "[ENV] paths dataDir=" + ai.dataDir
                            + " nativeLibDir=" + ai.nativeLibraryDir
                            + " sourceDir=" + ai.sourceDir
                            + " filesDir=" + activity.getFilesDir()
                            + " cacheDir=" + activity.getCacheDir());
        } catch (Throwable ignored) {
        }
        try {
            StringBuilder sb = new StringBuilder();
            String[] probes = {"/data/data/top.niunaijun.blackbox",
                    "/data/user/0/top.niunaijun.blackbox",
                    "/data/data/top.niunaijun.blackbox/files/blackbox",
                    "/data/user/0/top.niunaijun.blackbox/cache/blackbox",
                    "/data/local/tmp", "/system/bin/su", "/sbin/su", "/system/xbin/su",
                    "/data/adb/magisk", "/system/xposed.prop"};
            for (String p : probes) {
                sb.append(" ").append(p).append("=").append(new java.io.File(p).exists());
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ENV] exists" + sb);
        } catch (Throwable ignored) {
        }
        try {
            java.io.BufferedReader r = new java.io.BufferedReader(
                    new java.io.FileReader("/proc/self/maps"));
            int n = 0, bb = 0, susp = 0;
            String firstBb = "";
            String line;
            while ((line = r.readLine()) != null) {
                n++;
                String lc = line.toLowerCase();
                if (lc.contains("blackbox")) {
                    bb++;
                    if (firstBb.isEmpty()) firstBb = line;
                }
                if (lc.contains("frida") || lc.contains("xposed") || lc.contains("magisk")
                        || lc.contains("substrate") || lc.contains("/su")) {
                    susp++;
                }
            }
            r.close();
            top.niunaijun.blackbox.core.CrashFileReporter.note(
                    "[ENV] maps lines=" + n + " blackbox=" + bb + " susp=" + susp
                            + " first=" + (firstBb.length() > 180 ? firstBb.substring(0, 180) : firstBb));
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ENV] maps EX " + t);
        }
        try {
            StringBuilder sb = new StringBuilder();
            byte[] buf = new byte[256];
            int r = new java.io.FileInputStream("/proc/self/cmdline").read(buf);
            if (r > 0) {
                for (int i = 0; i < r; i++) {
                    sb.append(buf[i] == 0 ? ' ' : (char) buf[i]);
                }
            }
            top.niunaijun.blackbox.core.CrashFileReporter.note("[ENV] cmdline=" + sb
                    + " dbg=" + android.os.Debug.isDebuggerConnected()
                    + " pid=" + android.os.Process.myPid()
                    + " uid=" + android.os.Process.myUid());
        } catch (Throwable ignored) {
        }
    }

    private static boolean sPermProbed = false;

    private static void probePermissions(Activity activity) {
        if (sPermProbed) {
            return;
        }
        sPermProbed = true;
        try {
            String[] perms = {"android.permission.INTERNET", "android.permission.ACCESS_FINE_LOCATION",
                    "android.permission.ACCESS_COARSE_LOCATION", "android.permission.ACCESS_NETWORK_STATE"};
            for (String perm : perms) {
                int self = activity.checkSelfPermission(perm);
                int pm = activity.getPackageManager().checkPermission(perm, activity.getPackageName());
                int cas = activity.checkCallingOrSelfPermission(perm);
                top.niunaijun.blackbox.core.CrashFileReporter.note("[PERM] probe " + perm
                        + " self=" + (self == 0 ? "GRANT" : "DENIED")
                        + " pm=" + (pm == 0 ? "GRANT" : "DENIED")
                        + " cas=" + (cas == 0 ? "GRANT" : "DENIED"));
            }
        } catch (Throwable t) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[PERM] probe-EX " + t);
        }
    }

    public Activity newActivity(ClassLoader cl, String className, Intent intent) throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        try {
            return super.newActivity(cl, className, intent);
        } catch (ClassNotFoundException e) {
            return mBaseInstrumentation.newActivity(cl, className, intent);
        }
    }

    // ===== WebView 监控：把页面请求/错误写进 trace（诊断 ERR_CACHE_MISS 用） =====
    private static void tryWrapWebViews(Activity activity, int depth) {
        try {
            android.view.View root = activity.getWindow() != null ? activity.getWindow().getDecorView() : null;
            if (root == null || activity.isFinishing()) {
                return;
            }
            java.util.List<WebView> found = new java.util.ArrayList<>();
            collectWebViews(root, found);
            for (WebView wv : found) {
                try {
                    android.webkit.WebSettings st = wv.getSettings();
                    boolean wasBlocked = st.getBlockNetworkLoads();
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] settings cacheMode=" + st.getCacheMode()
                            + " blockNet=" + st.getBlockNetworkLoads() + " dom=" + st.getDomStorageEnabled()
                            + " js=" + st.getJavaScriptEnabled());
                    try {
                        st.setCacheMode(android.webkit.WebSettings.LOAD_DEFAULT);
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] setCacheMode-EX " + t);
                    }
                    try {
                        st.setBlockNetworkLoads(false);
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] unblock ok (was " + wasBlocked + ")");
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] setBlockNet-EX " + t);
                    }
                    try {
                        st.setDomStorageEnabled(true);
                    } catch (Throwable t) {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] setDom-EX " + t);
                    }
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] settings-fixed netOff->on");
                    // 请求在 loadUrl 时已带禁网上路，改设置救不了在途请求 → 每个 WebView 首次修好后重载一次
                    if (wasBlocked && sReloaded.put(wv, Boolean.TRUE) == null) {
                        new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(() -> {
                            try {
                                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] reload-after-unblock");
                                wv.reload();
                            } catch (Throwable ignored) {
                            }
                        }, 250);
                    }
                    // 清掉克隆安装残留的 Service Worker 档案（ERR_CACHE_MISS 常客）
                    try {
                        java.io.File wd = wv.getContext().getDir("webview", 0);
                        java.io.File sw = new java.io.File(wd, "Default/Service Worker");
                        if (sw.exists()) {
                            deleteRecursive(sw);
                            top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] sw-profile removed");
                        }
                    } catch (Throwable ignored) {
                    }
                } catch (Throwable ignored) {
                }
                wrapWebView(wv);
            }
            if (depth < 4) {
                root.postDelayed(() -> tryWrapWebViews(activity, depth + 1), 2000);
            }
        } catch (Throwable ignored) {
        }
    }

    private static final java.util.Map<WebView, Boolean> sReloaded =
            java.util.Collections.synchronizedMap(new java.util.WeakHashMap<WebView, Boolean>());

    private static WebChromeClient findBaseChrome(WebView wv) {
        try {
            java.util.LinkedList<Object> queue = new java.util.LinkedList<>();
            java.util.Set<Object> seen = java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
            queue.add(wv);
            int budget = 120;
            while (!queue.isEmpty() && budget-- > 0) {
                Object obj = queue.removeFirst();
                if (obj == null || !seen.add(obj)) {
                    continue;
                }
                if (obj instanceof WebChromeClient && obj.getClass().getName().startsWith("android.webkit.") == false) {
                    return (WebChromeClient) obj;
                }
                if (!(obj instanceof android.content.Context) && !(obj instanceof ClassLoader)) {
                    for (Class<?> c = obj.getClass(); c != null && c != Object.class; c = c.getSuperclass()) {
                        java.lang.reflect.Field[] fs;
                        try {
                            fs = c.getDeclaredFields();
                        } catch (Throwable e) {
                            continue;
                        }
                        for (java.lang.reflect.Field f : fs) {
                            if (f.getType().isPrimitive() || f.getType().getName().startsWith("java.")) {
                                continue;
                            }
                            try {
                                f.setAccessible(true);
                                Object v = f.get(obj);
                                if (v == null || v == obj) {
                                    continue;
                                }
                                if (v instanceof WebChromeClient) {
                                    return (WebChromeClient) v;
                                }
                                String n = f.getName().toLowerCase();
                                if (n.contains("client") || n.contains("adapter") || n.contains("provider")
                                        || n.contains("bridge") || n.contains("contents")) {
                                    queue.add(v);
                                }
                            } catch (Throwable ignored) {
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    static class TraceChromeClient extends WebChromeClient {
        private final WebChromeClient base;

        TraceChromeClient(WebChromeClient base) {
            this.base = base;
        }

        @Override
        public void onGeolocationPermissionsShowPrompt(String origin, android.webkit.GeolocationPermissions.Callback callback) {
            top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] geo-prompt " + origin + " -> allow");
            try {
                if (callback != null) {
                    callback.invoke(origin, true, true);
                }
            } catch (Throwable ignored) {
            }
        }

        @Override
        public void onPermissionRequest(final android.webkit.PermissionRequest request) {
            // H5 活体/采集走 getUserMedia：默认实现是拒绝的 → 必须显式放行 camera/mic
            try {
                String origin = request.getOrigin() != null ? request.getOrigin().toString() : "null";
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] perm-req " + origin
                        + " res=" + java.util.Arrays.toString(request.getResources()));
            } catch (Throwable ignored) {
            }
            try {
                if (request.getResources() != null) {
                    request.grant(request.getResources());
                }
            } catch (Throwable t) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] perm-req-EX " + t);
            }
        }
    }

    private static void deleteRecursive(java.io.File f) {
        if (f == null || !f.exists()) {
            return;
        }
        if (f.isDirectory()) {
            java.io.File[] kids = f.listFiles();
            if (kids != null) {
                for (java.io.File k : kids) {
                    deleteRecursive(k);
                }
            }
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }

    private static void collectWebViews(android.view.View v, java.util.List<WebView> out) {
        try {
            if (v instanceof WebView) {
                out.add((WebView) v);
            } else if (v instanceof android.view.ViewGroup) {
                android.view.ViewGroup vg = (android.view.ViewGroup) v;
                for (int i = 0; i < vg.getChildCount(); i++) {
                    collectWebViews(vg.getChildAt(i), out);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private static final java.util.Map<WebView, Boolean> sWrapped =
            java.util.Collections.synchronizedMap(new java.util.WeakHashMap<>());

    /** 模糊反射取 App 原有的 WebViewClient：逐层找 WebViewClient 类型字段（对字段改名免疫） */
    private static WebViewClient findBaseClient(WebView wv) {
        try {
            Object obj = wv;
            for (int depth = 0; depth < 5 && obj != null; depth++) {
                for (Class<?> c = obj.getClass(); c != null; c = c.getSuperclass()) {
                    for (java.lang.reflect.Field f : c.getDeclaredFields()) {
                        try {
                            f.setAccessible(true);
                            Object v = f.get(obj);
                            if (v instanceof WebViewClient) {
                                return (WebViewClient) v;
                            }
                        } catch (Throwable ignored) {
                        }
                    }
                }
                Object next = null;
                for (Class<?> c = obj.getClass(); c != null && next == null; c = c.getSuperclass()) {
                    for (java.lang.reflect.Field f : c.getDeclaredFields()) {
                        try {
                            f.setAccessible(true);
                            Object v = f.get(obj);
                            if (v != null && !(v instanceof WebViewClient)) {
                                String n = (f.getName() + " " + f.getType().getName()).toLowerCase();
                                if (n.contains("provider") || n.contains("adapter") || n.contains("client")
                                        || n.contains("bridge") || n.contains("contents")) {
                                    next = v;
                                    break;
                                }
                            }
                        } catch (Throwable ignored) {
                        }
                    }
                }
                obj = next;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static void wrapWebView(WebView wv) {
        try {
            if (sWrapped.containsKey(wv)) {
                return;
            }
            WebViewClient base = findBaseClient(wv);
            if (base == null) {
                String ua = "";
                try {
                    ua = String.valueOf(wv.getSettings().getUserAgentString());
                } catch (Throwable ignored) {
                }
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] no-base url=" + wv.getUrl()
                        + " ua=" + (ua.length() > 120 ? ua.substring(0, 120) : ua));
                // App 未设置 WebViewClient（字段为 null）→ 直接装捕获 client（现状已全坏，装了只会多信息）
                try {
                    String cur = wv.getUrl();
                    String cookie = android.webkit.CookieManager.getInstance().getCookie(
                            cur != null ? cur : "https://hzwb.it.chinamobile.com/");
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] cookies=" + (cookie != null ? cookie : "NULL"));
                } catch (Throwable ignored) {
                }
                try {
                    wv.clearCache(true);
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] cache cleared");
                } catch (Throwable ignored) {
                }
                wv.setWebViewClient(new TraceWebViewClient(null));
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] capture-installed");
                try {
                    wv.getSettings().setGeolocationEnabled(true);
                    WebChromeClient baseChrome = findBaseChrome(wv);
                    if (baseChrome == null) {
                        wv.setWebChromeClient(new TraceChromeClient(null));
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] geo-chrome installed");
                    } else {
                        top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] base-chrome kept");
                    }
                } catch (Throwable t) {
                    top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] geo-chrome-EX " + t);
                }
                sWrapped.put(wv, Boolean.TRUE);
                return;
            }
            if (base instanceof TraceWebViewClient) {
                sWrapped.put(wv, Boolean.TRUE);
                return;
            }
            WebSettings st = wv.getSettings();
            if (st != null) {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] settings cacheMode=" + st.getCacheMode());
            }
            wv.setWebViewClient(new TraceWebViewClient(base));
            sWrapped.put(wv, Boolean.TRUE);
            top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] wrapped client of " + wv.getUrl());
        } catch (Throwable ignored) {
        }
    }

    public static class TraceWebViewClient extends WebViewClient {
        private static final java.util.concurrent.atomic.AtomicInteger sReq =
                new java.util.concurrent.atomic.AtomicInteger();
        private final WebViewClient mBase;

        public TraceWebViewClient(WebViewClient base) {
            mBase = base;
        }

        private void log(String s) {
            try {
                top.niunaijun.blackbox.core.CrashFileReporter.note("[WEB] " + s);
            } catch (Throwable ignored) {
            }
        }

        @Override
        public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            try {
                int n = sReq.incrementAndGet();
                if (n <= 40) {
                    log("req#" + n + " " + request.getMethod() + " " + request.getUrl());
                }
            } catch (Throwable ignored) {
            }
            return mBase != null ? mBase.shouldInterceptRequest(view, request) : super.shouldInterceptRequest(view, request);
        }

        @Override
        public WebResourceResponse shouldInterceptRequest(WebView view, String url) {
            return mBase != null ? mBase.shouldInterceptRequest(view, url) : super.shouldInterceptRequest(view, url);
        }

        @Override
        public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            try {
                log("ERR " + request.getUrl() + " code=" + error.getErrorCode() + " " + error.getDescription());
            } catch (Throwable ignored) {
            }
            if (mBase != null) {
                mBase.onReceivedError(view, request, error);
            } else {
                super.onReceivedError(view, request, error);
            }
        }

        @Override
        public void onReceivedError(WebView view, int errorCode, String description, String failingUrl) {
            log("ERR " + failingUrl + " code=" + errorCode + " " + description);
            if (mBase != null) {
                mBase.onReceivedError(view, errorCode, description, failingUrl);
            } else {
                super.onReceivedError(view, errorCode, description, failingUrl);
            }
        }

        @Override
        public void onReceivedHttpError(WebView view, WebResourceRequest request, WebResourceResponse errorResponse) {
            try {
                log("HTTP-ERR " + request.getUrl() + " status=" + errorResponse.getStatusCode());
            } catch (Throwable ignored) {
            }
            if (mBase != null) {
                mBase.onReceivedHttpError(view, request, errorResponse);
            } else {
                super.onReceivedHttpError(view, request, errorResponse);
            }
        }

        @Override
        public void onPageFinished(WebView view, String url) {
            log("page-finished " + url);
            if (mBase != null) {
                mBase.onPageFinished(view, url);
            } else {
                super.onPageFinished(view, url);
            }
        }

        @Override
        public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            return mBase != null ? mBase.shouldOverrideUrlLoading(view, request) : super.shouldOverrideUrlLoading(view, request);
        }

        @Override
        public boolean shouldOverrideUrlLoading(WebView view, String url) {
            return mBase != null ? mBase.shouldOverrideUrlLoading(view, url) : super.shouldOverrideUrlLoading(view, url);
        }

        @Override
        public void onPageStarted(WebView view, String url, android.graphics.Bitmap favicon) {
            if (mBase != null) {
                mBase.onPageStarted(view, url, favicon);
            } else {
                super.onPageStarted(view, url, favicon);
            }
        }

        @Override
        public void onLoadResource(WebView view, String url) {
            if (mBase != null) {
                mBase.onLoadResource(view, url);
            } else {
                super.onLoadResource(view, url);
            }
        }

        @Override
        public void onPageCommitVisible(WebView view, String url) {
            if (mBase != null) {
                mBase.onPageCommitVisible(view, url);
            } else {
                super.onPageCommitVisible(view, url);
            }
        }

        @Override
        public void doUpdateVisitedHistory(WebView view, String url, boolean isReload) {
            if (mBase != null) {
                mBase.doUpdateVisitedHistory(view, url, isReload);
            } else {
                super.doUpdateVisitedHistory(view, url, isReload);
            }
        }

        @Override
        public void onFormResubmission(WebView view, android.os.Message dontResend, android.os.Message resend) {
            if (mBase != null) {
                mBase.onFormResubmission(view, dontResend, resend);
            } else {
                super.onFormResubmission(view, dontResend, resend);
            }
        }

        @Override
        public void onScaleChanged(WebView view, float oldScale, float newScale) {
            if (mBase != null) {
                mBase.onScaleChanged(view, oldScale, newScale);
            } else {
                super.onScaleChanged(view, oldScale, newScale);
            }
        }

        @Override
        public void onReceivedSslError(WebView view, SslErrorHandler handler, android.net.http.SslError error) {
            if (mBase != null) {
                mBase.onReceivedSslError(view, handler, error);
            } else {
                super.onReceivedSslError(view, handler, error);
            }
        }

        @Override
        public void onReceivedClientCertRequest(WebView view, ClientCertRequest request) {
            if (mBase != null) {
                mBase.onReceivedClientCertRequest(view, request);
            } else {
                super.onReceivedClientCertRequest(view, request);
            }
        }

        @Override
        public void onReceivedLoginRequest(WebView view, String realm, String account, String args) {
            if (mBase != null) {
                mBase.onReceivedLoginRequest(view, realm, account, args);
            } else {
                super.onReceivedLoginRequest(view, realm, account, args);
            }
        }

        @Override
        public boolean shouldOverrideKeyEvent(WebView view, android.view.KeyEvent event) {
            return mBase != null ? mBase.shouldOverrideKeyEvent(view, event) : super.shouldOverrideKeyEvent(view, event);
        }

        @Override
        public void onUnhandledKeyEvent(WebView view, android.view.KeyEvent event) {
            if (mBase != null) {
                mBase.onUnhandledKeyEvent(view, event);
            } else {
                super.onUnhandledKeyEvent(view, event);
            }
        }

        @Override
        public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
            log("RENDER-GONE crashed=" + (detail != null && detail.didCrash()));
            return mBase != null ? mBase.onRenderProcessGone(view, detail) : super.onRenderProcessGone(view, detail);
        }
    }

}
