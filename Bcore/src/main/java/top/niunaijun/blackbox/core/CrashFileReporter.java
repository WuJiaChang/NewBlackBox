package top.niunaijun.blackbox.core;

import android.content.ContentValues;
import android.content.Context;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Process;
import android.provider.MediaStore;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.Map;

import top.niunaijun.blackbox.utils.Slog;

/**
 * 落盘式"黑匣子"：把启动里程碑、Java 崩溃堆栈、System.exit 调用栈直接写入
 * Download/logs/ 下的 trace 文件，每次写入立即 flush。
 *
 * 背景：App 内 logcat 采集线程随进程死亡，崩溃尾巴必然丢失；且普通 App 的
 * logcat 读不到 system_server 的死亡报告。关键诊断信息必须绕开 logd 直接落盘。
 *
 * 解读规则（trace 文件结尾）：
 *   [CRASH] + 堆栈        → Java 崩溃，堆栈即根因
 *   [SHUTDOWN] + [EXIT-STACK] → 有代码调用了 System.exit()，EXIT-STACK 是凶手线程
 *   只有 [MILE] 无后续     → native 崩溃或 SIGKILL，需要用 adb logcat -b all 看
 */
public final class CrashFileReporter {
    private static final String TAG = "BBoxTrace";

    private static final Object sLock = new Object();
    private static PrintWriter sWriter;
    private static String sTargetDesc = "(unopened)";
    private static boolean sInstalled;
    private static boolean sCrashLogged;

    /**
     * 20261217l: writer 打开之前的日志缓冲。
     * guest 进程里 HookManager.init() 跑在宿主 App.attachBaseContext（早于
     * BActivityThread.handleBindApplication 的 install()），此前所有 [HOOK] note()
     * 都因为 sWriter==null 被静默丢弃 → trace 里看不到 guest 侧到底装没装代理。
     * 现在先缓存，install() 打开文件后一次性回放。
     */
    private static final java.util.List<String> sPreLines = new java.util.ArrayList<>();
    private static final int PRE_LINE_CAP = 500;

    private CrashFileReporter() {
    }

    /**
     * 20261218n: SelfGuard 的 native_log.txt 统一放应用内部私有目录。
     * 之前用 context.getExternalFilesDir(null)（/storage/emulated/0/Android/data/...），
     * 多轮 trace 里 [NLOG] 镜像与 replay 一直是 0 行 —— 要么 native open 失败，
     * 要么 Java 侧看不到同一文件。内部目录 /data/user/0/... 必然同 uid 可读写。
     */
    private static java.io.File nativeLogFile(Context context) {
        try {
            if (context != null) {
                java.io.File base = context.getFilesDir();
                if (base != null) {
                    java.io.File dir = new java.io.File(base, "logs");
                    //noinspection ResultOfMethodCallIgnored
                    dir.mkdirs();
                    return new java.io.File(dir, "native_log.txt");
                }
            }
        } catch (Throwable ignored) {
        }
        return new java.io.File(new java.io.File(Environment.getExternalStorageDirectory(),
                "Android/data/top.niunaijun.blackbox/files/logs"), "native_log.txt");
    }

    /** 尽早调用（handleBindApplication 入口）。可重复调用，仅首次生效。 */
    public static void install(Context context) {
        synchronized (sLock) {
            if (sInstalled) {
                return;
            }
            sInstalled = true;
            openTarget(context);
            installShutdownHook();
            installUncaughtWrapper();
        }
        write(ts() + " [BOOT] CrashFileReporter installed, target=" + sTargetDesc
                + " pid=" + Process.myPid() + " uid=" + Process.myUid());
        write(ts() + " [VER] perm-loc-fix=20261218z (sigsys-chain; exitgrp-trap; camgot-scan; as-got; nat-dump; callsite; hret1-fix; hret1-each)");
        flushPre();
        // SelfGuard：拦截加固壳自杀（爱加密 drisk 等 kill(self) 行为）+ 检测线程识别
        java.io.File natLog = nativeLogFile(context);
        try {
            top.niunaijun.blackbox.core.NativeCore.installSelfGuard(natLog.getAbsolutePath());
        } catch (Throwable t) {
            Slog.w(TAG, "installSelfGuard failed: " + t);
        }
        write(ts() + " [NLOG] native_log=" + natLog.getAbsolutePath()
                + " parentExists=" + natLog.getParentFile().exists()
                + " canWrite=" + natLog.getParentFile().canWrite()
                + " exists=" + natLog.exists() + " len=" + natLog.length()
                + " (internal dir, mirrored below as [NLOG])");
        try {
            replayNativeCrash(natLog);
        } catch (Throwable t) {
            write(ts() + " [NLOG] replay err " + t);
        }
        try {
            startNativeLogMirror(natLog);
        } catch (Throwable t) {
            write(ts() + " [NLOG] mirror start err " + t);
        }
        try {
            startMainHangWatchdog();
        } catch (Throwable ignored) {
        }
        startLogcatFeeder();
    }

    /**
     * 20261218b: 上一次运行若死于 native 信号崩溃，SelfGuard 的 [SIGNAL] 只写在
     * native_log.txt（信号处理器内不能走 JNI，写不进 trace）。本次打开 trace 后把
     * 上次留下的 [SIGNAL]/[SELF-KILL]/[SIGNAL-SYSCALL] 行回放进来，崩溃原因不用再手工
     * 导 native_log.txt。
     */
    private static void replayNativeCrash(java.io.File f) {
        try {
            if (f == null || !f.exists() || f.length() == 0) {
                return;
            }
            byte[] buf;
            long from = 0;
            java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r");
            try {
                long len = raf.length();
                from = Math.max(0, len - 32768);
                raf.seek(from);
                int n = (int) (len - from);
                buf = new byte[n];
                raf.readFully(buf);
            } finally {
                raf.close();
            }
            String chunk = new String(buf, java.nio.charset.StandardCharsets.UTF_8);
            String[] lines = chunk.split("\n");
            int fromIdx = 0;
            if (from > 0) {
                // 截断处可能只有半行，跳过第一行
                int nl = chunk.indexOf('\n');
                fromIdx = nl >= 0 ? 1 : lines.length;
            }
            java.util.List<String> keep = new java.util.ArrayList<>();
            for (int i = fromIdx; i < lines.length; i++) {
                String l = lines[i];
                if (l.contains("[SIGNAL]") || l.contains("[SELF-KILL]")
                        || l.contains("[SIGNAL-SYSCALL]") || l.contains("[SELF-KILL-SYSCALL]")
                        || l.contains("[SYSCALL]") || l.contains("[EXITGRP")
                        || l.contains("[SIGACT-SEC]") || l.contains("[SIGSYS]")) {
                    keep.add(l);
                }
            }
            if (!keep.isEmpty()) {
                write(ts() + " [NLOG] prev-run native crash lines from " + f.getAbsolutePath()
                        + " count=" + keep.size());
                int start = Math.max(0, keep.size() - 60);
                for (int i = start; i < keep.size(); i++) {
                    write(ts() + " [NLOG] " + keep.get(i));
                }
            }
        } catch (Throwable t) {
            Slog.w(TAG, "replayNativeCrash failed: " + t);
        }
    }

    /** :black 守护进程专用：只开 trace 文件（投递引擎/服务端日志的盲区补丁）。
     *  不装 SelfGuard、不喂 logcat —— host 进程要安静。 */
    public static void installServer(Context context) {
        synchronized (sLock) {
            if (sInstalled) {
                return;
            }
            sInstalled = true;
            openTarget(context);
            installUncaughtWrapper();
        }
        write(ts() + " [BOOT] server-trace installed, target=" + sTargetDesc
                + " pid=" + Process.myPid() + " uid=" + Process.myUid());
        write(ts() + " [VER] perm-loc-fix=20261218z (sigsys-chain; exitgrp-trap; camgot-scan; as-got; nat-dump; callsite; hret1-fix; hret1-each)");
        flushPre();
    }

    /** 把 install() 之前缓存的日志回放到已打开的 trace。 */
    private static void flushPre() {
        synchronized (sLock) {
            if (sWriter == null || sPreLines.isEmpty()) {
                return;
            }
            for (String l : sPreLines) {
                sWriter.println(l);
            }
            sPreLines.clear();
            sWriter.flush();
        }
    }

    /** 把客体 App 自己的日志（HTTP/网络/异常报错）喂进 trace，诊断 API 失败用。限流防爆文件。 */
    private static void sLog(String s) {
        try {
            write(ts() + " [LOG] " + s);
        } catch (Throwable ignored) {
        }
    }

    // ---- logcat 采集 v3（16e）----
    // 教训：阻塞流式 logcat（exec "logcat -v threadtime"）在本机初始缓冲 dump 完就再无输出
    // （子进程存活、无 EOF）。改为每 3 秒轮询 `logcat -d -t 500`（dump 模式每次都出内容），
    // 行级去重（LRU 3000）防重复喂。
    private static final java.util.List<java.lang.Process> sFeederProcs = new java.util.ArrayList<>();

    private static void holdProc(java.lang.Process p) {
        synchronized (sFeederProcs) {
            if (sFeederProcs.size() > 64) {
                sFeederProcs.remove(0);
            }
            sFeederProcs.add(p);
        }
    }

    private static final int FEED_TOTAL_CAP = 6000;
    private static int sFedTotal = 0;

    private static final java.util.Map<String, Boolean> sFedLines =
            java.util.Collections.synchronizedMap(
                    new java.util.LinkedHashMap<String, Boolean>(512, 0.75f, false) {
                        @Override
                        protected boolean removeEldestEntry(java.util.Map.Entry<String, Boolean> eldest) {
                            return size() > 3000;
                        }
                    });

    private static boolean feedKeep(String line, String pidTag) {
        if (line.startsWith("---------")) {
            return false;
        }
        if (line.contains("BBoxTrace") || line.contains("BBoxSelfGuard")) {
            return false;
        }
        // 自家 hiddenapi 回音降噪（保留其他 .blackbox:black 行）
        if (line.contains("hiddenapi: Accessing hidden method")) {
            return false;
        }
        if (line.contains(pidTag) && (line.contains(" E ") || line.contains(" W "))) {
            return true;
        }
        String lc = line.toLowerCase();
        return lc.contains("camera") || lc.contains("jklive") || lc.contains("cmft")
                || lc.contains("ijiami") || lc.contains("liveness") || lc.contains("人脸")
                || lc.contains("认证") || lc.contains("okhttp") || lc.contains("http")
                || lc.contains("ssl") || lc.contains("socket") || lc.contains("timeout")
                || lc.contains("exception") || lc.contains("error") || lc.contains("fail")
                || lc.contains("denied") || lc.contains("crash") || lc.contains("fatal")
                || lc.contains("face") || lc.contains("verify") || lc.contains("toast");
    }

    private static int pollLogcat(String[] cmd, boolean crashBuf) {
        int added = 0;
        java.lang.Process proc = null;
        java.io.BufferedReader r = null;
        try {
            proc = Runtime.getRuntime().exec(cmd);
            holdProc(proc);
            r = new java.io.BufferedReader(new java.io.InputStreamReader(proc.getInputStream()));
            String line;
            final String pidTag = " " + Process.myPid() + " ";
            while ((line = r.readLine()) != null) {
                if (sFedTotal >= FEED_TOTAL_CAP) {
                    break;
                }
                if (!crashBuf) {
                    if (line.contains("beginning of")) {
                        continue;
                    }
                    if (!feedKeep(line, pidTag)) {
                        continue;
                    }
                } else if (line.contains("beginning of")) {
                    continue;
                }
                String cut = line.length() > 300 ? line.substring(0, 300) : line;
                String key = (crashBuf ? "C|" : "M|") + cut;
                synchronized (sFedLines) {
                    if (sFedLines.containsKey(key)) {
                        continue;
                    }
                    sFedLines.put(key, Boolean.TRUE);
                }
                sLog(crashBuf ? "CRASHBUF " + cut : cut);
                added++;
                sFedTotal++;
            }
        } catch (Throwable ignored) {
        } finally {
            if (r != null) {
                try {
                    r.close();
                } catch (Throwable ignored) {
                }
            }
            if (proc != null) {
                try {
                    proc.waitFor();
                } catch (Throwable ignored) {
                }
            }
        }
        return added;
    }

    private static void startLogcatFeeder() {
        Thread t = new Thread(() -> {
            int round = 0;
            while (true) {
                try {
                    int main = pollLogcat(new String[]{"logcat", "-d", "-v", "threadtime", "-t", "2000"}, false);
                    if (round % 5 == 0) {
                        pollLogcat(new String[]{"logcat", "-b", "crash", "-d", "-v", "threadtime", "-t", "200"}, true);
                    }
                    if (round % 10 == 0 || main > 0) {
                        write(ts() + " [FEED] dump round=" + round + " new=" + main + " total=" + sFedTotal);
                    }
                } catch (Throwable ignored) {
                }
                round++;
                try {
                    Thread.sleep(3000);
                } catch (Throwable ignored) {
                }
            }
        }, "bb-logcat-feeder");
        t.setDaemon(true);
        t.start();
    }

    /** 启动里程碑：写文件 + W 级 logcat（W 级在多数 OEM log 采集里不被丢弃）。 */
    public static void mile(String msg) {
        String line = ts() + " [MILE] " + msg;
        Slog.w(TAG, line);
        write(line);
    }

    /** Java 崩溃落盘。幂等：同一进程只记录首个崩溃。 */
    public static void logCrash(Thread t, Throwable e) {
        synchronized (sLock) {
            if (sCrashLogged) {
                return;
            }
            sCrashLogged = true;
        }
        StringWriter sw = new StringWriter();
        PrintWriter pw = new PrintWriter(sw);
        pw.println("FATAL thread=" + (t == null ? "?" : t.getName() + "#" + t.getId()));
        e.printStackTrace(pw);
        pw.flush();
        String line = ts() + " [CRASH]\n" + sw;
        Slog.e(TAG, line);
        write(line);
    }

    /** 原生层等外部来源注记：直接落盘 + W 级 logcat。 */
    public static void note(String msg) {
        String line = ts() + " [NATIVE] " + msg;
        Slog.w(TAG, line);
        write(line);
    }

    // ------------------------------------------------------------------

    private static volatile boolean sNatMirrorStarted;

    /**
     * 20261218f: 实时把 native_log.txt 镜像进 trace。sg_log_raw（信号处理器内，不能走 JNI）
     * 只写 native_log.txt，而原来只有下次启动 install() 时才回放——本次崩溃当场进程就死，
     * [SIGNAL] 永远进不了 trace。现在 150ms 轮询追写，崩溃后到进程真正被杀（debuggerd
     * 回退展开通常有数秒）足够把 [SIGNAL]/[SIGNAL-MOD]/[SIGACT-BLOCK] 带进 trace。
     */
    private static void startNativeLogMirror(final java.io.File f) {
        if (f == null || sNatMirrorStarted) {
            return;
        }
        sNatMirrorStarted = true;
        final long[] pos = {f.exists() ? f.length() : 0};
        write(ts() + " [NLOG] mirror start path=" + f.getAbsolutePath()
                + " exists=" + f.exists() + " len=" + pos[0]);
        Thread t = new Thread(() -> {
            int total = 0;
            int it = 0;
            int errs = 0;
            while (total < 400) {
                try {
                    Thread.sleep(150);
                } catch (InterruptedException ignored) {
                }
                it++;
                try {
                    if (!f.exists()) {
                        if (it == 1 || it == 7 || it == 30) {
                            write(ts() + " [NLOG] mirror it=" + it + " missing path="
                                    + f.getAbsolutePath());
                        }
                        continue;
                    }
                    long len = f.length();
                    if (it == 1 || it == 7 || it == 30) {
                        write(ts() + " [NLOG] mirror it=" + it + " len=" + len
                                + " pos=" + pos[0]);
                    }
                    if (len < pos[0]) {
                        pos[0] = 0;
                    }
                    if (len <= pos[0]) {
                        continue;
                    }
                    long from = pos[0];
                    if (len - from > 16384) {
                        from = len - 16384;
                    }
                    java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r");
                    try {
                        byte[] tail = new byte[1];
                        raf.seek(len - 1);
                        raf.readFully(tail);
                        if (tail[0] != '\n') {
                            continue;
                        }
                        int n = (int) (len - from);
                        byte[] buf = new byte[n];
                        raf.seek(from);
                        raf.readFully(buf);
                        pos[0] = len;
                        String chunk = new String(buf, java.nio.charset.StandardCharsets.UTF_8);
                        for (String ln : chunk.split("\n")) {
                            if (ln.contains("[SIGNAL") || ln.contains("[SELF-KILL")
                                    || ln.contains("[SIGACT") || ln.contains("[SYSCALL")
                                    || ln.contains("[ALIVE") || ln.contains("[EXIT")) {
                                write(ts() + " [NLOG] " + ln);
                                total++;
                                if (total >= 400) {
                                    break;
                                }
                            }
                        }
                    } finally {
                        raf.close();
                    }
                } catch (Throwable e) {
                    if (errs < 3) {
                        errs++;
                        write(ts() + " [NLOG] mirror err " + e);
                    }
                }
            }
        }, "bb-natlog-tail");
        t.setDaemon(true);
        t.start();
    }

    /**
     * 20261218m: 主线程卡死看门狗。上一轮 trace 显示 CmftLiveMainActivity.onCreate 末尾
     * 停在 com.ijm.detect.drisk.unexp.NativeToolH#ncrs（爱加密风控 native）约 4.7s 后
     * 进程静默消失，怀疑卡死触发系统 ANR 强杀或 SDK 自杀。这里每 500ms 采样主线程栈，
     * 同一栈顶持续 >=3s 且不是 Looper 空闲轮询时写 [HANG]（每秒一条，上限 60）。
     */
    private static volatile boolean sMainWdStarted;

    private static void startMainHangWatchdog() {
        if (sMainWdStarted) {
            return;
        }
        sMainWdStarted = true;
        final long start = android.os.SystemClock.elapsedRealtime();
        Thread t = new Thread(() -> {
            String lastTop = "";
            long since = 0;
            long lastNote = 0;
            int notes = 0;
            while (notes < 60) {
                try {
                    Thread.sleep(500);
                } catch (InterruptedException ignored) {
                }
                try {
                    android.os.Looper lp = android.os.Looper.getMainLooper();
                    if (lp == null) continue;
                    Thread main = lp.getThread();
                    if (main == null) continue;
                    StackTraceElement[] st = main.getStackTrace();
                    if (st == null || st.length == 0) continue;
                    String topCls = st[0].getClassName();
                    String topM = st[0].getMethodName();
                    String top = topCls + "#" + topM + ":" + st[0].getLineNumber();
                    boolean idle = topM.equals("nativePollOnce")
                            || (topCls.equals("android.os.Looper") && topM.equals("loop"))
                            || (topCls.equals("android.os.MessageQueue") && topM.equals("next"));
                    if (idle) {
                        lastTop = "";
                        continue;
                    }
                    long now = android.os.SystemClock.elapsedRealtime();
                    if (!top.equals(lastTop)) {
                        lastTop = top;
                        since = now;
                        lastNote = 0;
                        continue;
                    }
                    if (now - since >= 3000 && (lastNote == 0 || now - lastNote >= 1000)) {
                        lastNote = now;
                        StringBuilder sb = new StringBuilder();
                        for (int i = 0; i < st.length && i < 36 && sb.length() < 2400; i++) {
                            if (i > 0) sb.append(" <- ");
                            sb.append(st[i].getClassName()).append('#')
                                    .append(st[i].getMethodName()).append(':')
                                    .append(st[i].getLineNumber());
                        }
                        write(ts() + " [HANG] +" + (now - start) + "ms held=" + (now - since)
                                + "ms state=" + main.getState() + " top=" + top + " | " + sb);
                        notes++;
                    }
                } catch (Throwable ignored) {
                }
            }
        }, "bb-main-wd");
        t.setDaemon(true);
        t.start();
    }

    private static void openTarget(Context context) {
        String fileName = "blackbox_trace_" + Process.myPid() + "_"
                + new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date()) + ".txt";

        // 1) MediaStore Download/logs —— 与 startLogcat 同一通道，已验证用户可取到
        if (context != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            try {
                ContentValues values = new ContentValues();
                values.put(MediaStore.Downloads.DISPLAY_NAME, fileName);
                values.put(MediaStore.Downloads.MIME_TYPE, "text/plain");
                values.put(MediaStore.Downloads.RELATIVE_PATH,
                        Environment.DIRECTORY_DOWNLOADS + "/logs");
                Uri uri = context.getContentResolver()
                        .insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri != null) {
                    OutputStream os = context.getContentResolver().openOutputStream(uri);
                    if (os != null) {
                        sWriter = newWriter(os);
                        sTargetDesc = "MediaStore " + uri;
                        return;
                    }
                }
            } catch (Throwable t) {
                Slog.w(TAG, "MediaStore trace open failed: " + t);
            }
        }

        // 2) 公共 Download/logs 直写（Q+ 可能被 scoped storage 拒绝，Q 以下主力通道）
        try {
            File dir = new File(Environment.getExternalStoragePublicDirectory(
                    Environment.DIRECTORY_DOWNLOADS), "logs");
            if (dir.exists() || dir.mkdirs()) {
                File f = new File(dir, fileName);
                sWriter = newWriter(new FileOutputStream(f, true));
                sTargetDesc = "file " + f.getAbsolutePath();
                return;
            }
        } catch (Throwable ignored) {
        }

        // 3) 应用私有目录兜底
        try {
            File base = context != null ? context.getExternalFilesDir(null) : null;
            if (base == null) {
                base = new File(Environment.getExternalStorageDirectory(),
                        "Android/data/top.niunaijun.blackbox/files");
            }
            File dir = new File(base, "logs");
            if (dir.exists() || dir.mkdirs()) {
                File f = new File(dir, fileName);
                sWriter = newWriter(new FileOutputStream(f, true));
                sTargetDesc = "file " + f.getAbsolutePath();
            } else {
                sTargetDesc = "(all targets failed)";
            }
        } catch (Throwable t) {
            sTargetDesc = "(all targets failed: " + t + ")";
        }
    }

    private static PrintWriter newWriter(OutputStream os) {
        return new PrintWriter(new BufferedWriter(new OutputStreamWriter(os, java.nio.charset.StandardCharsets.UTF_8), 8192), false);
    }

    private static void installUncaughtWrapper() {
        try {
            final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
            Thread.setDefaultUncaughtExceptionHandler((t, e) -> {
                try {
                    logCrash(t, e);
                } catch (Throwable ignored) {
                }
                if (prev != null) {
                    prev.uncaughtException(t, e);
                } else {
                    System.err.println("FATAL EXCEPTION in thread " + t.getName());
                    e.printStackTrace();
                }
            });
        } catch (Throwable t) {
            Slog.w(TAG, "uncaught wrapper install failed: " + t);
        }
    }

    private static void installShutdownHook() {
        try {
            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                StringBuilder sb = new StringBuilder();
                sb.append(ts()).append(" [SHUTDOWN] hook ran, pid=").append(Process.myPid());
                // System.exit() 的调用线程此刻阻塞在 Shutdown.exit，在线程快照里找它
                try {
                    Map<Thread, StackTraceElement[]> all = Thread.getAllStackTraces();
                    boolean found = false;
                    for (Map.Entry<Thread, StackTraceElement[]> en : all.entrySet()) {
                        StackTraceElement[] st = en.getValue();
                        if (st == null) {
                            continue;
                        }
                        for (StackTraceElement el : st) {
                            String s = el.toString();
                            if (s.contains("Shutdown.exit") || s.contains("Runtime.exit")
                                    || s.contains("System.exit") || s.contains("VMRuntime")) {
                                found = true;
                                sb.append("\n[EXIT-STACK] thread=").append(en.getKey().getName())
                                        .append("#").append(en.getKey().getId());
                                for (StackTraceElement e2 : st) {
                                    sb.append("\n    at ").append(e2);
                                }
                                break;
                            }
                        }
                    }
                    if (!found) {
                        sb.append("\n[SHUTDOWN] no explicit exit frame found (normal exit or Runtime.halt)");
                    }
                } catch (Throwable ignored) {
                }
                write(sb.toString());
            }, "bb-trace-shutdown"));
        } catch (Throwable t) {
            Slog.w(TAG, "shutdown hook install failed: " + t);
        }
    }

    private static void write(String line) {
        synchronized (sLock) {
            if (sWriter != null) {
                sWriter.println(line);
                sWriter.flush();
            } else if (sPreLines.size() < PRE_LINE_CAP) {
                sPreLines.add(line);
            }
        }
    }

    private static String ts() {
        return new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US).format(new Date());
    }
}
