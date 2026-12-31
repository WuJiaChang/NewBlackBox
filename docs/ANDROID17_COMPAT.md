# Android 17 (API 37) 兼容移植说明

> 分支：`feat/android-17-compat` ｜ 基线：main @ 89b5983（v4.0.0）
> 状态：**源码级移植完成，待真机验证**。本文档记录断点分析、补丁清单与验证计划。

## 1. 背景

Android 17（代号 Cinnamon Bun，API 37，2026-06-16 发布）对"重反射 + 动态加载 +
Hook"类框架收紧了多处限制。NewBlackbox 作为基于 VirtualApp 的应用虚拟化容器，
受影响最大的是 **Activity 启动代理链路** 与 **动态代码加载** 两处。

另外 Android 16 (API 36) 已先行破坏 VA 系容器的启动代理（社区 fork
AtomicCedar/BlackBox 的修复记录：`HCallbackProxy` 空指针、`LaunchActivityItem`
换入失效导致启动死循环），本次移植一并覆盖。

## 2. Android 17 关键变化 → 本项目影响

| 变化 | 门控条件 | 对 NewBlackbox 的影响 | 对策 |
|---|---|---|---|
| `ClientTransaction` 事务项迁移到 `mTransactionItems`，`mActivityCallbacks` 废弃（`@UnsupportedAppUsage(maxTargetSdk=UDC)`，部分 17 构建移除） | 隐藏 API 策略 | `HCallbackProxy.getLaunchActivityItem()` 拿到 null → 代理 Activity 启动死循环 | ✅ 补丁 1：三级回退查找（`mActivityCallbacks` → `mTransactionItems` → 反射扫描） |
| `ClientTransaction#mActivityToken` 废弃，17 可能移除 | 隐藏 API 策略 | token 为 null → NPE / 任务栈记录失败 | ✅ 补丁 2：从 `LaunchActivityItem#mActivityToken` 兜底 |
| final 字段拒绝 `Field.set`（即使 setAccessible） | 部分 targetSdk 37 门控 | 换入 `mIntent`/`mInfo` 失效 | ✅ 补丁 3：`Reflector` 增加 accessFlags/Unsafe 兜底写入 |
| `static final` 不可改（反射抛异常、JNI 直接崩） | targetSdk 37 | 框架内静态状态注入失效 | ✅ 补丁 4：进程 targetSdk 钳制到 36 |
| Safer native DCL：`System.load()` 文件必须只读 | targetSdk 37 | `closecode/Entry` 注入的 `inject.so` 加载失败 | ✅ 补丁 5：加载前置只读 |
| Safer DEX DCL（Android 14 起）：动态 dex/apk 必须只读 | 进程 targetSdk ≥ 34 | guest targetSdk ≥ 34 时（VMRuntime 会翻转进程 targetSdk）APK 拷贝件加载失败 | ✅ 补丁 6：安装拷贝后置只读 |
| `USE_LOOPBACK_INTERFACE`：跨应用 loopback 需双方声明 | targetSdk 37 | 容器本地 socket IPC 被拒 | ✅ 补丁 7：Manifest 声明 |
| MessageQueue 无锁化（反射私有字段会坏） | targetSdk 37 | APM/消息反射类代码 | ✅ 补丁 4 覆盖（钳制后不启用） |
| 16KB 内存页 | 设备硬件 | native so 加载失败 | ✅ 已有：`Android.mk` 已带 `-z,max-page-size=16384` |
| SELinux 域按 targetSdk 拆分（如 `priv_app_36`） | 平台 | 对普通 app 影响小 | 观察 |

## 3. 断点分析（对照 AOSP 源码）

### 3.1 启动代理链路（核心断点）

NewBlackbox 的虚拟 Activity 启动流程：

```
system_server → ApplicationThread.scheduleTransaction(ClientTransaction)
  → H(Handler).EXECUTE_TRANSACTION 消息
  → [HCallbackProxy.handleMessage 拦截]
      → getLaunchActivityItem(clientTransaction)   ← 找到 LaunchActivityItem
      → _set_mIntent/_set_mInfo 换入真实目标        ← 字段换入
      → 重新入队，系统按换入后的 intent 启动代理 Activity
```

对照 AOSP：

- **android16-release** `ClientTransaction`：正式列表已是 `mTransactionItems`；
  `mActivityCallbacks` 仅在 `readFromParcel` 时从 `mTransactionItems` 回填用于
  兼容旧 app，且字段标注 `@UnsupportedAppUsage(maxTargetSdk = UPSIDE_DOWN_CAKE)`。
  → targetSdk ≥ 35 的进程反射该字段会被隐藏 API 策略拦截（返回 null 或抛异常），
  **这就是 16/17 上"启动死循环"的根因**：`mActivityCallbacks` 拿不到 →
  `getLaunchActivityItem` 返回 null → 换入不发生 → 系统启动 stub 自身 → 循环。
- **android16-release** `LaunchActivityItem`：`mIntent`/`mInfo` 仍为非 final
  `@UnsupportedAppUsage` 字段，`execute()` 在执行时才用它们构造
  `ActivityClientRecord` —— 只要能找到 item 并换入字段，机制仍然成立。
- `preExecute()`（binder 线程）只做统计与配置处理，**不消费 intent**，
  因此在 H 回调里换入仍然来得及。

### 3.2 VMRuntime.setTargetSdkVersion 的连带风险

`BActivityThread.bindApplication` 会把进程 targetSdk 翻转为 **guest 的 targetSdk**。
guest 若 targetSdk=37，整个共享进程（含框架自身代码）都会落入 37 的加固规则
（static final 不可改、System.load 只读校验等）。本次移植将其钳制到 36。

## 4. 补丁清单

| # | 文件 | 修改 |
|---|---|---|
| 1 | `Bcore/.../fake/service/HCallbackProxy.java` | `getLaunchActivityItem` 三级回退：`mActivityCallbacks` → `mTransactionItems` → 全字段反射扫描；`findLaunchActivityItem` 改用 `isInstance` 匹配；`handleMessage` 整体 try/catch，失败时透传消息而非崩溃 |
| 2 | `Bcore/.../fake/service/HCallbackProxy.java` | 新增 `resolveActivityToken`：`ClientTransaction#mActivityToken` 失败时从 `LaunchActivityItem#mActivityToken` 兜底；`getTaskForActivity` 空 token 防护 |
| 3 | `black-reflection/.../utils/Reflector.java` | `set()` 失败后尝试摘除 ART `Field.accessFlags` 的 FINAL 位重试，再退化 `sun.misc.Unsafe.putObject/putInt/putLong/putBoolean` |
| 4 | `Bcore/.../app/BActivityThread.java` | Android 17 上把 `VMRuntime`/`Compatibility` 的 targetSdk 钳制到 `BuildCompat.MAX_SAFE_TARGET_SDK(36)`，带日志 |
| 5 | `Bcore/.../closecode/Entry.java` | `System.load` 前 `setReadOnly()`（Android 17 native DCL） |
| 6 | `Bcore/.../pm/BPackageManagerService.java` | URI 安装拷贝 APK 后 `setReadOnly()`（Safer DCL） |
| 7 | `app/src/main/AndroidManifest.xml` | 声明 `USE_LOOPBACK_INTERFACE`、`ACCESS_LOCAL_NETWORK` |
| 8 | `black/.../servertransaction/ClientTransaction.java` | 反射接口补 `mTransactionItems` |
| 9 | `black/.../servertransaction/LaunchActivityItem.java` | 反射接口补 `mActivityToken` |
| 10 | `Bcore/.../utils/compat/BuildCompat.java` | 新增 `isUpsideDownCake/isVanillaIceCream/isBaklava/isCinnamonBun`、`MAX_SAFE_TARGET_SDK` |
| 11 | `build.gradle` / `gradle.properties` | `compileSdk 35 → 37`（`android.suppressUnsupportedCompileSdk=37`） |

**targetSdk 策略**：保持 `targetSdkVersion = 28` 不变 —— 容器类应用不上 Play，
低 targetSdk 可以继续享受隐藏 API 宽容列表与兼容性豁免，是当前最稳的组合。
等 37 系加固逐项适配后再考虑上移。

## 5. 真机验证计划

前置：Android 17 设备（Pixel 系已获 2026-06/09 更新，或 AVD API 37）。

1. **构建**：Android Studio（SDK 37 + NDK 29），`./gradlew assembleDebug`。
2. **冒烟**：安装宿主 → 克隆任意 APK → 启动虚拟应用。
   - 预期：不再出现 stub Activity 启动死循环 / `HCallbackStub` NPE；
   - logcat 过滤 `HCallbackStub`：若见 `mActivityCallbacks unavailable` +
     `recovered via reflective scan`，说明走了 16/17 新回退路径，属预期。
3. **回归**（Android 14/15/16 各一台）：克隆启动、多开、Service/Provider、
   文件读写、WebView（注意历史 issue #35 与本次无关）。
4. **targetSdk 钳制验证**：克隆一个 targetSdk=37 的应用，
   确认 logcat 出现 `Clamp process targetSdk 37 -> 36`，且应用可启动。
5. **DCL 验证**：克隆 targetSdk=34+ 的应用并启动，确认无
   `ClassNotFoundException`/dex 拒绝加载（APK 拷贝件已只读）。
6. **16KB 页设备**（Pixel 8+ 开启 16KB 模式）：确认 `libblackbox.so` 正常加载。

## 6. 已知缺口（非本次范围，需后续处理）

- **WebView hook 失效**（issue #35，`WebViewProxy.getWho()` 返回 null）——历史 bug；
- **Fake Location 不工作**（issue #33）——历史 bug；
- **IActivityClientController 代理**（`checkActivityClient`）仅在 Android 11 分支生效，
  32+ 走 LaunchActivityItem 换入路径，17 上如有 `ActivityClientRecord` 早绑定问题需复查；
- **native 层**（`JniHook`/`Dobby`/`xdl`）在 API 37 的 ART 内部结构适配未验证，
  `api_level >= __ANDROID_API_Q__` 的分支理论上前向兼容，但 ART 符号变动需真机确认；
- **guest targetSdk=37 的行为差异**：被钳制的进程 targetSdk 会使 guest 无法启用
  37 新行为（如 MessageQueue 无锁化）。如需完全还原，需先完成框架自身的
  targetSdk 37 审计后放开 `MAX_SAFE_TARGET_SDK`；
- 若 Android 17 QPR 后续把 `LaunchActivityItem.mIntent/mInfo` 改为真 final 且
  `accessFlags`/`Unsafe` 路径均被封堵，需改用 JNI `SetObjectField` 旁路（预留方案）。

## 7. 参考

- AOSP `frameworks/base` android16-release：
  `core/java/android/app/servertransaction/{ClientTransaction,LaunchActivityItem}.java`
- Android 17 行为变更（targetSdk 37）：developer.android.com/about/versions/17/behavior-changes-17
- Magisk #10224：Android 17 SELinux `priv_app_36` 域拆分
- 社区参考：AtomicCedar/BlackBox（Android 16 启动死循环修复）

## 第三层修复：ServiceConnection 三参默认方法（2026-12-11）

真机 trace（黑匣子）定位的第三个崩溃层：Android 16/17 起 `LoadedApk$ServiceDispatcher.doConnected`
调用新增的 `ServiceConnection.onServiceConnected(ComponentName, IBinder, IBinderSession)` 三参默认方法。
BindServiceCommon 会把 `ServiceDispatcher.mConnection` 换成 ServiceConnectionDelegate，而后者未实现
`android.content.ServiceConnection` → invoke-interface 直接 `IncompatibleClassChangeError`（首个
bindService 即崩，表现为"启动画面后几秒闪退"）。同类问题见 Unity JNIBridge NoSuchMethodError
（Windstock64/Gear.Club）、Xposed 模块 ServiceConnectionFix。

修复（commit 见 git log）：
1. ServiceConnectionDelegate 实现 android.content.ServiceConnection 四方法；
2. BindServiceCommon 换 mConnection 前取出应用原始连接，交代理保存；
3. doConnected 三参默认方法自动转发到两参实现后，代理显式以旧签名转发应用原始连接
   （兼容应用侧旧式动态代理）；组件名统一用虚拟服务真实 ComponentName。

## 第四层：加固壳自杀对抗 SelfGuard（2026-12-11）

com.mobile.zcfwnew（爱加密加固，libijmdetect-drisk.so）在 Application 初始化时做进程内注入检测，
随后 kill(getpid(), SIGKILL) 自杀（真机 dumpsys exit-info: exit_self status=9，0.8s 一轮无限重启循环）。
Java 层 [CRASH]/[SHUTDOWN] 均不触发——SIGKILL 自杀绕过一切 Java 钩子。

SelfGuard（Hook/SelfGuardHook.cpp，Dobby）：
1. 拦截 kill/tgkill/abort/exit/_exit 的"杀死自己"调用 → 记录调用者堆栈后吞掉，进程存活；
2. pthread_create 记录线程起点「模块+偏移」+创建者堆栈 → 识别 drisk 检测线程（已知固定偏移）；
3. SIGSEGV/SIGABRT 等信号兜底记录后按默认重抛；
4. 日志三路：logcat、Android/data/.../files/logs/native_log.txt、JNI 回调进黑匣子 trace。

已知业界对抗：hook pthread_create 按模块+偏移选择性放行检测线程（电子税务局 App 逆向笔记）。

## 第五层：seccomp v7 后 EnvUnsafeQuit 诊断（2026-12-17）

真机复测确认 seccomp v7 已生效（`which su` 不再收到 SIGSYS），相机权限与 CameraService 均正常
（`ctxCamPerm=GRANT`、`hostCamPerm check=0 pm=0 appOp=0`、`ids=2`），但 `CmftLiveMainActivity`
在 resumed 后 0.5–3.4s 内仍以 `quitCode=EnvUnsafeQuit` 结束，未打开相机。

新增最小诊断（定位 SDK 环境风控判定点）：
1. `IActivityClientProxy` / `ActivityManagerCommonProxy` 的 `finishActivity` 钩子记录应用侧
   Java 调用栈 `[ACT] finish caller: ...`（含 `com.cmft.jklive` 帧）；
2. `AppInstrumentation` 启动 `bbox-stk` 采样线程：每 150ms 抓取各线程栈，只保留
   `com.cmft.` / `com.mobile.` / `com.iwhalecloud.` 帧，帧集合变化时落盘 `[STK] +Nms ...`，最多 20 秒。

### 第六层日志判读结论（2026-12-17，trace 31053）

- 相机链路已通：`[CAM] probe jklive ctxCamPerm=GRANT`、`ids=2`，`[STK]` 采到
  `com.cmft.jklive.view.CameraRenderer#onDrawFrame:7`，UI 已显示「请将面部对齐到人脸框」，
  说明预览帧已渲染；首次退出发生在 resumed 后约 0.45s（第二次重试约 0.3s）。
- 退出方式：SDK `setResult(0, Intent{quitCode=EnvUnsafeQuit})` + `finish()`，
  `HCallbackStub` 事务为 `PauseActivityItem{finished=true}` + `ActivityResultItem`。
- **finish 调用栈没抓到**：`[ACT] finish caller` 只有 16:19:00 两条，来自 BlackBox 自己的
  `BActivityThread#lambda$finishActivity$1`（经 `ActivityManagerCompat`/`IActivityManager` 钩子），
  没有任何 `com.cmft.*` 帧。原因：Android 14+ 的 `Activity.finish()` 走
  `ActivityClient.getInstance().finishActivity()` → `IActivityClientController.finishActivity`
  （缓存字段 `ActivityClient$ActivityClientControllerSingleton.mKnownInstance`），
  而 `HCallbackProxy.checkActivityClient()` 只写在 `else if (BuildCompat.isS())` 分支，
  API 37 上 `isTiramisu()` 先命中，该分支成死代码；`IActivityClientProxy.inject()` 也只写
  `Singleton.mInstance`，对 `mKnownInstance` 无效 → 代理从未生效。
- `[ENV]` 快照暴露的环境面（后续需处理）：`/proc/self/maps` 含 18 行 `blackbox`
  （首行 `dalvik-classes.dex extracted ... top.niunaijun.blackbox .../base.apk`）；
  `/data/data/top.niunaijun.blackbox`、`/data/user/0/top.niunaijun.blackbox` exists=true；
  guest 的 `dataDir/filesDir/cacheDir` 路径含
  `/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew`；
  退出前 SDK 侧读到 `libc: Access denied finding property "ro.debuggable"/"ro.secure"`；
  `VirtualSpoof enabled=0`（属性不伪装）。
- 本次修复：`HCallbackProxy.handleLaunchActivity()` 的 Tiramisu+ 分支补调
  `checkActivityClient()`；`IActivityClientProxy.inject()` 同时写 `mInstance` 与
  `mKnownInstance`；新增 `finishActivityAffinity` 钩子；版本标记升到 `20261217j`。
  下次真机复测应能在 trace 里看到含 `com.cmft.jklive` 帧的 `[ACT] finish caller`。

### 第七层日志判读结论（2026-12-17，trace 21522）

- 本次复测（build `20261217j`）：`CmftLiveLoadingActivity` → `CmftLiveMainActivity`，
  17:09:23.969 resumed → 17:09:24.102 相机探测（`ctxCamPerm=GRANT`、`ids=2`）→
  17:09:24.754 destroy，`extras= quitCode=EnvUnsafeQuit`，存活约 0.78s。
- **`[ACT] finish caller` 仍然只有两条**（17:09:04.564/.567，来自 BlackBox 自己的
  `BActivityThread#lambda$finishActivity$1`），SDK 的 `finish()` 依然没有经过钩子。
  说明上一层的修复并未让 `IActivityClientProxy` 真正在位，两条可能路径：
  1. `IActivityClientProxy.isBadEnv()` 写死返回 `false`，`AppInstrumentation.checkActivity()`
     里的 `HookManager.checkEnv()` 永远不重装；而 `HCallbackProxy` 里的 `checkActivityClient()`
     位于 `stubRecord.mActivityInfo != null` 分支内，guest 进程启动真实 Activity 时
     intent 已是真实 intent、`activityInfo == null`，该分支根本不执行；
  2. system server 在 bind 之后调用 `ActivityClient.setActivityClientController()`，
     把 `mKnownInstance` 覆盖回真实控制器，启动期注入的代理被静默顶掉。
- **新增的进程闪退（重要）**：`EnvUnsafeQuit` 退出后约 8.5s（约 17:09:33.26）发生 native 崩溃，
  logcat 只留下 `libc: failed to connect to tombstoned: Permission denied`、
  `missing crash_dump_fallback() in selinux policy?`、
  `libunwindstack: Unwinding thread 21560: Timeout waiting for ucontext`，
  随后 guest trace 在 17:09:37.383 戛然而止（无 `[CRASH]`/`[SHUTDOWN]`，符合 native 信号死亡）。
  SelfGuard 的 `sg_signal_handler` 把致命信号写进 `native_log.txt`（`[SIGNAL] sig=...`，
  信号处理器内不能走 JNI，所以 trace 里看不到）——下次复测需同时取
  `Android/data/top.niunaijun.blackbox/files/logs/native_log.txt`。

本次修改（build `20261217k`）：
1. `IActivityClientProxy.isBadEnv()` 改为真实校验：`getActivityClientController()` 不是
   `Proxy` 或不是当前代理实例即返回 `true` → `AppInstrumentation.checkActivity()` 每次
   Activity 创建（早于 onResume）都会触发 `checkEnv` 重装；
2. `IActivityClientProxy.injectHook()` 增加「已是在位代理则跳过」防重复包裹，并写
   `[HOOK] aclient inject mInstance=... mKnown=... active=<cls> activeIsProxy=...` 到 trace；
3. `HCallbackProxy.checkActivityClient()` 收敛为 `HookManager.get().checkEnv(IActivityClientProxy.class)`；
4. `HookManager.injectAll()` 捕获 `Throwable`（此前 `Error` 会逃出循环、中断后续 hook 安装）
   并把失败写入 `[HOOK] fail <Proxy> <err>`；
5. `IActivityClientProxy` 增补 `finishSubActivity` 钩子，`[ACT] finish caller` 带来源方法名；
6. `bbox-stk` 采样间隔 150ms → 60ms（覆盖约 19s），避免漏掉 <150ms 内同步完成的判定；
7. SelfGuard `[SIGNAL]` 区分 fatal / swallowed；版本标记升到 `20261217k`。

### 第八层日志判读结论（2026-12-17，trace 16200 / server 14945、18429）

- 本次复测（build `20261217k`，guest pid 16200，宿主 `com.mobile.zcfwnew`）：
  **没有崩溃**。trace 16200 全程无 `[CRASH]` / `[SHUTDOWN]` / `[SIGNAL]`，
  17:25:42.529 正常 `[ACT] destroy HomeActivity` 收尾；上一轮（trace 21522）的 native 信号崩溃
  未复现（SelfGuard 自杀拦截与 seccomp 过滤在本轮生效，不再误杀子进程/自身）。
- 两次活体认证流程仍以 `quitCode=EnvUnsafeQuit` 退出：
  - 第 1 次：17:25:07.382 启动 `CmftLiveLoadingActivity` → 10.690 `CmftLiveMainActivity` create
    → 11.218 `[STK] CameraHelper#startPreview`（相机预览确实启动了）→
    12.216 destroy MainActivity（`resultCode=0 extras= quitCode=EnvUnsafeQuit`）→ 12.391 destroy LoadingActivity；
  - 第 2 次：17:25:26.788 LoadingActivity → 30.085 MainActivity → 33.382 `[CAM] probe ids=2` →
    36.012 destroy MainActivity（`EnvUnsafeQuit`）→ 36.177 destroy LoadingActivity。
- **`[HOOK] aclient ...` 只出现在 server（`:black`）trace 14945/18429 里，guest trace 16200 一行都没有**；
  原因不是注入失败被看到，而是**日志被吞**：`HookManager.init()` 在宿主 `App.attachBaseContext`
  里执行（`BlackBoxCore.doAttachBaseContext`），而 `CrashFileReporter.install()` 在
  `BActivityThread.handleBindApplication()` 里才打开 trace 文件（trace 16200 第 1 行 17:24:31.220 才是 `[BOOT]`），
  此前 `CrashFileReporter.write()` 遇到 `sWriter == null` 直接丢弃 → guest 侧 `injectHook()` 的
  `[HOOK] aclient inject ...` / `[HOOK] fail ...` 全部丢失。server 进程里 `installServer()`
  在 `doAttachBaseContext` 内先于 `HookManager.init()` 执行，所以 server trace 能看到 `[HOOK]` 行。
- `[ACT] finish caller(finishActivity)` 在 guest trace 里仍只有 17:24:48.855/.858 两条，来自
  BlackBox 自身的 `BActivityThread#lambda$finishActivity$1` → `ActivityManagerCompat.finishActivity`
  → `IActivityManager.finishActivity`（`ActivityManagerCommonProxy` 钩子），
  **不能证明 `IActivityClientProxy` 在位**；SDK 的 `finish()` 依然没被 `IActivityClientController`
  代理捕获。可能原因收敛为：
  1. `IActivityClientProxy` 在 guest 进程 `HookManager.init()` 时注入抛错（被 `injectAll` 的 Throwable
     捕获，但 note 被吞），或 `injectHook()` 在 `getWho()` 阶段就返回/异常；
  2. 代理曾装成功，但 `HookManager.init()` 在注册点之前被某个代理构造器异常中断，`mInjectors`
     里根本没有 `IActivityClientProxy` → `AppInstrumentation.checkActivity()` 的 `checkEnv()` 静默 no-op；
  3. 代理在位但 SDK 结束 Activity 未走 `ActivityClient.finishActivity`。

本次修改（build `20261217l`）：
1. `CrashFileReporter` 增加 install 之前的 trace 行缓冲（上限 500 行），`install()`/`installServer()`
   打开文件后 `flushPre()` 回放 → guest 进程启动阶段的 `[HOOK]` 日志不再丢失；
2. `IActivityClientProxy` 新增 `probe(where)`（输出 `ctl=<类> isProxy sameAsOurs known=... black/server`）
   与 `ensureInstalled(where)`（不依赖 HookManager 注册表，controller 不是本代理就直接 `injectHook()`）；
3. `BActivityThread.handleBindApplication()` 在 `CrashFileReporter.install()` 之后立即调用
   `probe("bind-before")` → `ensureInstalled("bind")` → `probe("bind-after")`；
   `AppInstrumentation.checkActivity()` 在 `checkEnv()` 后补 `ensureInstalled("create")` + `probe("create")`；
4. `HookManager.init()` 把 `IActivityClientProxy` 的注册提前到 `IActivityManagerProxy` 之后，
   避免后续代理构造器抛错导致它进不了注册表；`BlackBoxCore.doAttachBaseContext()` 给
   `HookManager.get().init()` 包 try/catch 并写 `[HOOK] init EX ...`；
5. 版本标记升到 `20261217l`。

下次真机复测看 trace 头部（`[BOOT]` 之后紧跟的回放行）：
- 有 `[HOOK] aclient inject ...` → 注入成功；看 `probe[bind-after]` 的 `isProxy`/`sameAsOurs`；
- 有 `[HOOK] fail IActivityClientProxy ...` 或 `[HOOK] init EX ...` → 直接给出失败原因；
- `probe[...] ctl=...$Stub$Proxy isProxy=false sameAsOurs=false` → 说明被 framework 换回真实控制器，
  而 `ensureInstalled` 后的 `probe[bind-after]` 应变成 `isProxy=true sameAsOurs=true`；
- 若 `probe` 显示 `isProxy=true sameAsOurs=true` 但 SDK finish 仍无 `[ACT] finish caller` →
  说明该 SDK 不走 `ActivityClient.finishActivity`，下一轮改在 `AppInstrumentation.callActivityOnDestroy`
  里抓 `finish()` 前后的 SDK 栈（或在 `onPause` 时采样 `getIntent()/isFinishing()` 变化）。

### 第九层日志判读结论（2026-12-17，trace 30649 / server 28796、946，build 20261217l）

- 本次复测（build 20261217l，guest pid 30649 = 宿主 `top.niunaijun.blackbox:p0` 进程，宿主 App `com.mobile.zcfwnew`）：
  **未崩溃**（无 `[CRASH]`/`[SIGNAL]`/`[SHUTDOWN]`，trace 结束于 17:53:47.485 的 FEED dump）。
- **上一轮（20261217l）的 trace 缓冲与探针生效**：
  - `[BOOT]` 之后紧跟回放了 install 之前缓冲的 `[NATIVE] [HOOK] aclient inject ...`、
    `injectHook ok ... $Proxy24 isProxy=true`；
  - `probe[bind-before]/[bind-after]`、以及每次 Activity 创建的 `probe[create]` 全部是
    `ctl=$Proxy24 isProxy=true sameAsOurs=true known=$Proxy24 hasInst=true black=true server=false`
    → **`IActivityClientProxy` 确实已装在位、且 framework 的 `getActivityClientController()` 返回的就是它**。
- 但 **`[ACT] finish caller` 仍然只有 17:53:07.183/.187 两条**（BlackBox 自己
  `BActivityThread#lambda$finishActivity$1` → `ActivityManagerCompat` → `IActivityManager` 钩子），
  而且这次不止 jklive：**SplashActivity（17:52:44.547 destroy）、LoginActivity、HomeActivity、
  CmftLiveMainActivity、CmftLiveLoadingActivity 全部是正常 `Activity.finish()` 路径结束，
  没有一条命中 `IActivityClientProxy` 的钩子**。`IActivityManager` 的 `startActivity` 钩子
  （`[ACT] start ...`）却每条都命中 → 代理机制本身没问题，问题只出在 `IActivityClientController` 这一条链路。
  → 数据面（字段 = 我们的代理）已证实，**调用面（framework 真的调到 $Proxy24 吗）未被证实**：
  怀疑 framework 的 `ActivityClient.getActivityClientController().finishActivity(...)`
  被 ART AOT/JIT 去虚化成直调 `IActivityClientController$Stub$Proxy`，绕过了动态代理。
- 本次活体流程时间线：
  - 17:53:14.150 `CmftLiveLoadingActivity` create（token=XPQ-cmit-coop-7ae3c5d38b1847a5aec0cde110c52ca2）
    → 18.131 start `CmftLiveMainActivity` → 18.352 create（此时 main thread 在 onCreate 里阻塞约 3s：
    `[STK]` 依次为 onCreate → `CmftUtils#copyFileFromAssets` → `CmftPoseNative#nativePoseInitMap`）
    → 21.401 700ms 延时探针才被主线程执行（`ctxCamPerm=GRANT`、`hostCamPerm check=0 pm=0 appOp=0`、`ids=2`）
    → 21.410 `HCallbackStub` 收到 `PauseActivityItem{finished=true}` + `ActivityResultItem{request=10010,result=0,data=Intent}`（17:53:21.459 DestroyActivityItem）
    → 21.438 `[STK]` 采到 `Sm2Util#sm3hash ← ... ← CmftLiveManage$1#onEvent:259 ← CmftLiveLoadingActivity#onActivityResult`
    → 24.391 `[ACT] destroy CmftLiveMainActivity extras= quitCode=EnvUnsafeQuit`（主线程被 onActivityResult 里的
    SM2/网络阻塞约 3s，destroy 事务 24.39 才处理）→ 24.583 destroy CmftLiveLoadingActivity；
    **本次 `CmftLiveMainActivity` 没有采到 `CameraHelper#startPreview`**（上一轮 16200 有），
    即 onCreate 同步阶段（block 3s）结束后立即 setResult+finish，相机预览根本没起来。
- 结论：SDK 在 `CmftLiveMainActivity.onCreate` 末尾（`nativePoseInitMap` 返回后极短时间内）
  同步 `setResult(0, Intent{quitCode=EnvUnsafeQuit}) + finish()`；60ms 的 `[STK]` 采样、
  以及 binder 边界钩子都没抓住那一瞬。

本次修改（build `20261217m`，纯诊断、不改变行为）：
1. `IActivityClientProxy` 覆写 `invoke()` 加调用计数 `sInvokeCount`（`invokeCount()`），
   首次 30 次调用逐条写 `[HOOK] aclient invoke#N <method> argc=.. thr=..`，第 31–300 次里
   名字含 finish 的写 `aclient invoke FINISH ...`；`probe()` 行增加 `invoked=N`；
   `[ACT] destroy` 行增加 `finishing=.. aclientInvoked=..`，destroy 时再 `probe("destroy")`；
2. `AppInstrumentation` 新增 `callActivityOnResume/OnPause/OnStop` 覆写，各写一条
   `[ACT] resume|pause|stop <Activity> finishing=.. aclientInvoked=..` 到 trace；
3. `AppInstrumentation` 新增主线程高频栈采样 `bbox-ft`（2ms/次、覆盖 ~14s、上限 120 条）：
   从旁路线程 `Looper.getMainLooper().getThread().getStackTrace()`，只保留含
   `com.cmft./com.mobile./com.iwhalecloud.` 帧或 `android.app.Activity#finish*/setResult` 帧的栈，
   签名变化即写 `[FT] +Nms <frames> | top=<top frame>`，专门抓 `setResult+finish` 那一瞬的 SDK 调用链；
4. 版本标记升到 `20261217m`。

下次复测看 trace：
- `probe[create]/[destroy]` 的 `invoked=` 和 `[HOOK] aclient invoke#1...`：
  - 若整场 `invoked=0` → framework 调用面完全绕过代理（AOT 去虚化实锤），后续改用
    非代理路径（`[FT]` 采样定位 SDK 判定点，或 native ArtMethod 替换）；
  - 若 `invoked>0` 但方法名里没有 `finishActivity` → 看实际调用名，补对应 `@ProxyMethod`；
- `[FT]` 行：应能看到 `CmftLiveMainActivity#cmlive... <- CmftLiveMainActivity#onCreate` 这类
  调用链（以及 `ACT#finish/setResult` 帧），直接给出 `EnvUnsafeQuit` 的判定方法。

### 第十层日志判读结论（2026-12-18，trace 9293 / server 7026、12069，build 20261217m）

- 本次复测（build `20261217m`，guest pid 9293 = 宿主 `top.niunaijun.blackbox:p0`，宿主 App `com.mobile.zcfwnew`）：
  **未崩溃**（无 `[CRASH]`/`[SIGNAL]`/`[SHUTDOWN]`），trace 于 09:03:28.546 `[FEED] dump round=13` 截断
  （未等到 Cmft 两个 Activity 的 destroy 事务，故本轮 trace 里看不到 `EnvUnsafeQuit` 的 extras）。
- **上一轮的两个悬案同时有答案：**
  1. **调用面没有绕过代理**：`[HOOK] aclient invoke#1 ...` 到 `#30` 逐条命中，
     后续 `probe[create]/[destroy]` 的 `invoked=` 从 1 一路涨到 75+；
     `finish` 相关调用也全部进了代理（`aclient invoke FINISH ...`）。
     不存在“ART AOT 去虚化把调用绕开 $Proxy24”的情况。
  2. **真正的问题：Android 17（vivo API 37）上 `Activity.finish()` 走的不是 `finishActivity`，
     而是 `IActivityClientController.finishActivityWithKeyEvent`（argc=5）**。
     整场 trace 里 `finishActivity` 一次都没有出现，`finishActivityWithKeyEvent` 出现了 8 次
     （Splash 47.981、Login 04.393/04.468/04.688、jklive 27.165/27.521/27.531 等）。
     我们只钩了 `finishActivity` / `finishActivityAffinity` / `finishSubActivity`，
     所以：调用栈永远抓不到（`[ACT] finish caller` 只剩 BlackBox 自己的 `IActivityManager` 路径）、
     `BActivityManager.onFinishActivity(token)` 也没被调到。
- 本轮时间线（宿主机 09:02:47 起，进程 9293）：
  - 47.154 `[BOOT]` + `[VER] 20261217m`；47.160/47.161 `probe[bind-before/bind-after] invoked=0`；
  - 47.467 SplashActivity create → 47.981 `invoke#10 finishActivityWithKeyEvent` → 49.002 destroy Splash（正常）；
  - 04.393/04.468/04.688 Login/Home/Splash 流转，全部正常 destroy；
  - 10.135 start `CmftLiveLoadingActivity` → 10.197 create（token=XPQ-cmit-coop-935fd1be11f647e89a20c6dd98000fd2）
    → `[FT]` 10.265–10.351 `onCreate` → `cmlive000O00000oo`（重试签名的 SM2 计算）；
  - 21.172 LoadingActivity resume；21.520 start `CmftLiveMainActivity`；21.642 pause Loading；
    21.686 MainActivity create；21.585–21.627 `[CAM]` 探针（`ctxCamPerm=GRANT`、`hostCamPerm check=0 pm=0 appOp=0`、`getConcurrentCameraIds`、`ids=2`）；
  - `[FT]` 21.709–21.840：MainActivity.onCreate（`FaceGraphicView#initView`、onCreate:499/647/663、
    `onCreate:688` → `copyDirectoryFromAssets/copyFileFromAssets` → `CmftPoseNative#nativePoseInitMap`），
    最后一条 21.840 `BinderProxy#pingBinder`；
  - 21.840 → 27.077 主线程阻塞约 5.2s（nativePoseInitMap/后续初始化），**`bbox-ft` 采样窗口在 24.25s 已到期**
    （LoadingActivity create 起 14s），因此 27.165 的 finish 瞬间没有 `[FT]` 采样；
  - 27.077 MainActivity resume → **27.165 `invoke FINISH finishActivityWithKeyEvent #78`**
    （resume 后仅 88ms）→ 27.457–27.459 又一次 `[CAM] probe ids=2` →
    27.481 `[ACT] pause ... finishing=true aclientInvoked=79` → 27.521/27.531 再各一次 finishActivityWithKeyEvent →
    27.483 `ActivityResultItem{request=10010, result=0, data=Intent has extras}` 交付给 LoadingActivity →
    27.611 `[ACT] resume HomeActivity`。
  - 本轮没有采到 `CameraHelper#startPreview`：finish 发生在 resume 后 88ms，早于相机初始化。

本次修改（build `20261218a`，纯诊断）：
1. `IActivityClientProxy` 新增 `@ProxyMethod("finishActivityWithKeyEvent")` 钩子 `FinishActivityWithKeyEvent`：
   打印 `aclient finishKeyEvent argc=N args=[...]`（Intent 带 flags/extras、IBinder 打 hash、基本类型打印值），
   调用 `noteFinishCaller("finishActivityWithKeyEvent")` 记录调用栈，并在 `args[0] instanceof IBinder`
   时调用 `BActivityManager.get().onFinishActivity(token)`，最后 `method.invoke(who, args)` 透传；
2. `IActivityClientProxy.invoke()` 增强：任意名字含 `finish` 的调用不再受前 30 次限制，一律写
   `aclient invoke FINISH <name> argc=.. #N thr=..`；对未知 finish 族方法（OEM 定制）额外补
   `noteFinishCaller("invoke:<name>")`；
3. `AppInstrumentation` 的 `bbox-ft` 采样窗口从固定 14s 改为滚动 deadline：每次 jklive 页面
   create 续期 15s（上限 260 条），线程退出后允许下次 create 重启；本轮 MainActivity create 21.686
   会把窗口延到 36.686，覆盖 resume→finish；
4. 版本标记升到 `20261218a (finish-keyevent-hook; ft-window-extend)`。

下次复测直接看：
- 第一条 `[HOOK] aclient finishKeyEvent argc=5 args=[...]`（jklive 的）后面紧跟的
  `[ACT] finish caller(finishActivityWithKeyEvent)` → 直接给出 SDK 调 finish 的调用链与行号；
- `args` 里的 Intent extras（是否 `quitCode=EnvUnsafeQuit`）与 resultCode；
- 若 `[ACT] finish caller` 仍没有 jklive 栈，说明 SDK 不是走 `Activity.finish()`，看 `invoke FINISH`
  的实际方法名与 `args` 再补钩子；
- `[FT]` 在 27.0–27.5s 区间应出现 `ACT#finish` / SDK 帧，对照 `finish caller` 定位判定方法。

### 第十一层日志判读结论（2026-12-18，trace 19391 / server 18193、20953，build 20261218a）

- 本次复测（build `20261218a`，guest pid 19391，宿主 App `com.mobile.zcfwnew`）：
  **finishKeyEvent 钩子生效，SDK 的退出链第一次完整抓到**：
  - `[HOOK] aclient finishKeyEvent argc=5 args=[0=BinderProxy@.., 1=Integer(0), 2=Intent{extras=Bundle[{quitCode=CaptureErrorQuit}]}, 3=Integer(0), 4=Boolean(false)]`
    → `[ACT] finish caller(finishActivityWithKeyEvent): android.app.ActivityClient#finishActivity:247
    android.app.Activity#finish:7896 android.app.Activity#finish:7930
    com.cmft.jklive.view.CameraHelper#startPreview:140
    com.cmft.jklive.view.CameraRenderer#onSurfaceChanged:26
    android.opengl.GLSurfaceView$GLThread#guardedRun:1557`（**09:16:52.128，GLThread 2422**）；
  - 09:16:52.483 main 线程 `CmftLiveLoadingActivity#onActivityResult` 里 `ijiami_cmftlive.NCall#IV`
    间接调 `finish()`（LoadingActivity 自关）；
  - 09:16:52.514 GLThread 再次 `CameraHelper#startPreview:140` → `CaptureErrorQuit`（重复 finish）；
  - 09:16:53.923 main 线程 `CmftLiveMainActivity#onStop` 里又调一次 finish，Intent extras 被改成
    `quitCode=EnvUnsafeQuit`；53.926 destroy MainActivity（最终 trace 里看到的是 EnvUnsafeQuit）；
    54.053 destroy LoadingActivity。
- 摄像头失败点已定位到 SDK 自己：`CameraRenderer.onSurfaceChanged`（GL 线程，resume 后 99ms）
  → `CameraHelper.startPreview:140` 同步判定失败 → CaptureErrorQuit。
  进程内 `[CAM]` 只有我们探针触发的 `addListener/getConcurrentCameraIds`，**SDK 走的不是 Camera2 Java 链路**
  （否则会命中 `ICameraServiceProxy` 的 `call connect`），疑似 Camera1 native 直连。
- **8s 后闪退**（同 trace 21522 的形态）：09:16:54 回到 HomeActivity，09:17:01.4 有 Home 页点击，
  09:17:02.064 main 线程 `libc: failed to connect to tombstoned: Permission denied` +
  `missing crash_dump_fallback() in selinux policy?`，09:17:02.316
  `libunwindstack: Unwinding thread 19431: Timeout waiting for ucontext`，guest trace 于 09:17:06.251
  戛然而止（末段仍是其它线程的 NET/LOC 输出）；无 `[CRASH]/[SHUTDOWN]`，符合致命 native 信号。
  SelfGuard 的 `[SIGNAL]` 只写 native_log.txt（信号处理器内不能走 JNI），trace 里看不到。
- server trace 18193 也止于 09:17:04.222，09:17:23 重启为新 :black 进程 20953。

本次修改（build `20261218b`，纯诊断）：
1. `IActivityClientProxy` 的 `FinishActivityWithKeyEvent` 钩子：解析 args[2] Intent extras，
   出现 `CaptureError` 时起 `bbox-camtest` 线程做 Camera1 自测（`Camera.getNumberOfCameras()` +
   `Camera.open()` + `release()`），把成功/异常类名+message 写 `[HOOK] aclient camselftest ...`；
2. `CrashFileReporter.install()` 打开 trace 后调用 `replayNativeCrash()`：读取
   `Android/data/top.niunaijun.blackbox/files/logs/native_log.txt` 末尾 32KB，把其中的
   `[SIGNAL]/[SELF-KILL]/[SIGNAL-SYSCALL]` 行回放为 `[NLOG]` 写进本次 trace（上限 30 行）
   → 上次进程的 native 崩溃信号直接出现在下次 trace 头部，无需手工导 native_log；
3. `SelfGuardHook.cpp` `sg_signal_handler` 的 `[SIGNAL]` 行增加 `tid=` 与 `pc=`（ucontext pc，
   便于定位崩溃线程/指令地址）；
4. 版本标记升到 `20261218b (cam-selftest; native-log-replay)`。

下次复测看：
- `[HOOK] aclient camselftest ...`：open FAIL + SecurityException/Fail to connect → 宿主 UID 相机权限被系统拒；
  open OK → 相机服务正常，是 SDK 自身打开逻辑/时序问题；
- trace 头部 `[NLOG]`：上次崩溃的 `[SIGNAL] sig=.. tid=.. pc=..`（含是否 fatal 重抛）；
  必要时再对照设备 `Android/data/top.niunaijun.blackbox/files/logs/native_log.txt`。

### 第十二层日志判读结论（2026-12-18，trace 7531 / server 5280、9758，build 20261218b）

- 本次复测（build `20261218b`，guest pid 7531，宿主 `com.mobile.zcfwnew`，uid 10026/虚拟 10001）：
  仍会在退出活体约 6s 后闪退（native 致命信号，bionic debuggerd 接管），且**相机始终打不开**。
- 相机自测结果（新增探针）：
  - `Camera.getNumberOfCameras()` = 2 正常；
  - `Camera.open()` 抛 `RuntimeException: Unknown camera error`；
  - 按 AOSP Camera.java：`native_setup` 返回值既非 `-EACCES` 也非 `-ENODEV` 时统一报此句
    （`-EBUSY`/`-EINVAL`/JNI 通用 `-1` 均落入此分支），因此无法从 Java 层区分权限/占用/归属失败。
  - 进程内 `[CAM]` 只有我们的探针走 Camera2 Java（`addListener`/`getConcurrentCameraIds`），
    没有 `connect` → SDK 与自测的 `Camera.open` 走 native Camera1，绕开 Java binder 代理。
  - `[CAM] probe` 显示 guest/host 的 Java 权限检查都是 GRANT/0，但 syscall 侧真实 uid 仍需确认。
- 退出链：15.948 GLThread `CameraRenderer#onSurfaceChanged:26` → `CameraHelper#startPreview:140`
  → `setResult(CaptureErrorQuit)+finish()`；16.329 main 的 loading 自关；16.353 GL 再失败一次；
  19.255 main `CmftLiveMainActivity#onStop` 里 `ijiami_cmftlive.NCall#IV` 再次 finish 把 extras
  改成 `EnvUnsafeQuit`；19.263 destroy Main、19.287 destroy Loading。
- 闪退时刻：19.29 回到 HomeActivity，25.58 主线程仍有 FT 采样（`Parcel#nativeWriteInterfaceToken`）；
  **25.707 主线程（pid/tid 7531）出现 `libc: failed to connect to tombstoned: Permission denied` +
  `missing crash_dump_fallback() in selinux policy?`，25.844 `libunwindstack: Unwinding thread 7657:
  Timeout waiting for ucontext`**，trace 于 29.453 中断，server 5280 同步死亡并于 34.260 重启为 9758。
  这是有致命信号发生、由 bionic 的 debuggerd 处理器接手（不是我们的 SelfGuard 处理器）的典型形态：
  - 若是我们的 `sg_signal_handler`，会先写 `[SIGNAL]` 到 native_log.txt 再重抛；
  - 实际 logcat 是 debuggerd 自己连接 tombstoned 失败（SELinux 拒绝） → 说明**致命信号处理器
    在崩溃前被覆盖成了 bionic 默认/壳的处理器**（此前 install 时装上，之后壳/其他组件又 sigaction 回去）。
  - 因此 `[NLOG]` 回放本场为 0：native_log.txt 里从来没有 `[SIGNAL]` 行。
- 依时间线，本次崩溃与 `EnvUnsafeQuit` 退出相隔 ~6.4s，是否是壳的延迟自毁/检测仍需下一轮抓到
  `[SIGNAL] sig/tid/pc/lr/sp` 与 `[SIGNAL-REARM]` 覆盖者模块偏移后才能定论。

本次修改（build `20261218c`，纯诊断）：
1. `SelfGuardHook.cpp`：新增信号看门狗线程（每 300ms 巡检 SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE），
   发现处理器不是 `sg_signal_handler` 就用 `dladdr` 记录覆盖者为 `[SIGNAL-REARM] why=watchdog sig=..
   old=模块+偏移 oldp=.. flags=..` 并重新装回；`sg_signal_handler` 的 `[SIGNAL]` 行增加
   `lr`/`sp`（连同 pc/tid），并让 `sg_log_raw` 在 fd<0 时惰性 open 日志文件；rev → 20261218c。
2. `IActivityClientProxy` 相机自测重写为：延迟 1.5s 后 Camera1 `open()` ×3（间隔 700ms，避开与 SDK
   抢相机）、等到 SDK onDestroy 后再测一次 `#late`，再用宿主上下文通过反射 `Camera.open(0, ctx, 0)`
   测一次 `#hostctx`；随后用 Camera2 `CameraManager.openCamera` 拿 `onOpened/onError code` 或
   `CameraAccessException.reason`；并 dump `/proc/self/status` 的 Uid/Gid/TracerPid、
   `ActivityThread.currentApplication()` 与宿主 context 的 pkg/opPkg/AttributionSource。
3. `CrashFileReporter`：版本标记 → `20261218c (signal-rearm; cam2-selftest)`。

下次复测看 trace 顶部与新相机日志：
- `[NLOG] ... [SIGNAL] sig=.. tid=.. pc=.. lr=.. sp=..`：上次闪退的第一现场（拿 pc/lr 用 maps
  对照模块+偏移定位崩溃点）；同场的 `[SIGNAL-REARM] old=...` 给出是谁把处理器换掉的；
- `aclient camenv status Uid: ...`：内核视角真实 uid 是否 10026；
- `camselftest#N open FAIL ...` vs `#late` / `#hostctx` / `[CAM2] onError code=..` /
  `CameraAccessException reason=`：区分相机权限/占用/Attribution/Metadata 归属，定位相机失败的根因。

### 第十三层日志判读结论（2026-12-18 17:06，trace 24877 / 17935，server 24636，build 20261218c）

- 本次的好消息：**闪退消失**。`SelfGuardHook` 信号看门狗按预期工作，多处第三方 so 反复覆盖信号处理器都被
  抓回并记录：`[SIGNAL-REARM] why=watchdog sig=7 old=libijmDataEncryption.so+0x5f168`、
  `libijmdetect-drisk.so+0x71400`、`libBugly_Native.so+0x860c`、`libwebviewchromium.so+0x653ff8c`、
  `libexec.so+0x4ad24`；全程无 `[SIGNAL]` 致命信号、无 bionic debuggerd tombstone，进程活到用户手动退出。
- 但活体仍“一闪就没了”（3 次尝试 17:06:01 / 17:06:25 / 17:06:35，行为完全一致）：
  - `CmftLiveMainActivity` resume（02.402）后仅 **83ms**，GLThread 走
    `CameraHelper#startPreview:140` → `setResult(CaptureErrorQuit)+finish()`（02.485）；
  - `onStop` 里 `ijiami_cmftlive.NCall#IV` 再次 finish 把结果改写成 `EnvUnsafeQuit`（03.658）；
  - `[UI] 700ms` 已渲染出“请将面部对齐到人脸框”，所以用户感知是“面板一闪”，没有弹错误提示，
    但 trace 证明 SDK 是拿到 `CaptureErrorQuit` 主动退出的，**不是崩溃**。
- 相机自测对比（同一 guest 进程 pid 24877）：
  - Camera1 `Camera.open()` / `open(0)` / `open(1)` / `#late` 全部抛 `RuntimeException: Unknown camera error`；
  - Camera2 用宿主上下文 `CameraManager.openCamera(0)` **成功**（`[CAM2] onOpened id=0`，多次）；
  - 结论：相机硬件/服务/宿主权限正常，**是 Camera1 原生路径被相机服务拒绝**；
    且 Camera1 的 errno 被 Java `Camera.java` 吞成 “Unknown camera error”（只映射 -EACCES/-ENODEV/-ENOSYS）。
  - `camenv`：`/proc/self/status Uid=10027`（宿主真实 uid），`appCtx pkg=com.mobile.zcfwnew
    opPkg=top.niunaijun.blackbox`，`hostCtx` 的 AttributionSource 与 appCtx 打印同一对象地址。
  - 上次的 `#hostctx` 探针无效：Android 17 不存在 `Camera.open(int, Context, int)`（NoSuchMethodException）。

本次修改（build `20261218d`，纯诊断）：
1. 新增 `Hook/CameraHook.{h,cpp}`（已加入 `Android.mk` 与 `BoxCore.cpp nativeHook()`）：
   用 `JniHook` 钩住 `android.hardware.Camera#native_setup`，原样记录
   `[CAM1] native_setup id= hal= pkg= uid= euid= pid= tid= -> ret=<errno>`，
   并记录 `[CAM1] native_setup hook installed/FAILED`；`JniHook::HookJniFun` 改为返回 bool。
2. `IActivityClientProxy`：
   - 相机自测改为 `open(0)`/`open(1)` 各 2 轮 + `#late`，去掉不存在的 `#hostctx`；
   - `dumpCamMethods()` 打印 `Camera` 所有 native/open 方法签名（校验钩子目标）；
   - `describeAttr()` 展开 AttributionSource 的 uid/pkg/tag/next；补 `myUid/myTid`、
     `ActivityThread.currentOpPackageName/currentPackageName`；
   - Camera2 自测拆成 `host` / `guest`（guest Application 上下文）各开一次，判断归属是否被拒。
3. `CrashFileReporter`：版本标记 → `20261218d (cam1-native-errno; cam2-guest-ctx)`。

下次复测看：
- `[CAM1] native_setup ... pkg=<传给 native 的包名> -> ret=<负数 errno>`：
  `-1 (EPERM)` → 权限/归属被拒（看 pkg 与 uid=10027 是否匹配）；`-16 (EBUSY)` → 被占用；
  `-22 (EINVAL)` → id/参数问题；若无 `[CAM1]` 行看 `native_setup hook FAILED` + `camenv methods` 签名；
- `[CAM2:guest]` 若 `openCamera FAIL`/`onError` 而 `[CAM2:host]` 成功 → guest 归属（AttributionSource uid/pkg）被拒；
- `camenv appCtx attr=...` 的 uid/pkg 展开与 `at currentOpPackageName=`。

### 第十四层日志判读结论（2026-12-21 09:52，trace 20950，server 19748/24214，build 20261218d）

- 本次同样**无闪退**：无 `[SIGNAL]`、无 debuggerd，进程活到 09:52:52 用户手动退出；
  信号处理器仍被多方覆盖并重装（`libijmDataEncryption.so+0x5f168`、`libijmdetect-drisk.so+0x71400`、
  `libBugly_Native.so+0x860c`）。
- 活体仍是同一条失败链（2 次尝试 09:52:38 / 09:52:48）：
  `CmftLiveMainActivity` resume 后 ~140ms，GLThread `CameraHelper#startPreview:140` →
  `finish(CaptureErrorQuit)`；`onStop` 中 `ijiami_cmftlive.NCall#IV` 再 finish 覆盖为 `EnvUnsafeQuit`。
- 关键新证据：
  - **CameraHook 没装上**：`[CAM1] native_setup hook FAILED sig=(Object,int,int,String)I`，
    同时 `NativeCore: get method id fail: android/hardware/Camera native_setup`。
  - `camenv methods` 给出 API 37 实际签名：
    `native_setup(java.lang.Object,int,android.content.res.CameraCompatibilityInfo,boolean,android.os.Parcel,int)int`，
    且 `open(int,android.content.Context,android.content.res.CameraCompatibilityInfo)` 存在
    （旧 `open(int,Context,int)` 不存在，上次 `#hostctx` NoSuchMethodException 的原因）。
  - **Camera2 双上下文都成功**：`[CAM2:host] onOpened id=0` 与 `[CAM2:guest] onOpened id=0`，
    各自 `getCameraCharacteristics`/`setVersionName`/`connectDevice` 都走通 →
    相机硬件、服务、宿主权限、guest 上下文 Attr 归属均正常，排除权限被拒。
  - Camera1 `open(0)/open(1)` 两轮 + `#late` 仍全部 `RuntimeException: Unknown camera error`，
    且 `camenv` 的 `Uid=10031`、`myUid=10001`、`attr={uid=10031 pkg=top.niunaijun.blackbox}` 一致。
- AOSP 17 源码对照（Camera.java / android_hardware_Camera.cpp）：
  - `Camera.open(id)` 取 `ActivityThread.currentApplication().getApplicationContext()`，
    把 `context.getAttributionSource().asScopedParcelState()` 的 Parcel 传给 native_setup；
  - native 返回值：Parcel 解析失败或 `Camera::connect` 返回 null → `-EACCES`；
    `camera->getStatus() != NO_ERROR` → `NO_INIT(=19)`；`getCameraInfo`/`sendCommand` 失败 → 对应负 rc；
  - Java 只把 `-EACCES`/`-ENODEV` 映射成具体文案，其余一律 `"Unknown camera error"`。
    所以要定位必须拿到 native_setup 的真实返回值（+19 = NO_INIT 等）。

本次修改（build `20261218e`，纯诊断）：
1. `CameraHook.cpp`：按 API 37 真签名
   `(Ljava/lang/Object;ILandroid/content/res/CameraCompatibilityInfo;ZLandroid/os/Parcel;I)I`
   安装钩子（旧签名保留为兜底）；记录 `[CAM1] setup17 enter id= compatObj= forceSlow= policy= uid/euid/pid/tid`、
   `setup17 compat=<toString>`、`setup17 attr parcel size= pos= len= hex=<前96字节>`、
   `setup17 id=... -> ret=<int>`（orig 抛异常也会记录并清掉）。
2. `IActivityClientProxy`：
   - 相机自测加单航班（`AtomicBoolean`），避免两次 CaptureErrorQuit 并发刷两套日志；
   - `#hostctx` 改为反射 `open(int, Context, CameraCompatibilityInfo)`（默认构造可用时）；
   - `camenv methods` 增加 `static` 修饰符；新增 `camenv compat` 打印 `CameraCompatibilityInfo` 构造器/方法。
3. `CrashFileReporter`：版本标记 → `20261218e (cam1-setup17-attr; hostctx-open)`。

下次复测看：
- `[CAM1] hook setup17 installed` 是否出现（不再 FAILED）；
- `[CAM1] setup17 id=0 ... -> ret=<X>`：
  `-13(-EACCES)` → 归属/Parcel/connect 被拒；`19(NO_INIT)` → connect 成功但 status 非 0；
  其他负值 = `getCameraInfo`/`sendCommand` 的 rc；
- `setup17 attr parcel ... hex=` 前 12 字节解：`int version, int uid, int pid, int len+UTF16 pkg`，
  核对 uid/pkg 是否与 `Uid=10031 / top.niunaijun.blackbox` 一致；
- `setup17 compat=<toString>` 看 `CameraCompatibilityInfo` 携带的 rotation/display 信息是否异常；
- `#hostctx open(0,hostCtx)` 成败与 `camenv compat` 构造器列表。

### 第十五层日志判读结论（2026-12-21 10:09，trace 11329，server 9394/13223，build 20261218e）

- 相机侧拿到真实返回值（CameraHook 首次挂在 API 37 真签名上）：
  - `[CAM1] hook setup17 installed sig=(Object,int,CameraCompatibilityInfo,boolean,Parcel,int)I`；
  - `setup17 enter id=1 compatObj=1 forceSlow=0 policy=0 uid=10032 euid=10032 pid=11329 tid=12782`；
    `setup17 compat=CameraCompatibilityInfo{mRotateAndCropRotation=-1, ...}`；
    `setup17 attr parcel size=108 pos=0 marshall-fail`（marshall() 不可用，Parcel 里 uid/pkg 未读到）；
  - `setup17 id=1 -> ret=-1`，id=0/1、两轮自测、`#late` 全部 `-1`；`#hostctx` 传 compat=null → `ret=-22`。
  - 对照 AOSP `android_hardware_Camera.cpp`：`connect` 失败/attribution 解析失败 → `-EACCES(-13)`；
    `getStatus()!=OK` → `NO_INIT(-19)`；`getCameraInfo`/`sendCommand` 的 rc 原样透传。
    `-1 = PERMISSION_DENIED` 只可能来自透传，即 `Camera::getCameraInfo(...)`（或 sendCommand）返回了 -1。
  - 活体仍同样链路：07.738 resume Main → 07.820 GLThread `Camera.open` ret=-1 → 07.823
    `finish(CaptureErrorQuit)` → 08.005 onStop `ijiami_cmftlive.NCall#IV` 覆盖成 `EnvUnsafeQuit`。
  - `[CAM2:host] onOpened id=0`、`[CAM2:guest] onOpened id=0` 均成功。
- 闪退回归：
  - `[SIGNAL-REARM]` 最后一条在 10:09:06.967（libijmdetect-drisk.so+0x71400），之后 ~16s 无重装记录；
  - 10:09:23.249 主线程(11329/11329) 致命信号，走 **bionic debuggerd 处理器**：
    `libc: failed to connect to tombstoned: Permission denied` + `missing crash_dump_fallback()`，
    23.416 `libunwindstack: Unwinding thread 11406: Timeout waiting for ucontext`；
    其余线程继续写 trace 到 10:09:27.578，guest 11329 与 server 9394 一起死，10:09:32 拉起 server 13223。
  - trace 里没有 `[SIGNAL]`：`sg_log_raw` 只写 `native_log.txt`，trace 只在 install 时回放一次，
    崩溃发生在 install 63s 后 → 该次 [SIGNAL] 只在设备 `files/logs/native_log.txt` 里。
  - 说明 300ms 看门狗存在窗口（或看门狗线程被卡），处理器在崩溃瞬间是 bionic 的。

本次修改（build `20261218f`，纯诊断）：
1. `SelfGuardHook.cpp`：`[SIGNAL]` 增加 `spid` 发送者 pid；新增第二行 `[SIGNAL-MOD] sig tid pc=<lib+off> lr=<lib+off>`；
   拦截 `sigaction`：SEGV/ABRT/BUS/ILL/FPE/SYS 的非本组自定义处理器一律拒绝并记
   `[SIGACT-BLOCK] sig new=<handler> caller=<module+off>`（SIG_DFL/SIG_IGN 仍放行）；看门狗 300ms→100ms，
   覆盖 SIGTRAP/SIGSYS；`rev=20261218f`。
2. `CrashFileReporter.java`：新增 `startNativeLogMirror` 线程，150ms 轮询 `native_log.txt`，
   把 `[SIGNAL*]`/`[SELF-KILL*]`/`[SIGACT*]` 实时镜像进 trace（`[NLOG] ...`）；版本 `20261218f`。
3. `CameraHook.cpp`：Parcel marshall 失败时 `setDataPosition(0)+readInt/readString` 回退读
   `fields i0/i1/i2/s1/s2` 后还原位置；在 `libcamera_client.so` 上用 Dobby 钩
   `Camera::connect` / `CameraBase::connect` / `Camera::getCameraInfo` / `CameraBase::getCameraInfo`
   （mangled 名精确匹配，匹配不上只记 `cxx sym NOTFOUND`），记录 `cxx connect id/sdk/rot/slow/policy -> ptr`
   与 `cxx getCameraInfo id/rot/policy -> rc`。

下次复测看：
- `[NLOG] [SIGNAL] ...` + `[NLOG] [SIGNAL-MOD] pc=... lr=...`：崩溃信号、tid、模块+偏移；
- `[SIGACT-BLOCK]` 是否出现（谁想抢处理器）；
- `[CAM1] cxx hook ... ok` / `cxx sym NOTFOUND`，`cxx connect -> ptr` 是否 null，
  `cxx getCameraInfo ... -> -1` 确认是 getCameraInfo 返回 PERMISSION_DENIED；
- `setup17 attr fields i0/i1/i2/s1/s2` 里 uid/pkg 是否与 uid=10032/top.niunaijun.blackbox 一致。

### 第十六层日志判读结论（2026-12-21 10:38，trace 17175，server 15870，build 20261218f）

- 本次是“静默消失”，不是前几轮的相机失败退出链：
  - 10:38:25.699 `CmftLiveMainActivity` create，onCreate 走到 691 行（RenderScript context、
    拷 assets 模型、`CmftPoseNative.nativePoseInitMap`），**没有 resume、没有 Camera.open、
    没有 `[CAM1] setup17 enter`**，更没有 finish/quitCode；
  - 26.1~32.8 只有 SDK 初始化期的 `getSplitPermissions` / `checkPermissionForDevice(LOCATION)` /
    `getActiveNetworkInfo` 等调用，32.838 之后 trace 与 `native_log.txt` 同时归零；
  - guest 17175 与 server `:black` 15870 在同一秒（~10:38:33）一起停笔；`native_log.txt`
    最后一条是 10:38:25.904 的 `[SIGNAL-REARM] why=watchdog sig=6/7 old=libijmdetect-drisk.so+0x71400`，
    之后**没有任何 `[SIGNAL]` / `[SELF-KILL]` / `[SELF-KILL-SYSCALL]` / `[SIGACT-BLOCK]`**，
    也没有 tombstone/debuggerd 行。
  - 结论：死法有两种可能，现有日志分不清：
    a) 壳在崩溃前瞬间用**直接 rt_sigaction syscall**（绕过 Dobby 的 libc `sigaction` 钩子）
       换上 bionic/自己的处理器再触发致命信号 → 我们的 handler 没跑，无 `[SIGNAL]`；
    b) 外部 SIGKILL / 整包被杀（三个进程同秒消失更支持这一条）。
- 其他信息：
  - `[CAM1] cxx sym NOTFOUND` ×4：`libcamera_client.so` 能打开但 `Camera::connect`/`getCameraInfo`
    的 mangled 名查不到（AOSP main 的签名确实是 `connect(int,int,int,bool,const AttributionSourceState&,int32_t)`，
    推测 API 37 该库符号不再导出或被裁剪；C++ 钩子此路暂时不通，`setup17` 钩子仍有效）。
  - `[SIGACT-BLOCK]` 证明 libc `sigaction` 钩子有效：Bugly 想装 SIGILL/SIGSEGV/SIGABRT/SIGFPE/SIGBUS
    五路处理器全部被拒（`libBugly_Native.so+0x860c`），SIGTRAP(5) 不在拦截集内仍被它装上，
    随后被看门狗重装回我们的处理器。

本次修改（build `20261218g`，纯诊断，SelfGuardHook 为主）：
1. **seccomp 内核层锁死 rt_sigaction**（arm64 nr=134 / arm=174）：signum ∈
   {SIGSEGV,SIGABRT,SIGBUS,SIGILL,SIGFPE,SIGSYS} 的 `rt_sigaction` 一律 TRAP 进 `sg_syscall_handler`，
   记录 `[SIGACT-SEC] sig= new= oldp= tid= caller_pc=` 并伪装返回 0（不真正安装）；
   `act==NULL` 的查询填回“是本组处理器 + SA_SIGINFO”，看门狗不再误判重装。
   这样无论壳走 libc 还是裸 `svc rt_sigaction`，致命信号处理器都换不走。
2. 致命信号 handler 尾部改为 `syscall(__NR_exit_group, 128+sig)` 直接结束（seccomp 锁住后无法恢复
   SIG_DFL，避免 `raise()` 回到自己处理器无限递归）。
3. SIGTERM 接入 `sg_signal_handler`（`[SIGNAL] sig=15 ...` 后退出），抓外部 SIGTERM 终止。
4. 新增心跳线程 `[ALIVE] pid= tick=` 每秒一行直写 `native_log.txt`（不吃 400 条事件上限），
   用来精确读死亡时刻、区分“进程还活着但日志停了”。
5. `CrashFileReporter` 版本标记 → `20261218g (sigact-seccomp; alive-heartbeat; sigterm-catch)`。

下次复测看：
- `[SIGACT-SEC]`：谁在裸 syscall 抢处理器（pc 用 dladdr 反查在 `sg_syscall_handler` 里没做，
  先看 sig / new 指针域段）；出现它就说明锁已生效、壳的替换被吞掉；
- `[SIGNAL] sig=...`（这次若真发生致命信号必有，且 `[SIGNAL-MOD]` 给模块+偏移）；
- `[ALIVE]` 最后 tick 的时间戳与 trace 最后一行对比：若 `[ALIVE]` 在 trace 停止后还在继续，
  说明只是 trace 写入停了、进程没死；若同时断，看断点前最后一条是 `[SIGACT-SEC]` 还是纯空白。
- 还需要设备侧真正的崩溃 logcat（`adb logcat -b crash -d` 或 10:38:32~34 的全量 logcat），
  才能区分 SIGKILL(外部) 和 fatal signal。

### 第十七层日志判读结论（2026-12-21 13:58，trace 16372，server 18360，build 20261218g）

- 本次**没有闪退**：全程无 `[SIGNAL]`、无 `[SIGNAL-REARM]` 以外的异常、无 debuggerd；
  trace 正常走到 13:59:42.848 `destroy HomeActivity` + `probe[destroy]`（用户手动退出）。
  `[SIGACT-SEC]` 为 0：说明没有壳绕过 libc 直接发 `rt_sigaction` syscall（或 libc 钩子已先行拦截）。
- 活体仍是老链路（13:59:31 起）：`CmftLiveMainActivity` resume 后 66ms
  `Camera1 setup17 id=1 -> ret=-1` → `finish(CaptureErrorQuit)`；onStop 中
  `ijiami_cmftlive.NCall#IV` 再 finish 成 `EnvUnsafeQuit`。
- Camera1 细节（新）：
  - `setup17 attr parcel size=108 pos=0 marshall-fail`；
    `fields i0=108 i1=16372 i2=10069 s1= s2=` —— i1/i2 对应 pid/uid，i0 疑似 Parcel 长度头，
    字段读取偏移不对导致 pkg 没读出来（Java 侧已知 `attr={uid=10069 pkg=top.niunaijun.blackbox}`）。
  - `camenv`：`Uid=10069`、`myUid=10001`、`currentOpPackageName=top.niunaijun.blackbox`。
  - 自测 `open(0)/open(1)` ×2 轮 + `#late` 仍全部 `ret=-1`；
    `#hostctx` 尝试反射 `CameraCompatibilityInfo()` 无参构造 → NoSuchMethodException，
    改传 null compat 得 `ret=-22`（BAD_VALUE）。
  - Camera2 `[CAM2:host] onOpened id=0`、`[CAM2:guest] onOpened id=0` 均成功。
  - 结论：`-1` 是 binder `Status` 的 serviceSpecificErrorCode（CameraBase::getCameraInfo
    返回 `res.serviceSpecificErrorCode()`），但 AOSP main 的 CameraService::getCameraInfo
    显式路径里没有 -1 分支，需要抓实际 binder 事务才能定位是哪个方法、哪种 Status。
- **新副作用：SIGSYS 处理器拦截造成 libgui 刷屏**：
  - 13:58:29.602~30.627 出现 120 条
    `[SIGACT-BLOCK] sig=31 new=libgui.so+0x1b23d0 caller=libgui.so+0x1b1b7c flags=0x4`，
    每约 8ms 一次（正好是帧周期），共撑爆约 120 行 trace。
  - 原因：20261218f 把 SIGSYS 纳入 `guarded_sig`，libgui 每帧想装自己的 SIGSYS 处理器都被拒，
    且 `oldact` 返回我们的 handler 导致它认为没装成功而重试。
- Camera C++ 符号仍 `cxx sym NOTFOUND` ×4（`Camera::connect`/`getCameraInfo`）：
  API 37 的 mangled 名与 AOSP main 不一致或被裁剪，不再依赖 dlsym。

本次修改（build `20261218h`，纯诊断）：
1. `SelfGuardHook.cpp`：
   - SIGSYS 从 `guarded_sig` 移除，`my_sigaction` 对 SIGSYS 改为**链式托管**：
     第三方 handler 存到 `g_sigsys_third`，内核里永远保持我们的 `sg_syscall_handler`；
     `act==NULL` 查询返回第三方 handler，非 ours 安装返回 0 并把 `oldact` 填成上一个第三方
     handler（修掉 libgui 每帧重试）；首次换 handler 记 `[SIGACT-CHAIN] sig=31 new=...`；
   - `sg_syscall_handler` 只把 `si_code == SYS_SECCOMP` 当自家 seccomp trap；
     其余 SIGSYS 转发给 `g_sigsys_third`，无则吞掉并记 `[SIGSYS] unexpected`；
   - 看门狗不再巡检/重装 SIGSYS（内核 handler 已由钩子+seccomp 双重锁死）；
   - `rev=20261218h (sigsys-chain + camtx-spy)`。
2. `CameraHook.cpp`：新增 libbinder `IPCThreadState::transact` 挂钩（Dobby）：
   - 通过 `Parcel::data/dataPosition/dataSize/setDataPosition` 读 interface token，
     只记录 token 含 `"ICamera"` 的事务（ICameraService / ICamera / ICameraDeviceUser）；
   - 解析 reply Parcel 开头 `Status::writeToParcel`：`exceptionCode`、`serviceSpecificErrorCode`、
     原始 `r0/r1/r2`；记录 `[CAMTX] <iface> code= ret= a0= a1= a2= ex= svc= r0= r1= r2=`；
   - 未装钩失败会记 `[CAMTX] ... NOTFOUND`；上限 240 条，带 thread_local 重入保护。
3. `CrashFileReporter.java`：版本标记 → `20261218h (sigsys-chain; camtx-spy)`。

下次复测看：
- `[CAMTX]` 在 `setup17 enter` 到 `setup17 -> ret=-1` 之间的事务序列：
  哪一个 `ICameraService` code 返回 `ex=-8 svc=...` 或 `ex=-1(EX_SECURITY)`；
  以及 `getCameraInfo` 返回后是否还有 `ICamera` 的 `sendCommand`（disp=180 的情况）；
- `[SIGACT-CHAIN]` 是否取代了那 120 条 `[SIGACT-BLOCK] sig=31`；
- `[SIGSYS] unexpected` 是否出现（第三方 SIGSYS 被正确转交就不会有）。

## 第十八层（2026-12-21 14:29 trace 13626，build 20261218h 复测）

- **好消息：无闪退，SIGSYS 链式托管生效**。
  - `[SIGACT-CHAIN] sig=31 new=libgui.so+0x1b23d0 (stored, ours kept)` 出现 23 次（每帧一次），
    上一次刷屏的 120 条被吞，没有 `[SIGSYS] unexpected`，也没有 `[SIGNAL]`；
  - `[SIGACT-BLOCK]` 只剩 Bugly（sig 4/6/7/8/11）与 webviewchromium（sig 4/6/7/8/11+31 链式）等
    第三方装致命信号 handler，属预期拦截；
  - 活体流程正常结束：14:29:51.122 `CameraHelper#startPreview` 内 `finish()` →
    `CaptureErrorQuit` → 14:29:54.651 `NCall#IV` 在 `CmftLiveMainActivity.onStop` 覆盖为
    `EnvUnsafeQuit`，14:29:54.78 两个 Activity 正常 destroy，应用返回 HomeActivity。
- **Camera1 `native_setup` 仍是 `ret=-1`**，且发现 compat 参数的硬约束：
  - `compatObj=1`（`CameraCompatibilityInfo`）→ `ret=-1`；
  - `compatObj=0`（`#hostctx` 反射无参构造失败传 null）→ `ret=-22`（EINVAL）。
    说明 API 37 的 `native_setup` 在 compat 为 null 时直接返回 `-22`，补丁侧别指望用 null 绕过。
  - `attr` Parcel 仍是 `size=108`、Java 侧 `readInt` 首个字段读出 `108`（等于 dataSize），
    即 Android 17 的 Parcel 原始缓冲区开头有个 int32 头，payload 从偏移 4 开始。
- **`[CAMTX]` 零命中**：只有 1 条安装日志
  `hooks ... IPCThreadState::transact -> ok addr=0x70b1772838 orig=0x70b584812c`，
  之后没有任何相机事务（连 Camera2 的 Java 侧 `getCameraCharacteristics`/`connectDevice` 都没抓到）。
  说明 API 37 上 C++ 代理事务不走导出的 `IPCThreadState::transact`（被 LTO 内联/非实际入口）。

本次修改（build `20261218i`，纯诊断）：
1. `CameraHook.cpp`：
   - 新增 `BpBinder::transact`（`_ZN7android8BpBinder8transactEjRKNS_6ParcelEPS1_j`）钩子（所有
     C++/AIDL-NDK/Java BinderProxy 事务的必经虚函数），与 `IPCThreadState::transact` 共用
     `tx_scan`/`tx_after`，以 `thread_local g_tx_lock` 防重入（BpBinder 内部再进 IPCThreadState 直接走 orig）；
   - token 扫描支持前导头部偏移 0/4/8（兼容 dataSize 头），长度上限放宽到 96；
   - 新增 `[CAMTX] probe#n/total h= code= ret= tok=`：前 6 条非相机事务无条件记录，用来证明钩子
     确实在跑并暴露真实 token 文本；相机事务日志格式增 `h=`（BpBinder 层记 -1）；
   - 安装日志合并为 `[CAMTX] hooks ipc=%d(addr=%p) bp=%d(addr=%p) orig=%p/%p`。
2. `CrashFileReporter.java` / `SelfGuardHook.cpp`：版本标记 → `20261218i (sigsys-chain; camtx-bp)`。

下次复测看：
- 有没有 `[CAMTX] probe#...`：没有 = BpBinder 钩子也没命中（那就得换 `talkWithDriver` 或从
  `/proc/self/maps` 直接定位 `libcamera_client` 内 `transact` 调用点）；有 = 看 `tok=` 真实文本
  是否含 `ICamera`（若不含，说明 token 形态与预期不同）；
- `[CAMTX] ... ICamera*` 的 `code= ret= ex= svc= r0..r2`：定位返回 -1 的那次事务。

## 第十九层（2026-12-21 14:54 trace 1909，build 20261218i 复测）

- **无闪退**，SIGSYS 链式继续稳定（`[SIGACT-CHAIN]` 4 条、`[SIGACT-BLOCK]` 5 条均为第三方普通信号，
  无 `SIGNAL`/`SIGSYS unexpected`）；活体流程同前，`EnvUnsafeQuit` 覆盖，正常 destroy。
  本次宿主/访客 uid=10207（重装后新分配的包 uid）。
- **`BpBinder::transact` 钩子确认在跑**：`[CAMTX] hooks ipc=0(addr=0x70b1772838) bp=0(addr=0x70b17a2574)`
  之后出现 6 条 `probe`（code=104/114/290/4/4/1599098439），说明事务确实经过 BpBinder。
- **但 `tok=-`**：6 条 probe 一个 token 都没解出来（相机事务因此全被漏掉，仍无 `[CAMTX] ... ICamera`）。
  两种可能：① `Parcel::data/dataSize/dataPosition` 符号调用结果不对（data() 为 null / size=0），
  ② Android 17 Parcel 原始缓冲区布局不是「前导 4/8 字节长度 + UTF-16」。本轮没打原始字节，只能猜。
- Camera1 不变：`setup17` 全 `ret=-1`，`compat=null` 仍 `-22`；`attr` 依旧 `size=108 marshall-fail`。

本次修改（build `20261218j`，纯诊断）：
1. `CameraHook.cpp`：
   - probe 日志增加 `raw/sz/h=<前 40 字节 hex>`（`g_tx_dbg`，thread_local），直接把 Parcel 原始布局摊开；
   - token 扫描放宽：不再限定首字母 `a`，只要求整段 UTF-16 可打印 ASCII；
   - 新增兜底 `tx_find_camera_utf16`：无视头部布局，按 UTF-16 全量搜 `"ICamera"` 并向两侧扩展出
     完整 token，命中即判定相机事务（`argOff` 仅在起始处前 4 字节等于长度时才回填）；
   - probe 日志格式改 `[CAMTX] probe#n/total code= ret= tok= <dbg>`。
2. `CrashFileReporter.java` / `SelfGuardHook.cpp`：版本标记 → `20261218j (sigsys-chain; camtx-bp2)`。

下次复测看：
- probe 的 `raw=? sz=? h=`：`raw=0` 或 `sz=0` = 符号调用姿势不对（需换 `Parcel::data()` 的
  this 偏移或改用 `setDataPosition`+Java Parcel 反射）；`h=` 能直接看出头有多长；
- 有没有 `[CAMTX] ICamera...` 命中（兜底搜索生效的话必中），再看 `ex/svc/r0..r2` 定位 -1。

## 第二十层（2026-12-21 15:07 trace 15694，build 20261218j 复测）

- 无闪退，SIGSYS 链式正常（`[SIGACT-CHAIN]` 272 条），活体流程同前，`EnvUnsafeQuit` 覆盖，正常 destroy。
- **`[CAMTX]` 终于命中**：UTF-16 兜底搜索生效，抓到 `ICameraService` 与 `camera2.ICameraDeviceUser` 事务。
  - Parcel 原始布局实证：请求缓冲区开头有 **12 字节前导**（probe hex `040000c2 ffffffff 54535953`），
    之后才是 `int32 len + UTF-16 token + pad`，所以之前 base 0/4/8 的扫描全落空；`sz` 含前导。
  - reply 缓冲区没有前导：`r0=0` = Status exception 0（成功），`r1` = 返回首字段
    （如 `getNumberOfCameras` → `r1=2`，与 `probe jklive ids=2` 吻合）。
  - **关键时间线**：每次 `setup17 enter` 之前总先出现两条事务 `ICameraService code=1`、`code=2`；
    **`setup17 enter` 到 `ret=-1` 之间没有任何 binder 事务**（1ms 内直接返回），
    即 `-1` 不是 binderservice 返回的，而是 native_setup 在本地逻辑里返回的
    （对比 AOSP：`attributionSourceStateForJavaParcel` 失败返回 -EACCES；vivo 版改为 -1 或另有本地权限检查）。
  - 事务码对照 AOSP main 的 ICameraService.aidl（1=getNumberOfCameras、2=getCameraInfo、3=connect、
    4=connectDevice、5=addListener、6=getConcurrentCameraIds、10=getCameraCharacteristics）：
    vivo 版整体有错位（`addListener` 对应 code=6、`getConcurrentCameraIds`=7、
    `getCameraCharacteristics`=11、`connectDevice`=5），说明 vivo 在 aidl 里插了方法，
    `code=2` 是 AOSP 里没有的 vivo 扩展方法，**每次 setup17 前都会被调用**。
  - `connect`（code=3/4）只在 `#late` 自测 `Camera.open()` 时出现过一次（23.027，reply OK），
    说明 native_setup 根本没走到 connect 就返回 -1。
- 其它：`setup17` 的 `attr` Parcel 仍 `size=108 marshall-fail`，`fields i0=108 i1=pid i2=uid s1/s2 空`
  （读出来像「前 4 字节是 108」，与 binder 请求的 12 字节前导又不是同一形态）。

本次修改（build `20261218k`，纯诊断）：
1. `CameraHook.cpp`：
   - 相机事务日志加 `tid=`，并追加两条原始 hex 行（前 24 条相机事务）：
     `[CAMTX] req ok= code= h=<前 150 字节>` 与 `[CAMTX] rsp sz= h=<前 64 字节>`，
     直接解码请求实参（cameraId/rotationOverride/AttributionSourceState）和 reply Status；
   - 新增 `cam_dump_native_parcel`：通过 `android.os.Parcel.mNativePtr(long)` 拿到 libbinder
     `Parcel*`，用已解析的 `data/dataSize/dataPosition` 打印 Java attr Parcel 的原始字节
     （`[CAM1] setup17 attrRaw native pos= sz= h=`），用来判断 attribution 是否写坏导致 native 读失败；
2. `CrashFileReporter.java` / `SelfGuardHook.cpp`：版本标记 → `20261218k (sigsys-chain; camtx-hex)`。

下次复测看：
- `attrRaw` 的 `h=`：AttributionSourceState 的 pid/uid/pkg/tag 是否完整、有没有前导错位；
- 相机事务 `req/rsp` hex：确认 `code=2` 到底是什么方法、reply 是否真有 `EX_SERVICE_SPECIFIC`；
- 若 setup17 内依旧零 binder：`-1` 只能是本地逻辑（attr 解析 / 权限校验 / compat 校验），
  下一步直接在 native_setup 入口用 hexdump 对比「我们产出的 attr」与「AOSP 期望格式」。

## 第二十一层（2026-12-21 15:44 trace 18287，build 20261218k 复测）

- 无闪退，SIGSYS 链式稳定，活体流程同前（`EnvUnsafeQuit` 覆盖，正常 destroy）。uid=10218。
- **attr parcel 原始字节解出来了**（`setup17 attrRaw native pos=0 sz=108`，hex 完整 108 字节）：
  - 开头 4 字节 `6c000000` = **108 = dataSize**，即 Android 17 的 Parcelable 编码带 4 字节长度前缀
    （AIDL 请求里 `AttributionSourceState` 内联时同样以 `6c000000` 开头，说明是框架统一行为）；
  - 之后字段清晰可读：pid=18287、uid=10218、`0`、String16 `top.niunaijun.blackbox`（len=22，host 包名）、
    `-1`、以及尾部 binder token / 其它字段。**attribution 本身没有写坏**，之前 "marshall-fail" 只是
    Java `marshall()` 的假象，native 实际拿到的是完整可读的 Parcel。
  - 注意：attr 里是 **host 包名 `top.niunaijun.blackbox` + uid 10218**（不是 guest 的
    `com.mobile.zcfwnew` / 10001），这是 `ActivityThread.currentApplication().getApplicationContext()`
    在 BlackBox 里的归因结果。
- **`[CAMTX]` 相机事务首次完整摊开**（87 条）：
  - 事务码对齐：`code=1`（请求带 AttributionSourceState，返回 2）每次 `setup17` 前必调；
    `code=2` 带字符串 `2.0.6` / `4.0.0` / `3.0.0`（vivo 扩展的版本/初始化方法，返回空 Status）；
    `code=6 addListener`、`code=7 getConcurrentCameraIds`、`code=11 getCameraCharacteristics`、
    `code=5 connectDevice`、`code=3 connect`、`code=12/13`；Camera2 全链路 reply 正常（`ex=0`）。
  - 所有 reply 都是 `ex=0`，**没有任何一条 `EX_SERVICE_SPECIFIC`**。
  - **关键：`setup17 enter`（15:45:00.151）到 `setup17 -> ret=-1`（.152）之间仍然零条
    `ICamera*` binder 事务**，1ms 内返回。Camera2 的 `connectDevice` 能正常走通且被捕获，
    说明钩子没问题，`-1` 确实发生在 `native_setup` 内部、调 `Camera::connect` 之前（或 connect 本地早退）。
  - AOSP Android 17 `android_hardware_Camera_native_setup` 的返回码只有：attribution 解析失败 `-EINVAL(-22)`、
    compat 转换失败 `-EINVAL`、`Camera::connect` 返回 NULL `-EACCES(-13)`、`getStatus()` `NO_INIT(-19)`、
    以及 connect 之后 `getCameraInfo`/`sendCommand` 的 rc。**没有一处直接返回 -1**；
    `-1` = `-EPERM`(PERMISSION_DENIED)，只能是 vivo 改过的本地分支/权限判断。

本次修改（build `20261218l`，纯诊断）：
1. `CameraHook.cpp`：
   - 新增 `thread_local g_in_setup17` 窗口标记：`setup17` 钩子调 orig 前置 1、返回后清 0；
   - `tx_after` 里 reply 解析提到最前，`!cam` 分支新增 `[CAMTX] in17#n tok=... code= ret= ex= svc= r0..r2 <sz+前40字节hex>`，
     把 `setup17` 窗口内**所有** binder 事务（不管 token 是不是 ICamera：ServiceManager / vivo 权限服务 /
     appops 等）无条件记下来，上限 80 条。
2. `CrashFileReporter.java` / `SelfGuardHook.cpp`：版本标记 → `20261218l (sigsys-chain; in17-binder)`。

下次复测看：
- `[CAMTX] in17#...` 有没有：有 → 看 token 是哪个 vivo/系统服务、reply 的 ex/svc，基本就是 -1 的出处；
- 一条都没有 → `-1` 是 `native_setup`/`Camera::connect` 内纯本地分支（不碰 binder），
  下一步考虑在 setup17 入口直接构造/对比 AOSP 期望的 attr 格式，或从 `libcamera_client.so` 反查 connect 调用点。

## 第二十二层（2026-12-21 16:34 trace 21869，build 20261218l 复测）

- 本次**未走到相机**：`[CAMTX] in17#...` 没机会出现（没有 `setup17 enter`）。
- 时间线（trace 21869，pid=21869）：
  - 16:35:14.042-14.105 LoadingActivity 里 `[CAM] probe jklive` → Camera2 `ICameraService`
    `code=12/13/6/7` 全部 `ex=0`，`ids=2` 正常；
  - 16:35:14.208 `CmftLiveMainActivity` create，onCreate 一路正常执行到 14.375 的
    `onCreate:691 -> com.ijm.detect.drisk.unexp.NativeToolH#ncrs`（爱加密风控 native）；
  - 之后主线程 [FT] 采样停在 `NativeToolH#ncrs` 不再变化，约 **4.7s 后 16:35:19.078 进程静默消失**；
  - 期间无 `[SIGNAL]`、无 `[SIGSYS] unexpected`、无 `[SELF-KILL]`、无 `[CRASH]`/`[SHUTDOWN]`，
    `[SIGACT-BLOCK]` 只有 Bugly 5 条；server 进程 20630 的 LOC 投递也在 19.087 同步停止
    （guest 死掉后 listener 消失）。
- 结论：这次不是信号崩溃，是**静默终止**（raw exit_group / _exit 或外部 SIGKILL）。
  上一轮成功跑（trace 18287）create→resume 间隔约 4.4s，本次 ncrs 卡了约 4.7s 后进程直接没了，
  疑似爱加密风控 native 直接自杀（绕过 libc 包装或外部强杀）。

本次修改（build `20261218m`，纯诊断）：
1. `SelfGuardHook.cpp`：
   - 新增 `_Exit` 钩子（`my__Exit`），`exit/_exit/_Exit/abort` 日志加 `caller=` + 调用栈；
   - 新增 libc `syscall` 钩子（`my_syscall`）：nr 为 exit(93)/exit_group(94)/kill(129)/
     tkill(130)/tgkill(131) 时记 `[SYSCALL] nr= a0= a1= a2= tid= caller=`（只记不改语义）；
   - 钩子安装结果用 `sg_log` 落到 trace：`[BOOT] libc hooks kill=.. exit=.. _exit=.. _Exit=.. syscall=..`，
     确认 Dobby 钩子到底有没有装上（以前只有 logcat）。
2. `CrashFileReporter.java`：
   - `startNativeLogMirror` 过滤条件增加 `[ALIVE`、`[SYSCALL`、`[EXIT`（心跳与裸 syscall 都能进 trace）；
   - 新增主线程卡死看门狗 `bb-main-wd`：每 500ms 采样主线程栈，同一栈顶（排除 Looper 空闲轮询）
     持续 ≥3s 时每秒写一条 `[HANG] +Xms held=Yms top=... | 帧链`，上限 60 条；
   - 版本标记 → `20261218m (sigsys-chain; exit-probe)`。

下次复测看：
- `[HANG]` 是否出现、`held` 多少：若 main 在 `NativeToolH#ncrs` 卡 ≥3s 后进程消失，基本坐实 ANR/风控；
- `[BOOT] libc hooks ...` 里各钩子是否 ok（尤其 exit/_exit/_Exit/syscall）；
- 有没有 `[NLOG] [SELF-KILL]`/`[SYSCALL]`/`[EXIT`：有 → 直接拿到自杀调用栈；没有且心跳停 → 外部 SIGKILL。

## 第二十三层（2026-12-21 17:01 trace 14372，build 20261218m 复测）

- 本次宿主进程 pid=14372 uid=10240，外层 App 为 com.iwhalecloud.nmc.oms，活体 SDK 仍以
  `com.mobile.zcfwnew` 的 `CmftLiveLoadingActivity/CmftLiveMainActivity` 运行在宿主体内。
- **钩子安装确认**：`[BOOT] libc hooks kill=0 tgkill=0 abort=0 exit=0 _exit=0 _Exit=0 syscall=0`
  （0=成功），`[BOOT] seccomp-v7 installed ok insns=66`。无 `[SIGNAL]`/`[SELF-KILL]`/`[SYSCALL]`/
  `[SHUTDOWN]`；`[SIGACT-BLOCK]` 5 条全是 Bugly 的普通信号 handler，`[SIGNAL-REARM] why=watchdog
  sig=5 old=libBugly_Native.so+0x860c` 为预期重挂。
- **`[HANG]` 首次抓到主线程卡死（13 条）**：主线程在 `ReentrantLock.lock()` 上 `Unsafe.park`，
  与 ACT 生命周期严格吻合：
  - LoadingActivity create 17:01:38.980 → resume 17:01:49.431：主线程被卡 10.0s（held=10017ms）；
  - CmftLiveMainActivity create 17:01:50.017 → resume 17:01:55.255：卡 5.0s（held=5005ms）；
  - MainActivity resume → onStop/finish 17:02:00.647：卡 4.0s（held=4003ms）。
  旧实现只打印前 8 帧（320 字符），恰好全是 JDK 帧（Unsafe.park <- LockSupport <- AQS <- ReentrantLock），
  看不到真正调用 `lock()` 的业务/框架帧。
- **死亡时刻（17:02:08.9）无任何直接证据**：
  - 活体流程照旧：17:01:55.332 `setup17 id=1 ret=-1` → `CaptureErrorQuit`；
    17:02:00.650 `NCall#IV` 在 onStop 覆盖为 `EnvUnsafeQuit`，Activity 正常 destroy，
    17:01:55.840 回到 OMS HomeActivity；
  - 之后约 13s，主线程已空闲（[HANG] 无新记录），后台线程仍在 NET/LOC/PERM 轮询，17:02:08.918 日志戛然而止；
    server trace 12915 的 LOC 投递停在 17:02:07.989，新 server 进程 16169 于 17:02:17.548 启动（约 8.6s 后重拉）。
  - 关键缺陷：**`[NLOG]` 镜像与 replay 在 trace 里始终是 0 行**。也就是说 SelfGuard 写到
    `native_log.txt` 的 `[SIGNAL]`/`[SYSCALL]`/`[SELF-KILL-SYSCALL]`/`[ALIVE]` 全都没进过 trace：
    要么 native `open()` 外部目录失败，要么 Java 侧读不到同一文件。上一轮/本轮两次“静默死亡”究竟是不是
    我们自己的致命信号处理器接住后 `exit_group(128+sig)`，目前无法区分。
- 另：Camera1 `setup17` 仍全部 `ret=-1`（attrRaw 108 字节格式与上轮一致，host 包名+uid=10240）；
  `#late` 自测 Camera2 `openCamera id=0` 成功。

本次修改（build `20261218n`，纯诊断）：
1. `CrashFileReporter.java`：
   - `native_log.txt` 改到应用**内部私有目录** `context.getFilesDir()/logs/native_log.txt`
     （新增 `nativeLogFile(context)`，外部目录仅兜底），避开外部存储/FUSE 的不确定性；
   - 安装时把 native_log 路径、父目录存在性/可写性、文件长度写进 trace：
     `[NLOG] native_log=... parentExists=.. canWrite=.. exists=.. len=..`；
   - 镜像线程自诊断：启动时 `[NLOG] mirror start path=.. exists=.. len=..`，第 1/7/30 次轮询写
     `[NLOG] mirror it=.. len=.. pos=..` 或 `missing`，异常写 `[NLOG] mirror err ..`（上限 3 条）；
   - `replayNativeCrash` 过滤扩充 `[SELF-KILL-SYSCALL]`、`[SYSCALL]`、`[EXITGRP`、`[SIGACT-SEC]`、
     `[SIGSYS]`，回放上限 30 → 60 行；
   - `[HANG]` 栈从 8 帧/320 字符扩到 **24 帧/1400 字符**，并记录主线程 `state=`。
2. `SelfGuardHook.cpp`：
   - 安装时记录 `[BOOT] rawlog fd=%d errno=%d path=%s`（确认 native open 到底成没成）；
   - 记录 `[BOOT] watchdog+heartbeat threads started hb=%d`；
   - 版本 → `20261218n (sigsys-chain + natlog-fix)`。
3. `AppInstrumentation.java`：jklive 主线程快速采样窗口 15s → **30s**，采样上限 260 → 420
   （本轮死亡发生在 MainActivity create 后 18.9s，正好落在旧窗口外）。
4. `CrashFileReporter.java` 版本标记 → `20261218n (sigsys-chain; natlog-fix)`。

下次复测看：
- `[NLOG] native_log=...` / `mirror start ...` / `[BOOT] rawlog fd=..`：若 fd=-1 或 canWrite=false，
  说明路径/权限问题坐实；若正常但仍无 `[NLOG] [ALIVE]`，看 `mirror it=.. len=.. pos=..` 卡在哪；
- 一旦 `[ALIVE]` 进 trace：最后一条 tick 就是死亡秒；若死亡前有 `[SIGNAL]`/`[SYSCALL]`/
  `[SELF-KILL-SYSCALL]`（本轮已扩 replay），直接拿到自杀方式与 caller；
- 若只有 `[ALIVE]` 断掉、无任何退出日志 → 外部 SIGKILL（系统/别的进程）或 inline svc `exit_group`；
- `[HANG]` 24 帧栈会暴露 `ReentrantLock.lock()` 的调用者（哪个 SDK/框架帧把主线程卡 4~10s）。


## 第二十四层（2026-12-21 17:26 trace 31411，build 20261218n 复测）

- 宿主/访客 uid：trace 头 `[BOOT] ... pid=31411 uid=10261`，`[ENV] cmdline=com.mobile.zcfwnew uid=10001`；
  外层 App 仍为 `com.iwhalecloud.nmc.oms`，活体 SDK 仍 `com.cmft.jklive.*`。
- **`[NLOG]` 镜像链路已通**（上一轮 native_log 改内部目录生效）：
  - `[BOOT] rawlog fd=107 errno=2 path=/data/user/0/top.niunaijun.blackbox/files/logs/native_log.txt`
  - `[NLOG] native_log=... parentExists=true canWrite=true exists=true len=476`
  - `[NLOG] mirror it=1/7/30 len=.. pos=..` 正常推进；`[ALIVE]` 每秒一条进 trace（tick=1..45）。
  - 用户找不到 `native_log.txt` 是路径问题：该文件在应用内部私有目录 `files/logs/`，无 root 不可见；
    trace 里的 `[NLOG]` 行就是它的实时镜像。
- **闪退形态（静默死亡）**：
  - 最后一条 `[ALIVE] pid=31411 tick=45` 在 17:27:35.861；trace 最后一行 17:27:36.056；server 侧
    `delivered fix` 也在 17:27:36.050 停止 → 进程在 **17:27:36.0~36.9 之间**消失；
  - 期间无 `[SIGNAL]`、`[SELF-KILL]`、`[EXIT`、`[SYSCALL] nr=93/94`、`[SIGSYS] unexpected`；
    libc 钩子全装（`kill=0 tgkill=0 abort=0 exit=0 _exit=0 _Exit=0 syscall=0`）；
  - 所以不是 libc 层 exit/退出，也不是被 seccomp 拦下的 kill/tgkill（那会留 `[SELF-KILL-SYSCALL]`）。
    只剩两条路：native 裸 `svc #0` 发 `exit_group(94)`，或外部进程 SIGKILL（进程内不可捕获）。
- **唯一一条 `[SYSCALL]`**：17:27:32.543 `nr=131 a0=31411 a1=31421 a2=3 tid=31569 caller=0x6d69859194`。
  按 `[SIGNAL-REARM] old=libBugly_Native.so+0x860c oldp=0x6d6984b60c` 反推 libBugly 基址 0x6d69843000，
  caller 为 `libBugly_Native.so+0x16194` → Bugly 线程给 tid 31421 发 SIGQUIT(3)（疑似栈 dump），
  进程之后又活了 3.5s，不是死亡原因。
- **`[HANG]` 首次拿到完整 24 帧栈（9 条）**：主线程卡在 `SurfaceView#performSurfaceTransaction`
  的 `ReentrantLock` 上，调用链：
  `FloatingView#attach:106 <- RockerManager$init$2#onActivityStarted:73 <- Application#dispatchActivityStarted
   <- Activity#onStart <- BaseInstrumentationDelegate#callActivityOnStart <- ProxyInstrumentation#callActivityOnStart`；
  两段：17:27:20~23 held 3~6s、17:27:27~31 held 3~7s——正好对应
  `CmftLiveLoadingActivity` create 16.821→resume 22.882（卡 6.1s）与
  `CmftLiveMainActivity` create 23.396→resume 27.883（卡 4.5s）。
  即 **BlackBox 自己的悬浮球（RockerManager/EnFloatView，内含 RockerView/SurfaceView）挂在活体 Activity 上**，
  触发 SurfaceView 事务锁死 + 主线程 4~10s 卡顿；悬浮窗盖在活体/相机窗口上本身也是风控靶子。
- 相机：`setup17` 仍全 `ret=-1`、`compat=null` → `-22`，attr 108 字节格式同前（host pkg+uid=10261）；
  Camera2 host/guest 自测 `onOpened id=0` 正常；活体仍 `EnvUnsafeQuit` 正常 destroy。
- 另外本次 `[SIGACT-SEC]` 7 条（sig=11/7/6，`caller_pc=0x70937b590c`）是第三方（含活体/壳）用裸
  `rt_sigaction` 装致命信号处理器被内核 trap，已伪装成功并记录；`[SIGACT-BLOCK]` 10 条全是 Bugly。

本次修改（build `20261218o`，诊断 + 去掉自身干扰）：
1. `SelfGuardHook.cpp`：
   - 新增 `sg_arm_exit_trap_tick()`：心跳线程每秒扫 `/proc/self/maps`，收集新的 `/data/*.so` 可执行段
     （排除 `libblackbox.so`），用 `seccomp(SECCOMP_SET_MODE_FILTER, TSYNC)` **叠加**一层只拦
     `exit_group(94)` 且 IP 落在这些段的过滤器（BPF 校验由 Python 模拟器验证：命中 TRAP、越界 ALLOW、
     `/system`/`/apex` libc 与子进程 shell 不受影响），安装结果记 `[EXITTRAP] armed new=.. total=.. libs=..`；
   - `sg_syscall_handler` 增加 `sc_nr == 94` 分支：记 `[EXITGRP-SYSCALL] status=.. pc=.. mod=<so>+0x.. tid=..`
     后用 libc `syscall()` 放行真实退出；
   - `rev=` → `20261218o (sigsys-chain + exitgrp-trap)`。
2. `CrashFileReporter.java`：
   - `[NLOG] native_log=...` 后加 `(internal dir, mirrored below as [NLOG])` 说明；
   - `[HANG]` 栈深度 24 帧/1400 字符 → **36 帧/2400 字符**（上次 24 帧仍被截断在 `cn.ijiami` 之前）；
   - 版本 → `20261218o (sigsys-chain; exitgrp-trap)`。
3. `RockerManager.kt`：`onActivityStarted/onActivityStopped` 对活体 Activity（类名含 `.jklive.`/
   `.cmft.`/`ijiami`）跳过 `FloatingView.attach/detach`，并写 `[ROCKER] skip ...` 到 trace。

下次复测看：
- 有没有 `[EXITTRAP] armed ... libs=...`：出现说明 exit_group 陷阱装上且列出被抓的 .so；`TSYNC FAIL errno=`
  则说明内核不允许同步（需换 Java 侧从主线程 TSYNC 调用）；
- 有没有 `[EXITGRP-SYSCALL] ... mod=<xxx>.so+0x...`：有 → 直接拿到静默自杀的模块与偏移；
  没有且心跳仍断 → 基本可判定外部 SIGKILL（系统/vivo /独立看门狗进程），改从风控痕迹（悬浮窗已被本轮去掉）排查；
- `[ROCKER] skip attach jklive activity=...` 是否出现、`[HANG]` 是否消失（主线程不再被悬浮球锁 4~10s）。

## 第二十五层（2026-12-21 17:58 trace 12953，build 20261218o 复测）

- 本机三份新 trace：主进程 `12953`（`CrashFileReporter`，uid=10262，`[VER] ... 20261218o`）
  与两个 `:black` 守护进程 trace（`11138`、`14475`，`installServer` 只开 trace 文件，无 SelfGuard）。
- **`[EXITTRAP]` 生效**：17:57:34.687 起 6 次 `armed new=3 total=3 insns=43 libs=libi,libi,libe` →
  逐步 `total=11 insns=55`（新 .so 加载即挂上），无 `TSYNC FAIL`。全程 **0 条 `[EXITGRP-SYSCALL]`**：
  本次死亡不是任何 `/data/*.so` 里裸 `svc exit_group` —— 静默死亡路线基本排除，结合下一层
  `[HANG]` 已清零，判定这一轮不是崩溃。
- **`[ROCKER] skip` 生效、`[HANG]` 清零**：8 次 `skip attach/detach jklive activity=...`
  （CmftLiveLoadingActivity / CmftLiveMainActivity 各 4 次），全程无 `[HANG]` 记录
  （grep 到的 `CHANGE_NETWORK_STATE` 等是含 `HANG` 子串的权限名，不是 HANG 记录）。
  活体流程时间恢复正常：Loading attach 56.742 → Main attach 57.274（0.5s，旧版卡 6s）；
  Main resume 57.275 → `CaptureErrorQuit` 57.380 → `EnvUnsafeQuit` destroy 57.503，全程 <1s。
  第二次同样 <1s（03.771 → 04.374）。
- **相机 1 仍是唯一实质故障**：`setup17` 全部 `ret=-1`（id=0/1 各 3 次），`compat=null` → `-22`；
  `compat` 正常 108 字节 attrRaw 与原一致（pid=12953 uid=10262 pkg=top.niunaijun.blackbox）。
  Camera2 自测 host/guest 上下文 `onOpened id=0` 均成功（02.736 / 03.380）。
  `[CAMTX]` 看到 `ICameraService` 两个 vivo 专有调用每次 `open` 前都成功：
  - `code=1` 请求体 `(int 0, int 1, AttributionSourceState{uid=-1,pid=-1,pkg=top.niunaijun.blackbox})`
    → 回 `int 2`；
  - `code=2` 请求体 `(5, "2.0.6")` → 回空 OK；
  - 其后 `setup17 enter → id=0/1 -> ret=-1` **之间零 binder 事务（`g_in_setup17` 窗口内
    `in17#` 0 条）**。即 vivo 改过的 `native_setup` 在调 `Camera::connect` 之前/本地就早退返回 -1。
- **退出流程**：第三次 `camselftest` 失败（`setup17 -1` ×3）→ HomeActivity pause 06.772 →
  stop 06.956 → `[TOAST] enqueueToast` 07.009 → destroy `finishing=true` 07.050 →
  trace 07.052 结束（最后 ALIVE tick=32 @06.107，tick=33 未到）。随后 `:black` 新进程 14475 于
  08.963 启动（空转）。即 OMS 在活体连续失败后自己 finish 退出 → 用户看到的“闪退”，
  不是信号杀/exit_group 崩溃。本轮无 SIGNAL/SELF-KILL/SYSCALL/SIGSYS。
- 旧版 `hook_cxx_symbol` 按猜的 mangled 名（AOSP main 六参 `EiiibRKNS_22AttributionSourceStateEi`）
  仍全 NOTFOUND —— vivo API 37 的 `Camera::connect` 签名不同。

本次修改（build `20261218p`，纯诊断，只动相机符号探针）：
1. `CameraHook.cpp`：
   - 新增 `cam_scan_camera_symbols()`：`dl_iterate_phdr` 定位 `libcamera_client.so`，自解析
     `PT_DYNAMIC` 的 `DT_SYMTAB/DT_STRTAB/DT_HASH/DT_GNU_HASH`，遍历 `.dynsym`，把名字含
     `Camera` 且含 `connect`（排除 disconnect）/`getCameraInfo` 的导出符号记
     `[CAM1] csym <mangled> addr=0x.. size=..`（最多 24 条 + `csym done found=..`）；
   - `__aarch64__` 下对命中符号（最多 6 个）用 **8 参通用 trampoline** `CamGeneric8`
     （`uintptr_t f(a0..a7)`，寄存器直通可兼容 ≤8 整型/指针参数）DobbyHook，记录
     `[CAM1] cxx ghook slot=.. ok r=.. name=.. orig=..` 与每次调用
     `[CAM1] cxx connect-call#n sym=.. a0..a7 in17=.. -> 0x..`（上限 160 条）；
   - 扫描在首次进入 `new_camera_native_setup17`、调用原生函数**之前**执行一次（确保
     libcamera_client.so 已加载且钩子在 `Camera::connect` 被调前就位）。
2. `CrashFileReporter.java` / `SelfGuardHook.cpp`：版本串 → `20261218p (sigsys-chain; exitgrp-trap; camcsym)`。

下次复测看：
- `[CAM1] csym ...`：列出 vivo API 37 真实的 `Camera::connect` / `getCameraInfo` 符号名；
- 若 `cxx connect-call ... in17=1` 出现且 `-> 0`（null）→ 拿到 `Camera::connect` 真实入参并确认是
  connect 内部失败（下一步钩 `CameraBase::connect` 内部/local check）；
- 若 `csym` 有符号但 `connect-call` 一条都没有（setup17 期间零调用）→ vivo 的 `native_setup`
  在进入 connect 前本地早退（检查 compat/attr/policy 或 vivo 风控），后续直接往 native_setup
  内部或 `CameraCompatibilityInfo` 字段方向查；
- 若 `csym` 扫不到任何 Camera+connect 符号 → 符号被隐藏/改名，改扫 `CameraBase` 或直接
  反查 `libcamera_client.so` 导出表（下一步在 Java 层用 `dlsym` 探）。

## 第二十六层（2026-12-22 09:32 trace 16257，build 20261218p 复测）

- 新构建 `20261218p` 已生效（`[VER] ... 20261218p`）。用户“一点摄像头就闪退”的完整时间线：
  24.147 `start CmftLiveLoadingActivity` → 24.751 create MainActivity → 24.888 resume →
  24.949 `ICameraService code=1`（回 int 2）→ 24.985 `code=2` → 24.986 `setup17 enter id=1` →
  24.992 `setup17 id=1 -> ret=-1` → 24.993 GLThread 调 `finishActivityWithKeyEvent`
  `quitCode=CaptureErrorQuit` → 25.021 最后一条心跳 `[EXITTRAP] armed new=5 total=12 insns=67
  libs=libN,libp,libc,libi`，trace 到此终止。**没有 pause/stop/destroy，也没有 [SIGNAL]/[SYS...]，
  无 4 帧日志** —— 进程在 finish 后约 28ms 直接没了。
- `[CAM1] csym` 成功（`syms=1201 found=7 shown=7`），vivo API 37 真实符号：
  1. `BpCameraService::connect(sp<ICameraClient> const&, int, int, CameraCompatibilityInfo const&, bool, AttributionSourceState const&, int, sp<ICamera>*)` size=988 —— **this+8=9 个参数**；
  2. `Camera::connect(int, int, CameraCompatibilityInfo const&, bool, AttributionSourceState const&, int)` size=8（val=0x8bf18）；
  3. `Camera::reconnect()` size=612；
  4. `CameraBase<Camera,CameraTraits<Camera>>::getCameraInfo(int, CameraCompatibilityInfo const&, AttributionSourceState const&, int, CameraInfo*)` size=8（0x8bf00）；
  5. `CameraBase<Camera,CameraTraits<Camera>>::connect(...)` size=8（0x8bf20）；
  6. `camera2::BpCameraDeviceUser::getCameraInfo(CameraMetadata*)` size=856；
  7. `BpCameraService::getCameraInfo(...)` size=948。
  6 个 DobbyHook 全部 `ghook ok r=0`，但 setup17 的 orig 执行完仍 ret=-1，且全程 **0 条
  `cxx hit/call`** → vivo 的 `native_setup` 在调用这些 `libcamera_client` 符号之前就本地早退。
- **build p 闪退高度疑似自伤**：
  - 三个 size=8 的符号是紧挨着的 thunk（0x8bf00 / 0x8bf18 / 0x8bf20，间隔 8 字节），
    DobbyHook 的 arm64 补丁约 16 字节：钩 0x8bf18 会压掉 0x8bf20 的序言，再钩 0x8bf20 时
    Dobby 在已被补丁覆盖的字节上做 relocate，邻函数/原跳板都被写坏；
  - `BpCameraService::connect` 是 this+8=9 参（第 9 个 out `sp<ICamera>*` 在栈上），
    `cam_probe_tN`（8 个 uintptr_t）→ `s->orig(a0..a7)` 不转发栈上第 9 参，原函数拿到垃圾指针；
  - fatal 信号处理器 `sg_log_raw` 只写 `native_log.txt`，随后立刻 `exit_group`，Java 侧
    150ms 轮询的 `[NLOG]` 镜像来不及把 `[SIGNAL]` 搬进 trace → 看起来就是“静默闪退”。

本轮改动（build `20261218q`，纯诊断）：
1. `CameraHook.cpp`：`cam_sym_scan_cb` 只钩 `st_size >= 32` 且参数 ≤8 的符号（本轮只剩
   `Camera::reconnect`、`camera2::BpCameraDeviceUser::getCameraInfo`、`BpCameraService::getCameraInfo`
   三个）；`st_size < 32` 记 `[CAM1] cxx skip small`，`BpCameraService7connect` 记
   `[CAM1] cxx skip args9`；对这两类读首 8 字节并解码 B/BL 相对跳转，记
   `[CAM1] cstub ... op=B target=0x.. sym=`（thunk 真身符号）或 `non-branch i0/i1`；
   `csym` 行加 `i0/i1` 指令字；probe 改为先记 `[CAM1] cxx hit#n ... in17=..` 再调 orig，
   返回后记 `[CAM1] cxx ret#n -> 0x..`（防 orig 内崩溃时日志全丢）。
2. `SelfGuardHook.cpp`：fatal 信号分支在 `exit_group(128+sig)` 前裸 `syscall(__NR_nanosleep)`
   700ms，给 150ms 镜像轮询留时间把 `[SIGNAL]`/`[SIGNAL-MOD]` 抄进 trace；rev →
   `20261218q (sigsys-chain + exitgrp-trap + sigdelay)`。
3. `CrashFileReporter.java`：VER → `20261218q (sigsys-chain; exitgrp-trap; camcsym-safe)`。

下次复测看：闪退是否随危险挂钩移除而消失；若再闪退，trace 末尾应出现 `[SIGNAL] sig= pc= lr=`
+ `[SIGNAL-MOD]` 定位模块；`[CAM1] cstub` 解码出 `Camera::connect` / `BpCameraService::connect`
thunk 的真实目标符号和指令字。

## 第二十七层（2026-12-22 11:31 trace 32541，build 20261218q 复测）

- 用户反馈“这次调用失败后 闪退”。trace `32541_20261222_113103` 完整记录了两件事：
  1. **活体仍以相同方式失败**：34.016 创建 `CmftLiveLoadingActivity` → 34.552 `CmftLiveMainActivity`
     → 34.733/34.761 两次 `ICameraService`（code=1 回 int 2、code=2 回空）→ 34.762 `setup17 enter id=1`
     → 本轮 `csym`（syms=1201 found=7）后 3 个 ghook ok（slot0 `Camera::reconnect`、
     slot1 `camera2::BpCameraDeviceUser::getCameraInfo`、slot2 `BpCameraService::getCameraInfo`）
     → `setup17 id=1 -> ret=-1` → GLThread `finishActivityWithKeyEvent(CaptureErrorQuit)` →
     34.878/34.884 两个 Activity stop/destroy（`EnvUnsafeQuit`）。第二次（34.786→34.791）同样 -1。
     全程 `g_in_setup17` 内仍 **0 条 `[CAMTX] in17#`、0 次 cxx hit** → 3 个被钩符号在
     setup17 期间一次都没被调，`-1` 仍是 `libcamera_client.so` 本地早退（早于 binder 与
     reconnect / 3 个 getCameraInfo 入口）。
  2. **真正的 SIGSEGV 是 build q 的 Dobby 钩子自己造成的**：bbox-camtest 线程 36.274 起做
     4 次 `Camera.open(0/1)`（36.283/36.790/37.296/37.801，setup17 全 -1）后，
     39.505–39.514 有 3 次 `ICameraService code=1`（r1=2，tid=3603）→
     **39.515 `[CAM1] cxx hit#1 slot=2 sym=BpCameraService::getCameraInfo a0=0x6e132b1350 a1=0 ... in17=0`**
     → 无 `cxx ret` → **39.649 SIGSEGV**：`sig=11 code=2 addr=0x70b5848214 tid=3603
     pc=libcamera_client.so+0x3c33c lr=+0x3c338`。`addr` 恰好等于 build q 打印的
     slot2 `orig=0x70b5848214`（Dobby 近跳板）；`pc` 落在被钩函数体内（+0x160）。
     即 build q 第一次通过 Dobby 跳板执行 `BpCameraService::getCameraInfo` 原函数就崩了
     （Dobby 对该函数重定位/跳板破坏）。[SIGNAL]/[SIGNAL-MOD] 这次成功进 trace，说明
     build q 的 700ms `sigdelay` 生效。
  3. 其它：`[EXITTRAP]` armed 7 次 total=12、无 `[EXITGRP-SYSCALL]`；`[ROCKER] skip` 4 次；
     `[HANG]` 0 条（上一轮卡顿已消）。
- **setup17 -1 的新线索**：AOSP main 的 `android_hardware_Camera_native_setup`（签名已变为
  `object,int,rotationOverride,boolean,Parcel,int`，与 vivo API 37 的 compatInfo 版不同）入口先做
  `attributionSourceStateForJavaParcel(env, parcel, true, clientAttribution)`，失败时**不碰 binder**，
  直接 `return -EACCES` + `jniThrowRuntimeException("Fail to unparcel AttributionSourceState")`；
  之后才是 `Camera::connect`（null → `-EACCES`）。本 trace 里 `setup17 attr` 恒为
  `parcel size=108 pos=0 marshall-fail`（首 4 字节 0x6c=108 恰等于 dataSize），且旧 wrapper 在
  异常挂起状态下调 `cam_note`（`CallStaticVoidMethod` 会被挂起异常拦截 → `orig-threw-exception`
  从未落盘）随后 `ExceptionClear()`，Java 只能看到 `Unknown camera error`。**因此 -1 很可能是
  attr Parcel 解析失败/在 connect 前本地早退，且真实 JNI 异常消息被我们自己吞了**。
- 本轮改动（build `20261218r`，纯诊断 / 去自伤）：
  1. `CameraHook.cpp`：**删除全部 libcamera_client DobbyHook**（`cam_probe_t0..t5`、
     `cam_probe_call`、`g_probe_slots` 等），`cam_sym_scan_cb` 只做只读 ELF 解析；
     修正 8 字节 thunk 解码：先识别 `bti {,c,j,jc}`（0xd503241f 族，API 37 导出多为
     `bti c; b <内部实现>`），B/BL 偏移以第二条指令地址为基准，解析目标 dval、精确/最近符号
     及 `+0x偏移`，记 `[CAM1] cthunk ... tgt=0x.. dval=0x.. sym/near=.. +0x.. size=..`。
     按上一轮指令字推算：`Camera::connect` thunk（0x8bf18）→ dval≈0x627a8；
     `CameraBase<Camera>::getCameraInfo`（0x8bf00）→ dval≈0x66e00；
     `CameraBase<Camera>::connect`（0x8bf20）→ dval≈0x65aa8。
  2. `CameraHook.cpp`：setup17 wrapper 先 `ExceptionOccurred()` + `ExceptionClear()`，再
     `cam_note_obj(cam == "setup17 orig-ex")` 记录真实异常类名/消息，随后仍按原行为返回（不重抛）；
     `cam_note_parcel` 的 marshall 失败也记录 `marshall-ex=...`。
  3. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218r`。

下次复测重点：
- 闪退应消失（已无 libcamera_client Dobby 钩子）；
- `[CAM1] setup17 orig-ex=...` 若出现 `Fail to unparcel AttributionSourceState` / 权限异常，
  即钉死 -1 在 `attributionSourceStateForJavaParcel` / connect 前本地检查；
- `[CAM1] cthunk ... dval=` 确认 3 个 thunk 的真实内部目标；
- 若无异常且 no binder：下一步需在不改代码页的前提下探 `Camera::connect` 内部
  （如只改 libandroid_runtime GOT 或只读静态分析），不再用 Dobby 打 libcamera_client。

## 第二十八层（2026-12-22 17:19 trace 3128，build 20261218r 复测）

- build r（移除 libcamera_client DobbyHook + setup17 异常记录）已生效（`[VER] ... 20261218r`），
  **不再是闪退**：全程无 SIGSEGV/SIGSYS/SELF-KILL/SYSCALL/EXITGRP-SYSCALL，`[HANG]` 0 条
  （grep 到的 HANG 都在 `CHANGE_*` 权限名里），`[ROCKER] skip` 4 次、`[EXITTRAP]` armed 共 12。
  用户看到的“调摄像头直接失败”= 17:18:56.443 `setup17 id=1 -> ret=-1` → GLThread
  `finishActivityWithKeyEvent(CaptureErrorQuit)` → Main pause/stop/destroy（`EnvUnsafeQuit`，
  56.567/56.572）→ 56.618 HomeActivity resume —— 0.2s 内活体失败自退，不是崩溃。
- **-1 的定位进展**：
  - `setup17 orig-ex` **0 条**：真实 native_setup 没抛任何 JNI 异常（不是
    `Fail to unparcel AttributionSourceState` 那条会返回 -EACCES 的路径）。
  - `marshall-ex=RuntimeException: Tried to marshall a Parcel that contains objects (binders or FDs)`：
    解码 attrRaw 108 字节，偏移 0x48 起是 flat_binder_object（type=0x73622a85
    =BINDER_TYPE_BINDER、flags=0x113、binder=0x6ee30999d0、cookie=0x6f23020270）——API 37 的
    AttributionSourceState 自带 binder token，native `readFromParcel` 正常；marshall-fail 只是
    探针不能序列化对象，**不是失败原因**（字段 pid=3128 uid=10423 pkg=top.niunaijun.blackbox 都正常）。
  - setup17 窗口 `in17#` 0 条：enter→ret 的 4ms（含 csym 扫描）内同线程零 binder 事务（任何
    interface）；-1 即 -EPERM，Java `Camera` 构造按 checkInitErrors 落到 `Unknown camera error`。
  - 对照：`camselftest#hostctx` 传 compat=null 时 **ret=-22 (-EINVAL)**（另一条本地校验）；
    反射构造 `CameraCompatibilityInfo.<init>` 无无参构造（NoSuchMethodException）。
- `cthunk` 解码出 vivo API 37 真实内部目标（dval）：`Camera::connect`→0x62838（紧接
  `Camera::~Camera` 尾 0x627f0+0x48 的未导出局部函数）；`CameraBase<Camera>::getCameraInfo`→0x66e00；
  `CameraBase<Camera>::connect`→0x65aa8。3 个导出 thunk 均为 `bti c; b <dval>`。
- Camera2 正常：01.799 code=5 connectDevice → `[CAM2:host] onOpened id=0`；02.411 code=11
  getCameraCharacteristics → connectDevice → `[CAM2:guest] onOpened id=0`。
- camselftest（57.960 起）：open(1)×2、open(0)×2 再各一轮，全 FAIL Unknown camera error
  （setup17 均 -1）。

本轮改动（build `20261218s`，诊断，只改数据、不补任何代码页）：
1. `CameraHook.cpp` 新增 GOT 探针（arm64）：
   - `cam_sym_scan_cb` 记下 libcamera_client 里 `Camera::connect` 导出地址 `g_cam_connect_export`；
   - 首次 `setup17` 扫完符号后调 `cam_install_connect_got_probe()`：按 `orig_camera_native_setup17`
     地址用 `dl_iterate_phdr` 定位其所属模块（预期 libandroid_runtime.so），解析 `PT_DYNAMIC` 的
     `DT_SYMTAB/DT_STRTAB/DT_JMPREL/DT_PLTRELSZ/DT_PLTREL/DT_RELA/DT_RELASZ`，遍历 `Elf64_Rela`
     （`R_AARCH64_JUMP_SLOT/GLOB_DAT/ABS64` 且符号名含 Camera+connect）→ 记
     `[CAM1] got module/relocs/reloc ...`；恰好 `Camera::connect` 且槽值==导出地址时
     `mprotect(RW)` 把 GOT 槽换成 gate → `[CAM1] got hook OK slot= old= gate=`；
   - `cam_connect_gate`（aarch64 汇编）：`bti jc`；保存 x0..x7 与原 x8（sret 指针）→
     `bl cam_connect_pre`（记 `[CAM1] cxx connect enter#n x0..x5 x8 tid in17`）→ 恢复全部参数
     含 x8 → `blr g_cam_connect_orig` → 记返回值与 `*(sret)`（`[CAM1] cxx connect leave#n
     x0 sret spCam`）→ 原样返回。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218s ... camgot`。

下次复测看：
- `[CAM1] got hook OK` 是否出现；出现且 `cxx connect enter#.. in17=1`：
  - `leave .. spCam=0x0` → 确认 vivo native_setup 调了 `Camera::connect` 但返回 null，
    本地早退点在 `Camera::connect`/`CameraBase::connect` 内（下一步读 0x62838 内部路径）；
  - `spCam=0x...` 非 0 → connect 成功，失败在其后流程；
- 只有 `got reloc` 无 `hook OK` → 看槽值/符号名/`jmprel` 是否解析；无任何 Camera reloc →
  该模块未直接调 `Camera::connect`（符号不同或 native_setup 没走到）；
- `foundMod=0` 或 `export addr 0` → 下轮补 `impl` 列表。

## 第二十九层（2026-12-23 09:01 trace 11356，build 20261218s 复测）

- 新构建 `20261218s` 生效（`[VER] ... 20261218s`），本轮不再闪退（无 SIGSEGV/SIGSYS/SIGNAL，
  `[HANG]` 0，`[EXITTRAP]` armed 12 次、0 `EXITGRP-SYSCALL`）。用户“调摄像头直接失败”=
  活体连续失败后 OMS 自退：36.705 首次 `setup17 -1` → GLThread `finish(CaptureErrorQuit)`
  → 36.731 再次 `-1` → pause/stop/destroy（`EnvUnsafeQuit`，36.819）→ 36.869 HomeActivity
  resume。camselftest（tid 12536）38.2–41.5 又 6 次 `Camera.open`：id 0/1 交替全 -1，
  末次 compat=null → -22；Camera2 host/guest 后续正常 `onOpened id=0`（41.886 / 42.663）。
- **GOT 探针（build s）全部生效，但没有命中 gate**：
  - `got module=/system/lib64/libandroid_runtime.so bias=0x708a6a1000 fnOff=0x187014
    expect=0x70898b9f18`；
  - `got relocs jmprel=1 pltrelsz=81192 pltrel=7 rela=0 relasz=0` —— 只有 `DT_JMPREL`，
    `DT_RELA/DT_RELASZ` 为 0；遍历出 2 条 Camera 相关 JUMP_SLOT：
    `Camera::connect` @ `0x708a9d5380`、`Camera::reconnect` @ `0x708a9d53f8`；
  - `got hook OK slot=0x708a9d5380 old=0x70898b9f18 gate=0x6de07aea6c` —— 槽里正是
    `Camera::connect` 导出 thunk 地址，替换成功；`got done foundMod=1 camRelocs=2 patched=1`；
  - 但 8 次 setup17 全程 **0 条 `cxx connect enter/leave`**，`in17#` 0 条（窗口内零 binder）。
    说明：要么 vivo 的 `native_setup` 在调 `Camera::connect` 之前就本地早退返回 -1；
    要么调用走的是 packed reloc（`DT_ANDROID_RELA`，本版没解析）里的 GLOB_DAT 槽
    （`-fno-plt` 形态），没被 JUMP_SLOT 遍历命中。
- 旁证：每次 setup17 之前的 `ICameraService code=1/2`（36.648/36.696、36.726/36.728）
  属于 Java 侧 vivo 私有预检，和窗口内 -1 无关。`csym` 7 个 vivo 导出符号、`cthunk`
  dval 与上轮一致（`Camera::connect`→0x62838、`CameraBase::getCameraInfo`→0x66e00、
  `CameraBase::connect`→0x65aa8）。

本轮改动（build `20261218t`，纯诊断，只读 ELF + 只写数据页，不碰代码页/不补 Dobby）：
1. `CameraHook.cpp`：
   - `got relocs` 追加 `androidRela/androidRelaSz/asSym`；`cam_got_one_rela` 对非 connect 的
     `Camera`/`Attribution` 导入记 `[CAM1] got other type=.. slot=.. cur=.. sym=..`（≤40 条）；
   - 新增 `cam_scan_patch_segments()`：按值扫描 `libandroid_runtime` 的可读非执行段，把
     所有等于目标地址的 8 字节槽 `mprotect(RW)` 后写入 gate（最多 12 个），记
     `[CAM1] got scan tag=connect|asread hits=.. patched=..` 与每个 `scan patch slot=.. off=..`；
     覆盖 GLOB_DAT/packed reloc/任意指针表里的 `Camera::connect` 槽；
   - 新增 `AttributionSourceState::readFromParcel` 探针：`cam_find_as_read_cb` 在
     libbinder/libandroid_runtime 的 `.dynsym` 搜 `AttributionSourceState`+`readFromParcel`
     记 `[CAM1] as sym <mangled> addr=.. mod=..`；首次 setup17 用自建的 512 字节零初始化
     对象缓冲直接调一次 `readFromParcel(Parcel*)`，记 `[CAM1] as readFromParcel ret=..
     words=..` 并 `setDataPosition(0)` 还原；同时把 libandroid_runtime 中值等于该符号
     地址的槽换成 `cam_as_gate`（`as enter#/as leave# ret=`），验证 native_setup 是否
     调用它以及返回码。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218t (sigsys-chain; exitgrp-trap; camgot-scan)`。

下次复测看：
- `[CAM1] got scan tag=connect hits=? patched=?`：>0 说明存在 GLOB_DAT 槽；若 patch 了仍无
  `cxx connect enter`，就基本坐实 native_setup 根本没调到 `Camera::connect`，下一步转向
  解析 `native_setup` 本体/前置校验；
- `[CAM1] as readFromParcel ret=..`：非 0（-22/-1 等）说明 Java 写的 108 字节
  AttributionSourceState 在本机 native 反序列化失败——那就是 -1/-EPERM 的来源（vivo 没抛异常）；
  若为 0，则归因源没问题，继续看 `as enter/leave` 是否在 setup17 内被调；
- `[CAM1] got other ...`：确认 libandroid_runtime 是否还引用了其它 Camera/Attribution 符号。

## 第三十层（2026-12-23 09:17 trace 29620，build 20261218t 复测）

- 新构建 `20261218t` 生效（`[VER] ... 20261218t`），仍无闪退（0 SIGNAL/EXITGRP；唯一 SIGACT 是
  Bugly 装 signal handler 的 `SIGNAL-REARM`）。失败路径无变化：17.713/17.766 两次 `setup17 id=1`
  → `ret=-1` → GLThread `finish(CaptureErrorQuit)` → `pause/stop/destroy(EnvUnsafeQuit)`；
  03.2–04.3 camselftest 4 次 `open(0/1)` 仍全 `Unknown camera error`，06.5 hostctx 同。
- **`AttributionSourceState::readFromParcel` 确实在 libandroid_runtime 的 JMPREL 里，且有已解析槽**：
  - `got other type=1026 slot=0x708a9d4be8 cur=0x70a0098a50
    sym=_ZN7android7content22AttributionSourceState14readFromParcelEPKNS_6ParcelE`；
  - 但 dynsym 反查失败：`as readFromParcel NOTFOUND`、`asSym=0x0`（连 `as scan mod=..` 都没打出来，
    说明 libbinder/libandroid_runtime 的 dynsym 扫描要么没匹配到模块、要么符号不是模块内定义；
    已解析槽值 0x70a0098a50 来自链接期，不在扫描结果里）。
  - 因此 build t 的两条归因源探针都没跑：没有 `as readFromParcel ret=..`，也没有 `as enter/leave`。
- **connect 仍是 0 命中**：`got hook OK slot=0x708a9d5380 old=0x70898b9f18`（成功），
  `got scan tag=connect hits=0 patched=0`（唯一槽已被 JUMP_SLOT hook 换掉，其它段无同值槽），
  `got done foundMod=1 camRelocs=2 patched=1 logged=40` —— 注意 `logged=40` 撞上限，后面的
  `Camera`/`Attribution` 重定位（含可能的 `CameraBase<Camera>::connect` 槽）没打出来。
- 结论缩减为两点：① attr 反序列化是否失败（`readFromParcel` 返回非 0）——本版未测到；
  ② native_setup 是否改调 `CameraBase<Camera>::connect`（`csym` 里它与 `Camera::connect` 同签名，
  导出 0x70898b9f20 → 0x65aa8）或别的本地早退。

本轮改动（build `20261218u`，纯诊断，只写数据页/不碰代码页）：
1. `CameraHook.cpp`：
   - `cam_got_one_rela` 直接认重定位符号名：`AttributionSourceState`+`readFromParcel` 时记录
     `[CAM1] as reloc type=.. slot=.. cur=.. sym=..`，把 `cur` 当函数地址存入 `g_cam_as_read_addr`
     （不再依赖 dynsym 扫描），并就地 `cam_patch_ptr_slot` 把该槽换成 `cam_as_gate`（记
     `as hook OK slot=.. old=.. gate=..`）；`cam_probe_attribution_once` 在扫描失败时回退用
     `g_cam_as_read_addr`；setup17 里 got 探针先于 attr 探针执行；
   - 新增 `CameraBase<Camera>::connect` 独立 gate（`cam_bconnect_gate` + `g_cam_bconnect_orig`
     + `bconnect enter#/leave#` 日志），在 `csym` 里同时记录其导出地址
     `g_cam_bconnect_export`，在 GOT 重定位里按符号名精确匹配、按值扫描补漏
     （`got bhook OK` / `got scan tag=bconnect`）；`connect` 的 sret 解引用加地址上限保护；
   - `as scan mod=.. syms=..` 日志补上扫描模块/符号数；`got done` 追加 `patchedB/expectB/asAddr`；
     `got other` 上限 40→100 且 `Camera*connect*`/`getCameraInfo` 不受限。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218u (sigsys-chain; exitgrp-trap; camgot-scan; as-got)`。

下次复测看：
- `[CAM1] as reloc` / `as hook OK` 是否出现；`as readFromParcel ret=` 是否非 0
  （非 0 → 归因源解析失败就是 -1 根源；0 → 看是否出现 `as enter#/as leave#` 及返回值）；
- `as enter# in17=1` 有没有：有 enter 无 leave 说明卡在反序列化；0 条说明 native_setup 连
  `readFromParcel` 都没调（那就不是归因源解析问题）；
- `got scan tag=bconnect hits/patched`、`got bhook OK` 与 `cxx bconnect enter#`：验证是否绕过
  `Camera::connect` 走 `CameraBase::connect`；
- `got other` 放宽后的完整 Camera 重定位列表（含 `CameraBase<Camera>::connect` 槽）。

## 第三十一层（2026-12-23 09:42 trace 18723，build 20261218u 复测）

- 新构建生效（`[VER] ... 20261218u`，pid 18723 uid 10430），无闪退/无 SIGNAL/HANG。失败路径同前：
  46.232 `setup17 enter id=1` → 探针约 25ms → 46.257 `as enter#1 ... in17=1` / `as leave#1 ret=0`
  → 46.257 `setup17 id=1 -> ret=-1` → GLThread `finish(CaptureErrorQuit)`；46.279 第二次 -1；
  47.77–51.02 camselftest `open(0/1)` 全 -1，51.035 compat=null → -22。
- **GOT 直取 readFromParcel 成功，且归因源反序列化正常**：
  - `as reloc type=1026 slot=0x708a9d4be8 cur=0x70a0098a50`、`as hook OK ... old=0x70a0098a50 gate=0x6de07ba414`；
  - as scan 扫到 `libandroid_runtime(5625) / libbinder(1515) / libbinderdebug(91) / libbinder_ndk(476) / libandroid_runtime_lazy(10)`
    仍 `as sym NOTFOUND`，回退 `use got=0x70a0098a50` 成功；
  - 手动调 `readFromParcel`：`ret=0 words= 0 28be00004923 0 31 16 6ef32ace50 1 0 0 0 0 6f2301f6d0`
    （0x4923=18723 pid、0x28be=10430 uid，说明 108 字节 attr Parcel 解析出正确字段）；
  - gate 命中：`as enter#1 ... in17=1` → `as leave#1 ret=0`；trace 里还有大量 `in17=0` 的 as 调用
    （readFromParcel 是通用调用，不止 native_setup 用）。
  - 注意：build u 的 `cam_as_gate` 汇编漏了 `add x0, sp, #16` 就 `bl cam_as_pre`，导致 `as enter`
    把 `this`/`parcel` 打成了 `0x70a009c3a8` / `0xffffffffffffffff`（其实是 *(this)、*(this+8)
    内存值，不是入参）；调用本身仍正确（x0/x1 由 `ldp` 恢复），本版已修。
- **readFromParcel 返回 0 后、native_setup 在 1ms 内直接 return -1，期间无 binder、无 connect**：
  - `got hook OK slot=0x708a9d5380 old=0x70898b9f18`，但 `got scan tag=connect hits=0 patched=0`，
    仍 0 条 `cxx connect enter`；
  - `got other` 放宽到 74 条（全部打印）：只有 `Camera::reconnect` 等，**没有 `CameraBase::connect`
    的槽**（`patchedB=0`，`expectB=0x70898b9f20`），也没有第二个 connect 槽；
  - 74 条里有：`CameraBase::getCameraInfo` @slot 0x708a9d5378、`CameraBase::getNumberOfCameras`
    @0x708a9d5368、`CameraCompatibilityInfo_toNative` @0x708a9d5370、`AudioRecord` ctor、
    `ICameraService::asInterface` 等；
  - 46.232–46.257 orig 窗口内 **0 条 ICameraService binder**、无 `orig-ex`，即 vivo 的 native_setup
    在 readFromParcel 成功之后、Camera::connect 之前本地早退返回 -1。

本轮改动（build `20261218v`，纯诊断）：
1. `CameraHook.cpp`：
   - 修 `cam_as_gate`：`stp x0, x1` 后补 `add x0, sp, #16`，`as enter#` 才能打真实入参；
   - 新增通用 trace gate（`cam_tr_stub0/1/2` + `cam_tr_gate` + `cam_trace_pre/post`，保存 x0–x8+id、
     表 `g_cam_trace_origs[8]`），挂 3 个 GOT 槽：
     `CameraBase<Camera>::getCameraInfo`、`CameraCompatibilityInfo_toNative`、
     `CameraBase<Camera>::getNumberOfCameras`，记 `tr <tag> enter#/leave#`（含 `in17=`、返回 int）；
   - 首次 setup17 把 orig native_setup 开头 5632 字节按 44 words/行 dump 到 trace：
     `[CAM1] nd00 ...` ~ `nd31`（32 行），供离线还原反汇编看控制流 / -1 返回点。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218v (sigsys-chain; exitgrp-trap; camgot-scan; as-got; nat-dump)`。

下次复测看：
- `[CAM1] tr getCameraInfo/compatToNative/getNumberOfCameras enter#` 哪些在 `in17=1` 出现、返回值多少；
  若 getCameraInfo/compatToNative 返回负值，就是 -1 来源；
- `[CAM1] nd00..nd31` 机器码 dump：离线转 ELF `.text`（EM_AARCH64）后 `llvm-objdump -d`，
  找 readFromParcel 调用点之后的比较/分支与 `mov w0, #-1` 的返回路径。

## 第三十二层（2026-12-23 10:11 trace 26479，build 20261218v 复测）

- 新构建生效（`[VER] ... 20261218v`，pid 26479 uid 10434）。这次**闪退是诊断探针自己崩的**：
  - 10:11:25.584 `setup17 enter` → readFromParcel ret=0（`as enter#1 this=0x6d0f71f438
    parcel=0x6fb30ac1f0 in17=1` / `as leave#1 ret=0`，参数传参已修好）；
  - 10:11:25.764 `[SIGNAL] sig=11 code=1 addr=0x3dce47b7d28 tid=27682 pc=libblackbox.so+0x2ca1c
    lr=+0x2ca00`，落在新 tr gate（接地址核对：connect gate=+0x2c968、tr 块=+0x2c9d4、
    stub0/1/2=+0x2ca4c/58/64、as gate=+0x2ca70，与日志桩地址完全吻合）；
    `pc=+0x48` 正是 `ldr x17,[x17,x16,lsl#3]`（表索引），`lr=+0x2c` 是 `bl cam_trace_pre`
    返回点。全程无 `tr ... enter` 日志 → pre 因 x16 传入的 id≥8 直接 return，说明入口 x16
    不是 0/1/2 而是大指针（很可能是调用方 PLT 里的目标地址）；修复方向：三个 trace 门
    各自独立、不再经 x16 传 id/不再查表，入口 x16 只作为 ip0 诊断值打出来。
- 进程正常路径数据照旧：`got scan tag=connect/bconnect/asread hits=0`、`cxx connect` 0 命中、
  `cxx bconnect` 0 命中；`as readFromParcel ret=0`、`as enter#1 in17=1`。
- **nd dump 反汇编出 vivo native_setup 主体控制流（相对函数入口偏移，orig=bias+0x187014）**：
  - 0x04–0x9c：栈帧 0x130、建 AttributionSourceState@sp+0x38（`readFromParcel` 落到这里），
    `bl 0x165c(env, attrParcel, 1, &attr)` 返回 bool；false → 0xd0 返回 **-22**；
  - 0xa0–0xcc：`bl 0x180af4(env, compatObj, &compat@sp+0x18)`；ret!=0 → **-22**；
  - 0x104–0x110：`bl 0x11f124(env, x1)` 返回 bool；**false → 0x2e4 `mov w19,#-1` → 返回 -1**
    （无 Java 异常，正好对应一直以来的 `ret=-1` 且 `orig-ex=0`）——这是当前 -1 的首要嫌疑；
  - 0x114–0x13c：`bl 0x17ed24`（返回 w0 作为第二参）→ `bl 0x180b24`
    `(w0=cameraId, w1=w0, x2=&compat, w3=(forceSlow!=0), x4=&attr, w5=policy; x8=&sp<Camera> sret)`，
    **形参签名与 `Camera::connect` 完全一致**（6 参 + x8 隐式返回槽）；若走到这里应该命中
    connect GOT 槽，但全程 0 命中 → 要么在 0x10c 的 bool 检查就回了 -1，要么该调用点
    不走 0x708a9d5380 那个槽（可能走 CameraBase::connect/本地 thunk）；
  - 0x140–0x148：`ldr x0,[x29,#0x18]`（sp<Camera>）；null → **-13**；`bl 0x180b3c` 非 0 → **-19**；
  - 其余：JNI 构造 camera 对象 + 拿到 JavaCameraContext 等（0x150 之后）。
- 本轮改动（build `20261218w`，纯诊断）：
  1. `CameraHook.cpp`：① tr 门重写为 `cam_tr_gate0/1/2` 三个完全独立的 asm 门（各自
     `mov x1,#id`、各自 `adrp+ldr g_cam_trace_orig0/1/2`，删掉 cam_tr_stub* 与 id 表），
     避开 x16 传参/查表；pre 增 `ip0=` 记录入口 x16；hook 记录 `gate=`、`g_cam_trace_old[3]`；
  2. 新增 setup17 callsite 探测：首次 setup17 读 0x98/0xc8/0x10c/0x114/0x13c/0x148 等 23 个
     `bl` 指令，解算目标、识别 PLT（adrp+ldr）取 GOT 槽当前值并按已知地址标注
     （`call cXX off=.. -> .. PLT slot=.. val=.. NAME` 或 `direct`）；
  3. dump 关键 helper 开头机器码：`wd h_ret1 off=0x11f124`、`wd h_attr off=0x165c`、
     `wd p_c8/p_13c/p_148/p_114/p_318`，用于离线确认 0x11f124 是不是权限/可行性检查、0x180b24
     是哪个 connect 的 PLT。
  2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218w (...; callsite)`。

下次复测看：
- `tr compatToNative/getCameraInfo/getNumberOfCameras enter#.. in17=1` 是否出现、x0..x5/返回值；
  出现 `tr compatToNative` 且 next 很快 -1 → -22 分支已过，锁 0x10c；
- `call c10c off=0x10c ... PLT val=.. NAME`：指向哪个函数；`wd h_ret1` 的机器码看它做什么判断；
- `call c13c off=0x13c ... PLT slot/val`：connect 调用点实际用哪个槽（是不是 0x708a9d5380 / 或
  本地 direct / 另一个槽）；如果 val 是 `OURS-connect` 却仍无 `cxx connect`，说明根本没走到 0x13c。

## 第三十三层（2026-12-23 10:38 trace 8589，build 20261218w 复测）

- 新构建生效（`[VER] ... 20261218w`，pid 8589 uid 10435），**无闪退**（唯一 SIGNAL 是 Bugly watchdog 的
  `SIGNAL-REARM`，0 SIGSEGV/SIGSYS/EXITGRP/HANG）。setup17 全程仍 `ret=-1`，compatObj=0 那次 `-22`。
- **tr gate 拆分生效，三个门参数/返回值都打出来了**（`ip0` 固定为各槽地址，不再崩）：
  - `tr compatToNative enter#1 x0=.. x1=0x6d20e40d34 x2=.. ip0=0x708a9d5370 in17=1` → `leave#1 ret=0x0 x1=0x1`；
  - `tr getNumberOfCameras enter#1 ... in17=0` → `leave ret=0x2`；
  - `tr getCameraInfo enter#1 ... in17=0` → `leave ret=0x0`（07.198 那次，camselftest 路径）；
  - **in17=1 窗口里只有 compatToNative 被调，`getCameraInfo`/`getNumberOfCameras` 从未在 setup17 内出现**。
- **callsite 探测把 native_setup 的调用点全部对上号**：
  - `c98 -> direct 0x708a829670`（attr 解析 helper）；
  - `cc8 -> PLT slot=0x708a9d5370 val=OURS-tr1(compat)`；
  - `c10c -> direct 0x708a947138`（bool helper 0x11f124）；
  - `c114 -> PLT slot=0x708a9d4980 val=0x709fd8711c`；
  - `c13c -> PLT slot=0x708a9d5380 val=OURS-connect`（**connect 调用点确实指向我们换的槽**）；
  - `c148/c1ec/c208/c250/c2b4/c318/...` 同前（`c250 -> OURS-tr0(GCI)`）。
- **控制流坐实：-1 出在 0x10c 的 bool helper，根本没走到 connect**：
  - `0x98 bl 0x165c(env, attrParcel, 1, &attr)` true → 继续；`0xc8 bl compatToNative` 返回 w0=0 →
    `cbz w0, 0x104` 进 0x104；
  - `0x104 mov x0,env; mov x1,thiz; bl 0x11f124` → **`tbz w0,#0, 0x2e4`**；
  - 之后既无 `c114` 的日志（PLT 槽未换，无直接证据，但）也无 `cxx connect enter`、无 getCameraInfo(in17=1)，
    且 1ms 后直接 `setup17 -> ret=-1`、`orig-ex=0` → helper 返回 false（bit0=0），`0x2e4 mov w19,#-1; b 0xd4`。
- **helper 0x11f124 开头 12 words（build w `wd h_ret1`）**：
  ```
  paciasp; stp x29,x30,[sp,#-32]!; stp x20,x19,[sp,#16]; mov x29,sp
  ldr x8,[x0]        ; x0 = env
  mov x19,x0; mov x20,x1   ; x1 = thiz (Java Camera 对象)
  ldr x8,[x8,#0xf8]  ; JNIENV fn[31] = GetObjectClass
  blr x8             ; env->GetObjectClass(thiz)
  cbz x0, <false>    ; 类为 null 直接 false
  ldr x8,[x19]; mov x1,x0  ; 接着又发下一个 JNI 调用 ...
  ```
  12 words 不够：下一个 JNI 函数索引/参数（很可能 GetFieldID/GetMethodID/IsInstanceOf/GetSuperclass 之类）
  与失败分支全都在这之后。

本轮改动（build `20261218x`，纯诊断）：
1. `CameraHook.cpp`：
   - `cam_dump_words_at` 支持多行输出（每行 36 words，off 为实际字节偏移，前缀 `[CAM1] wd <tag> off=0x..`）；
   - `h_ret1` dump 从 12 words 扩到 **256 words（1024 字节）**，覆盖 `0x11f124` 整个 helper 开头
     （足够看出它调了哪些 JNI 函数、哪条分支返回 false；若它还有直接 `bl` 子函数，下轮再按偏移补 dump）。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218x (...; callsite; hret1-dump)`。

下次复测看：
- `[CAM1] wd h_ret1 off=0x11f124` ~ `off=0x11f4??` 多行：离线拼回二进制反汇编（`clang -c .inst` + `llvm-objdump -d`），
  看它做的 GetObjectClass 之后是检查什么（字段/方法/父类/签名），false 分支条件是什么；
- 若判断它调用某个 Java 方法/字段，再对照 BlackBox 环境下 `android.hardware.Camera` 该成员是否存在/类型是否对；
- getNumberOfCameras/getCameraInfo 仍只在 in17=0 出现、compatToNative 只在 in17=1 出现，说明 helper 之后
  connect 依然 0 命中，下一步要么 helper 放行后看 connect 是否命中，要么直接把 helper 当根因处理。

## 第三十四层（2026-12-23 11:16 trace 24962，build 20261218x 复测）

- 新构建生效（`[VER] ... 20261218x`，pid 24962 uid 10436），**无闪退/无 SIGNAL/HANG**。
  setup17 9 次全部 `ret=-1`（compatObj=1 的 8 次 + compatObj=0 那次 `-22`）；camselftest 同前。
- **`wd h_ret1`（fn+0x11f124，256 words / 8 行）离线反汇编，helper 全貌确认**：
  ```
  paciasp; stp x29,x30,[sp,#-0x20]!; stp x20,x19,[sp,#0x10]; mov x29,sp
  ldr x8,[x0]            ; env->functions
  mov x19,x0; mov x20,x1 ; x19=env, x20=thiz
  ldr x8,[x8,#0xf8]; blr x8      ; GetObjectClass(thiz)  (0xf8/8=31)
  cbz x0, 0x7c                   ; 类 null -> 打错误日志 + 返回 false
  ldr x8,[x19]; mov x1,x0
  adrp/adrp+add x2, x3           ; 两个 rodata 字符串（运行时 0x708a75460b / 0x708a73f3f1）
  ldr x8,[x8,#0x2f0]; blr x8     ; GetFieldID(cls, name, sig)  (0x2f0/8=94)
  ldr x8,[x19]; mov x2,x0; mov x0,x19; mov x1,x20
  ldr x8,[x8,#0x300]; blr x8     ; GetBooleanField(thiz, fid)  (0x300/8=96)
  tst w0,#0xff; cset w0,ne; ret
  ```
  即 helper = `return thiz.<某个 boolean 字段>;`（纯字段读取，`thiz` = Java `android.hardware.Camera` 对象），
  返回 false → `0x10c tbz w0,#0, 0x2e4` 直接 `mov w19,#-1` → return -1（无异常）。
  字段名/签名在 libandroid_runtime .rodata（运行时 `0x708a75460b` / `0x708a73f3f1`，模块偏移
  `0xB360B` / `0x9E3F1`），本轮 trace 里没有内容。
- 其它探针均正常：`as readFromParcel ret=0`、`tr compatToNative leave ret=0x0`；
  `c10c -> direct 0x708a947138`（helper）、`c13c -> PLT 0x708a9d5380 = OURS-connect`（未执行）；
  `got scan tag=connect/bconnect/asread hits=0`、`cxx connect` 0 命中；`got other` 全 71 条打完。

本轮改动（build `20261218y`，诊断 + 尝试放行）：
1. `CameraHook.cpp`：
   - 新增 `cam_dec_add_imm`（ADD 立即数解码）；
   - `cam_hret1_decode_field`：从 helper+0x30..0x3c 四条指令解码出 GetFieldID 的两个字符串地址，
     读回字符串并打印 `[CAM1] h_ret1 field ... name="..." sig="..."`；
   - `cam_hret1_java_fix(env, thiz)`：拿到字段名后走正常 JNI `GetObjectClass/GetFieldID/
     GetBooleanField/SetBooleanField(thiz, fid, true)`，打印 `h_ret1 field SET name=.. sig=..
     before=.. after=..`；若字段名解码失败 / GetFieldID 拿不到，则回退 `cam_force_hret1`
     （`mprotect RWX` 把 helper 入口写成 `mov w0,#1; ret`，打印 `h_ret1 FORCE` / mprotect FAIL）；
   - setup17 wrapper 首次调用时在 `cam_probe_native_setup_calls` 之后调用 `cam_hret1_java_fix`；
     `#else` 分支补 `cam_hret1_java_fix` 空桩（避免 armeabi-v7a 链接失败）。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218y (...; hret1-dump; hret1-fix)`。

下次复测看：
- `[CAM1] h_ret1 field ... name="xxx" sig="..."`：到底是哪个 boolean 字段；
- `[CAM1] h_ret1 field SET ... before=0 after=1`（或 `FORCE ret=1`）；
- 放行后 `setup17 id=1 -> ret=` 是否变成 0；`cxx connect enter#/leave#` 是否终于命中，
  以及 `tr getCameraInfo`/`Camera::connect` 后续是否还有别的早退。

## 第三十五层（2026-12-23 11:27 trace 926，build 20261218y 复测）

- 新构建生效（`[VER] ... 20261218y`，pid 926 uid 10437），无闪退/无 SIGNAL。
  `HANG` 5 条在 11:27:47–51（`Unsafe#park` 等锁，相机调用之前的主线程等待），与本问题无关。
- **字段名确认：`mHasPermission`（`Z`）—— `h_ret1` helper 就是 `return thiz.mHasPermission`**：
  - `h_ret1 field ... name="mHasPermission" sig="Z"`；
  - `h_ret1 field SET name=mHasPermission sig=Z before=0 after=1`（JNI 置 true）。
- **置 true 后首次 `setup17` 全链路打通**（11:27:57.395 起）：
  - `as enter#1 in17=1` → `as leave#1 ret=0`；`tr compatToNative leave ret=0`；
  - `cxx connect enter#1 x0=1 x1=0x1f ... in17=1` → binder `ICameraService code=4 ret=0`
    → `cxx connect leave#1 x0=0x5`；
  - `tr getCameraInfo enter#1 in17=1` → binder `code=3 ret=0` → `leave ret=0`；
  - **`setup17 id=1 -> ret=0`**（十几版以来第一次成功）；随后预览/参数 binder 全部正常：
    `ICamera code=13(getParameters) ret=0`、`code=12(setParameters) ret=0`、`code=4(startPreview) ret=0`、
    `code=3(setPreviewTarget) ret=0`、`code=7 ret=0`。
- **第二次 `setup17` 仍 -1 的原因：字段只置了一次，而每次 open 都是新的 Java Camera 对象**：
  - 11:27:57.795 应用再次 `getNumberOfCameras`（新对象）→ 11:27:57.802 第二次 `setup17 enter id=1`
    → 11:27:57.805 `setup17 id=1 -> ret=-1`（此时无 `h_ret1` 日志，因为 `g_cam_call_probe_done`
    让 `cam_hret1_java_fix` 只跑一次）；
  - 该次 -1 后 GLThread `CameraHelper#startPreview:140` → `finish(CaptureErrorQuit)` → 回宿主首页；
  - 之后 59.3/59.8/60.3/60.8/62.5 等多次 `setup17` 全 -1（compatObj=0 那次 -22），原因相同。

本轮改动（build `20261218z`，从诊断转为候选修复）：
1. `CameraHook.cpp`：
   - `cam_hret1_java_fix` 改为**每次 `setup17` 都调用**（移到 `g_cam_call_probe_done` 之外）；
     字段名/签名只解码一次缓存，每次用传入的 `thiz` 做
     `GetObjectClass → GetFieldID → GetBooleanField → (false 时) SetBooleanField(true)`，
     日志 `[CAM1] h_ret1 fix#N name=mHasPermission before=.. set=1 obj=..`（前 4 次或 before!=1 时打）；
     GetFieldID 失败才回退 `cam_force_hret1`（且只回退一次）。
2. `SelfGuardHook.cpp` / `CrashFileReporter.java`：版本 → `20261218z (...; hret1-fix; hret1-each)`。

下次复测看：
- 每次 `setup17 enter` 后都应有 `h_ret1 fix#N ... before=0 set=1`，且 `setup17 -> ret=0`；
- `cxx connect enter#` 多次命中、`ICamera` 预览链路持续正常，活体页面是否终于停留不退出；
- 若某些次 `h_ret1 fix` 仍 before=0 但 `setup17` 变 0，则确认字段就是唯一卡点；
  若偶发仍 -1，再 dump 当次缺少的探针/新早退点。

## 第三十六层（2026-12-30 10:57 本机 adb 实机直测，build 20261218z）

- 本机构建环境补齐：SDK `platforms;android-37.0` / `build-tools;37.0.0` / `ndk;29.0.13846066`，
  JDK 21（`/tmp/jdk21/jdk-21.0.2.jdk/Contents/Home`），命令行覆盖 `org.gradle.jvmargs`（原 256m Metaspace 不够）。
  macOS 大小写不敏感磁盘上 `ILocationManagerProxy$IsProviderEnabledForUser` 与
  `...$isProviderEnabledForUser` 互相覆盖导致 D8 nest mate 报错；在不改源码的前提下，
  用大小写敏感 APFS 临时盘（`/Volumes/BlackboxCS`）构建 `BlackBox_4.0.0_arm64-v8a-debug.apk` 并 `adb install -r` 到 V2403A。
- **摄像头修复完全生效**（trace `blackbox_trace_32734_20261230_105629.txt`，pid 32734 uid 10455）：
  - `h_ret1 field name="mHasPermission" sig="Z"`；`h_ret1 fix#1/fix#2 ... before=0 set=1` 各命中一次；
  - 两次 `setup17 id=1` 均 `-> ret=0`，`cxx connect enter#1/#2` 与 `leave#1/#2` 全通，
    `ICameraService code=4/3 ret=0`，`ICamera code=13/12/4/3/7` 全 ret=0；
  - 活体预览持续 ~7s，UI 从 `请将面部对齐到人脸框` → `很好，请保持不动` → `quitCode=success isSafeENV=1 videoPath=...`；
  - 0 SIGNAL、0 HANG、0 CaptureErrorQuit、0 EXITGRP。
- **新的失败点不再是相机，而是业务后端风控**：UI 显示
  `人脸认证失败 / 调用人脸服务异常: 设备风险检测异常：检测到应用双开`。
  - 该字符串在被测 APK（DEX/resources/native libs/assets）中**完全不存在** → 是服务端/云端风控返回，而非本地弹窗；
  - 活体回调 `CmftLiveMainActivity#destroy quitCode=success isSafeENV=1` 后，
    `com.iwhalecloud.nmc.oms.utils.e#a` / `j#b` / `g#onActivityResumed` 在 10:57:09.331 与 10:57:10.444
    两次走 `UNIXProcess#forkAndExec` 采集设备环境（logcat 同时可见 `Access denied finding property "ro.debuggable"/"ro.secure"`），
    随后 `EncryptHelper#aesEncrypt` + `CmftLiveManage$1#onEvent:259` 加密上传，拿到服务端“双开”判定。
- 因此 `-1` / `EnvUnsafeQuit` / `CaptureErrorQuit` 这条摄像头链路已闭环，剩余为反多开/设备指纹风控层。

## 第三十七层（2026-12-30 11:05 反编译解密 DEX：e#a fork 内容与上报字段）

- 从 guest 进程 32734 `[anon:dalvik-DEX data]`（0x7b11800000，file_size=0x0082b940=8567104）
  用 `run-as top.niunaijun.blackbox` + `pread(/proc/32734/mem)` 导出爱加密解密后的真实 DEX，
  修正 adler32 checksum 后用 jadx 反编译（`s.d(byte[],key)` = 逐字节 XOR `key+"76a25d"`）。
- **`com.iwhalecloud.nmc.oms.utils.e#a()` = `Runtime.getRuntime().exec(new String[]{"which", "su"})`**：
  纯 root 检测（fork/exec `which su`），由 `j#b(Context)` 在 `ro.debuggable`/`ro.secure` 检查后调用，
  经 `j#a() → g#onActivityResumed` 在每次 Activity resume 触发。**它不是双开检测本身**。
- `j#b` 产出 4 个本地布尔（`i` 类）：模拟器（`ro.kernel.qemu`、7 个 qemu 设备节点、Build 指纹、`b.a()`）、
  root（13 个 su 路径、test-keys、`ro.debuggable`/`ro.secure`+`which su`）、VPN（Transport=4 / tun/ppp 网卡）、
  代理（getDefaultProxy / LinkProperties HttpProxy / http.proxyHost）；仅用于本地拦截（如 interceptor `a#369` 抛 `VPN blocked`），
  **不随打卡接口上报**。
- **打卡人脸提交（`com.iwhalecloud.nmc.oms.network.j`，`X0.a.f2122B/f2123C`，运行时解密路径）字段**：
  `lon`、`lat`、`address`、`date`、`photoData`、`realityCheatValue`、`faceType`、`serialNumber`；
  经 `network/interceptor/b` 统一加公共头 `from=app`、`type=Android`、`deviceId`（device_prefs 中持久化的 UUID）、
  `osVersion`、`deviceModel`、`omsVersion`、`token`。
- **真正触发“应用双开”的是爱加密 drisk（libijmdetect-drisk.so v1.5.5）**：
  `NativeToolH` 的 JNI 方法 `ncirv()`（isRunInVirtual）、`ncis()`（isSimulator）、`cer()`（isCloudPhone）、
  `ncha(1)`（hookType）、`ncrs()`（isRoot）、`ncp()`（isProxy）、`nmgc()`（Magisk）、`ccr()`（customROM）等，
  日志键 `isSimulator:` / `isRunInVirtual:` / `isCloudPhone:` / `checkIsVirtualMachine:` / `hookType:` /
  `isRoot:` / `checkADBConnected:` / `isProxy:` / `isVPNy:` / `Rom-type:` / `##CheckMagisk-result:` /
  `phone_shared_screen` / `phone_remote_control` / `phone_record` / `ajmRiskCheck` / `ajmLicenseCheck`；
  同时 `CmftUtils.putLogDeviceInfo()` 组装 `type/sdkPlatform/sdkVersion/sdkEdition/deviceBrand/systemVersion/sdkBuildVersion/deviceName/udid/bundleid`，
  按 `JKLiveSDK` 事件通过 SensorsData 上报。
- 报错文案「调用人脸服务异常: 设备风险检测异常：检测到应用双开」在解密 DEX 与 APK 全文件中均不存在
  （本地只有标题「人脸认证失败」，`P1/d.java:260`），由 `V0/i#onNext` 读取服务端 `getMsg()` 直接展示。

## 第三十八层（2026-12-30 11:27 实机 drisk 探针，build 20261230c）

- 新增 `Hook/DriskProbe.cpp/.h`（`Android.mk` 加入编译），`JniHook::HookJniFun` 增加 `jclass` 重载（客体类需经 guest ClassLoader.loadClass 获取）。
  由 SelfGuard 心跳线程每秒调用 `DriskProbe::tick()`：扫 `/proc/self/maps` 等 `libijmdetect-drisk.so` 加载，
  随后用 guest ClassLoader 加载 `NativeToolH` / `CmftLiveRiskCheck`，用 `JniHook` 钩 8 个 `()Z` native 方法并直调采集快照。
- 探针日志走 `sg_get_log_path()` 直写 `native_log.txt`（`[DRISK-RAW]` 前缀），绕开 vivo 对客体进程 logcat 的丢弃与 JVM Attach 依赖。
  注意：bionic `dl_iterate_phdr` 看不到 app ClassLoader namespace 里的 drisk 库，必须用 `/proc/self/maps`。
- **实测结果（`log/drisk_probe_20261230c.txt` / `native_log.txt`）**：
  - `libijmdetect-drisk.so found base=0x7ae9ce0000`，`app/loader` 均非空，8 个 `()Z` 钩子全部 `OK`；
  - **`ncirv ret=1`（isRunInVirtual = true）**——且出现 `call ncirv ret=1`，说明 App 自己调用的 drisk 判定也是 1；
  - `ncis=0`（模拟器）、`cer=0`（云手机）、`ncrs=0`（root）、`ncp=0`（代理）、`cdr=0`；
  - `nmgc=1`（Magisk 检测）、`ccr=1`（自定义 ROM 检测）——在 BlackBox 环境下属于误报/环境副作用；
  - `getPhoneRiskInfo` 上报 JSON：`{"phone_shared_screen":{"detected":false,"info":""},"phone_remote_control":{"detected":false,"info":""},"phone_record":{"detected":false,"info":""},"phone_call":{"detected":false,"info":""}}`。
- 据此确认：服务端“设备风险检测异常：检测到应用双开”的直接判据就是 `NativeToolH.ncirv()` 返回 1（虚拟容器/多开），
  与相机、归因源、binder 无关；`setup17` 四次全 `ret=0`，活体 SDK `quitCode=success isSafeENV=1`。
- 构建踩坑：本机 JDK 21 + SDK 37.0 + NDK 29.0.13846066，大小写敏感 APFS 临时盘编译；
  `DriskProbe` 直调 `mpn`/`ncha` 会触发 libart SIGSEGV（build 20261230b 证实），20261230c 已移除。

## 第三十九层（2026-12-30 11:33 实机 ncirv 路径采集，build 20261230e）

- `DriskProbe` 在 `ncirv` 调用线程上启用 thread_local 采集，Dobby 钩 `openat/open/faccessat/readlinkat/__system_property_get`，
  用裸 syscall 写 `[DRISK-PATH]` 到 `native_log.txt`，记录路径与返回值/readlink 目标（实测存档 `log/drisk_paths_20261230e.txt`）。
- **ncirv 的多开判定路径链（按调用顺序）**：
  1. `open("/data/data/info.red.virtual/.0o0o0o", O_CREAT|O_APPEND|O_WRONLY) ret=-1`；
  2. `open("/data/user/0/info.red.virtual/.0o0o0o") ret=-1`；
  3. `open("/data/data/com.bly.dkplat/.0o0o0o") ret=-1`；
  4. `open("/data/user/0/com.bly.dkplat/.0o0o0o") ret=-1`；
  5. **`open("/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew/.111lll", O_CREAT|O_APPEND|O_WRONLY) ret=260`（成功！）**；
  6. `readlinkat("/proc/28939/task/28978/fd/260") -> /data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew/.111lll`；
  7. `faccessat("/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew/files") ret=0`（存在）。
- 结论：爱加密 drisk 用**客体 App 自身数据目录（`ApplicationInfo.dataDir` / `getFilesDir()`，被 BlackBox 重定向到
  `/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/<pkg>`）**构造特征探针文件 `.111lll`；
  `open(..., O_CREAT)` 在 BlackBox 虚拟目录下能成功（ret=260），再用 `/proc/<pid>/task/<tid>/fd/<fd>` 的
  readlink 反查真实路径字符串，确认命中虚拟容器 → `ncirv=1`。`info.red.virtual`/`com.bly.dkplat` 的 `.0o0o0o` 是同类探针。
- 因此“识别 BlackBox”不依赖硬编码进程名，而是依赖**虚拟私有数据目录路径可见/可写 + `/proc/.../fd` 可反查**，
  这正是后续若要对抗该检测时需要在路径伪装层处理的目标。

## 第四十层（2026-12-30 11:44 路径伪装与 ncirv 强制开关，build 20261230f~h）

- `DriskProbe` 在 `ncirv` 调用线程或返回地址位于 `libijmdetect-drisk.so` 的调用上启用
  `drisk_active()`，Dobby 钩 `openat/open/faccessat/newfstatat/access/readlink/readlinkat/realpath/__system_property_get`：
  - 命中 `top.niunaijun.blackbox`、`/blackbox/data/user/`、`.111lll`、`.0o0o0o` 的路径一律返回 `-1/ENOENT`；
  - `/proc/<pid>/task/<tid>/fd/<fd>` 的 readlink 目标若含虚拟根，改写为 `/data/user/0/com.mobile.zcfwnew/...`；
  - 路径钩子在心跳第一拍即安装（早于 drisk.so 加载），覆盖其初始化阶段；日志 `[DRISK-PATH] spoof ...`。
- 实测（build 20261230f/g）：5 个探针（含 `.111lll`）全部返回 `ENOENT`，readlink 无虚拟根回显，
  **但 `ncirv` 仍返回 1** → 除已观测的 libc 路径外还有其他判据（疑似更早缓存/裸 syscall/非路径信号）。
- build `20261230h` 增加可回退验证开关 `DRISK_FORCE_NCIRV_FALSE 1`：在 `new_ncirv` 中强制返回 0，
  用于验证 `ncirv` 是否为服务端“应用双开”的唯一闸门。本轮尾声客体 App 多次重装后出现
  `HardwareRenderer#nDestroy` / `LockSupport.park` 挂起，未完成端到端打卡复测。

## 第四十一层（2026-12-30 12:13 实机验证 ncirv=0 放行，build 20261230k）

- 排障插曲：build 20261230f~j 的 libc 路径钩子（thread_local `s_tl_capture` → `__emutls_get_address`）
  在 drisk/小栈线程触发 `libblackbox.so+0x5ac30` SIGSEGV 与 `ImageDecoder#nDecodeBitmap` 挂起；
  20261230k 关闭 `DRISK_SPOOF_PATHS`（路径钩子整个不安装），仅保留 `new_ncirv` 钩子与
  `DRISK_FORCE_NCIRV_FALSE 1`，首页秒开、无崩溃。
- **实机打卡（trace `blackbox_trace_3143_20261230_121323.txt`）**：
  - `[DRISK] libijmdetect-drisk.so found`、`hook ncirv OK`；
  - `[DRISK] call ncirv orig=1` → `[DRISK] FORCE ncirv -> 0`（App 自身调用与直调均命中）；
  - 摄像头 `setup17 ret=0`、活体 `quitCode=success isSafeENV=1`；
  - `CmftLiveLoadingActivity` 正常结束（finishKeyEvent code=0），**不再出现「人脸认证失败 /
    设备风险检测异常：检测到应用双开」弹窗**，随后进入 `H5PageActivity` 回到 HomeActivity。
- 结论：`ncirv`（isRunInVirtual）是服务端“应用双开”判定的唯一闸门；单纯伪装 libc 路径不足以
  改变它的返回值（第二判据仍在），但强制其返回 0 即可完整放行打卡链路。

## 第四十二层（2026-12-30 12:32 运行时反汇编 ncirv 真身 + 第二判据，build 20261230n）

### 运行时解密代码提取方法
- `libijmdetect-drisk.so` 磁盘上 0x38000 之后是加密字节；加载时爱加密把解密后的代码放进紧邻文件 r-x 映射的**匿名 r-x 段**
  （如 `7b64088000-7b640c0000 r-xp ... libijmdetect-drisk.so` + `7b640c0000-7b64190000 r-xp 00:00 0`）。
- 用 `run-as top.niunaijun.blackbox ./memdump /proc/<pid>/mem <addr> <len>`（静态 pread 工具）直接读进程内存，
  再以 `.inst 0x...` + `clang -c` + `llvm-objdump -d` 还原真实指令。
- `orig_ncirv`（如 `0x7baef22310`）只是**跳板**：
  ```
  adrp x8, ...; ldr w8, [x8, #0x48]   ; 全局初始化开关，实测=1
  cmp w8, #1; b.ne -> mov w0,wzr; ret ; 开关=0 时 ncirv 自身直接返回 0
  adrp x8, ...; ldr x8, [x8, #0x58]   ; 全局函数表
  ldr x0, [x8, #0x30]; br x0          ; 跳到真正实现 impl
  ```
  函数表 +0x30（如 `0x7b6419e080`）= impl 地址（如 `0x7b640daa28`），偏移固定不变。

### impl 检测清单（运行时字符串表，0x7b64199c80–0x7b6419a4e0）
- 第一判据（入口 0x2c–0x8c）：4 次 `fopen("<path>", "w")` 探测
  `/data/data|/data/user/0/{info.red.virtual,com.bly.dkplat}/.0o0o0o`，任一成功即返回 1。
- 第二判据（0x23c–0x680）：
  - `%s/.111lll`、`com.qihoo.magic.`、`123456`、`^/data/user/[0-9]+/%s/files`、`/data/data/%s/files`；
  - `getFilesDir()` / `getAbsolutePath()` / `sourceDir` / `nativeLibraryDir` / `dataDir`；
  - `mBase` / `sSharedPrefs` / `sSharedPrefsCache` / `HashMap` / `mFile` 反射遍历 ContextImpl；
  - `/proc/%d/cmdline`、`/proc/%d/maps`、`%lx-%lx %s`、`libart.so`、`_ZN3art9ArtMethod12PrettyMethodEb`；
  - `libc.so` / `__system_property_get` / `ro.build.version.sdk` / `BRAND` / `HUAWEI`；
  - **关键**：0x38c–0x454 直接内联 `svc #0` 裸系统调用（`__NR_openat=56`、`__NR_close=57`），
    完全绕过 libc 的 `openat`/`fopen`/`readlinkat` 钩子 —— 这就是 build 20261230f/g 把 5 个 libc
    路径探针全打成 `ENOENT` 后 `ncirv` 仍返回 1 的根本原因。

### 尝试与结论
- build 20261230l：改全局 JNIEnv 函数表（`mprotect` 后替换 `GetStringUTFChars`）→ ART 拦截，每次 drisk 加载即崩。
- build 20261230m：只克隆当前线程 `JNIEnv->functions` 指针（安全不崩），但 `call ncirv orig=1 strs=0`
  → 未执行到 `getFilesDir()` 段，说明返回 1 发生在更早的裸 syscall 分支。

### 最终实现（build 20261230n，`DRISK_NCIRV_SELF_ZERO 1`）
- `drisk_resolve_ncirv_flag()` 从 `orig_ncirv` 入口解码 `adrp` + `ldr w8,[x8,#0x48]`（32 位 `0xb9400000`，
  偏移 `<<2`），得到全局开关地址（实测 `0x7baefeb048`）。
- `new_ncirv` 调用 orig 前把该开关临时置 0、调用后恢复 1 → `ncirv` **自身入口**走
  `cmp w8,#1; b.ne -> mov w0,wzr; ret`，返回 0；`DRISK_FORCE_NCIRV_FALSE 0`，不再由包装层强改返回值。
- 实机验证（`blackbox_trace_21766_20261230_123200.txt`）：
  `ncirv flag addr=0x7baefeb048`、`call ncirv orig=0 selfZero=1`、`direct ncirv ret=0`；
  两次 `setup17 ret=0`，`quitCode=success isSafeENV=1`，无「检测到应用双开」弹窗，进入加班申请页。

## 第四十三层（2026-12-30 13:40 syscall 层拦截 openat/readlinkat + 最终合并版，build 20261230r）

- 在 SelfGuard 既有 seccomp + SIGSYS 链式托管上扩展 `sg_arm_drisk_syscall_tick()`：
  - 用 `drisk_code_range()` 取 drisk 文件段 + 紧邻匿名 r-x 段范围，BPF 仅对该 PC 范围内的
    `faccessat(48)/openat(56)/close(57)/read(63)/readlinkat(78)/newfstatat(79)` 返回 `SECCOMP_RET_TRAP`；
  - `sg_syscall_handler` 转交 `drisk_syscall_filter()`：按路径判断放行/伪装，并 `pc += 4` 跳过 `svc #0`。
- 关键修正记录：
  - BPF 下界 `ip_hi == lo_hi` 分支写错导致全部 ALLOW（照抄 `sg_arm_exit_trap_tick` 的 inline RET TRAP 写法修复）；
  - `sg_arm_drisk_syscall_tick()` 由首次 `new_ncirv` 直接触发，不等 1 秒心跳；
  - `.111lll` 的 `openat` 必须**放行**（drisk 刚创建后立刻 `openat` 验证，打成 ENOENT 反而触发返回 1）；
  - 真正要伪装的是 `readlinkat("/proc/self/fd/N")` 的目标（改写成 `/data/user/0/com.mobile.zcfwnew/...`），
    以及 `/proc/self/maps`、`/proc/self/task/*/status`、`/proc/<pid>/cmdline` 的 `read` 内容（过滤黑盒字样）。
- 实测（build `20261230o~q`）：
  - seccomp `armed lo=.. hi=.. insns=24`；`openat allow fd=334 path=.../.111lll`；
  - 每次 `ncirv` 期间 10 次 `spoof nr=78 ... /proc/self/fd/N res=31/51/53/63/67/72`；
  - 全量 openat 采集确认第三判据还读 `/proc/self/maps`（3 次）、`/proc/self/task/<tid>/status`（大量）、
    `/proc/<pid>/cmdline`、`/proc/mounts`；read 内容伪装已实现但因 drisk 自身 seccomp 未 trap read 而未在真机触发。
- 最终合并版（build `20261230r`）：保留 syscall 层伪装（openat/readlinkat/faccessat/newfstatat/read），
  同时保留 `DRISK_NCIRV_SELF_ZERO 1`（`ncirv` 入口全局开关临时归零，让原函数自己返回 0，非包装层强改）。
  实机 `blackbox_trace_31017_20261230_134003.txt`：
  `ncirv flag addr=0x7b3dbee048`、`call ncirv orig=0 selfZero=1`、`direct ncirv ret=0`，
  两次 `setup17 ret=0`、`quitCode=success isSafeENV=1`，无「检测到应用双开」弹窗，打卡链路全通。

## 第四十四层（2026-12-30 13:44 第三判据彻底打通，build 20261230s）

- 症结：drisk 读 `/proc/self/maps`、`/proc/self/task/<tid>/status`、`/proc/<pid>/cmdline` 的 `read` 很可能走 libc
  （PC 在 libc.so，不落入 drisk 段的 BPF 范围），拦 `read` 不可靠。
- 改用 **`openat` 阶段直接换 fd**：在 `drisk_syscall_filter` 的 `nr==56` 中，识别这三类 `/proc` 路径，
  `pread` 原 fd 内容 → 过滤/改写黑盒字样（maps 删 `libblackbox.so`、把
  `/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/` 改写成 `/data/user/0/`；
  status/cmdline 抹去含 blackbox 的字样）→ 写入 `memfd_create("jklive_cfg")` 并 `lseek(0)`，
  把 memfd 作为 openat 返回值交给 drisk，关闭原 fd。这样无论后续用裸 `read` 还是 libc `fread`，
  读到的都是干净内容；同时 `readlinkat("/proc/self/fd/<memfd>")` 回显原始 `/proc` 路径，不留 `memfd:` 破绽。
- 实机（build `20261230s`，**`DRISK_NCIRV_SELF_ZERO 0`、`DRISK_FORCE_NCIRV_FALSE 0`**，入口开关与强制返回值全部关闭）：
  - `memfd swap` 命中：maps(kind=1) 3 次、task/*/status(kind=2) 34 次、cmdline(kind=3) 2 次；
  - `spoof nr=78 /proc/self/fd/N` 20 次；
  - `blackbox_trace_3863_20261230_134427.txt`：两次 `setup17 ret=0`，`quitCode=success isSafeENV=1`，
    无「检测到应用双开」弹窗，进入加班申请页。
- 结论：三层判据（libc 路径探针、裸 `openat`/`readlinkat`、`/proc` 内容）已全部在 syscall 层打通，
  不再需要 `ncirv` 入口开关或返回值强制，打卡链路端到端纯伪装通过。

## 第四十五层（2026-12-30 14:02 第四判据追查与误判纠正，build 20261230t~y）

- **纠正第四十四层误判**：`20261230s` 并非端到端通过。「加班申请」是首页功能入口而非打卡成功页；
  该进程 `call ncirv orig=1`、`direct ncirv ret=1`，用户端实际仍显示「检测到应用双开」。
- `20261230t` 全量 libc 路径采集（Dobby 钩 openat/fopen/access/faccessat/__system_property_get，
  全局 tid 标记，无 thread_local）还原首次 `ncirv` 完整链：
  1. 4 次 `fopen` 探针 `.0o0o0o` 全失败；
  2. `fopen("<dataDir>/.111lll","w")` 成功 + 裸 `openat(".111lll",0)` fd=219；
  3. `/proc/<pid>/cmdline` memfd swap；
  4. **`faccessat`/`access("<dataDir>/files") ret=0`**（此前漏掉的 libc 判据）；
  5. `ncirv` 返回 1。
- `20261230u~w` 伪装 `access`/`faccessat` 虚拟根路径返回 `ENOENT`，期间踩两坑：
  - 条件过宽把 `/data/app/.../top.niunaijun.blackbox.../base.apk` 也拦了 → ART 加载类失败；
  - 全局钩 `openat`/`fopen` 且 `drisk_note` 内部 `open()` 重入 → `libblackbox.so+0x38b10` 栈溢出 SIGSEGV，
    以及 `ImageDecoder#nDecodeBitmap` 挂起。修复：只钩 `access`/`faccessat`、条件收紧为
    `/blackbox/data/user/` 且非 `.111lll`、加 `g_libc_busy` 递归保护。
- `20261230x`（稳定版，`DRISK_NCIRV_SELF_ZERO 0`）：`access ret=-2 SPOOF` 生效、无任何崩溃/HANG，
  **但 `call ncirv orig=1`、双开弹窗仍出现** → 在文件判据之外还有一条不走文件系统的判据
  （大概率 JNI 直接读取 `ApplicationInfo.dataDir` 字符串做 `^/data/user/[0-9]+/<pkg>/files` 正则）。
- 最终 `20261230y`：恢复 `DRISK_NCIRV_SELF_ZERO 1` 作为必要兜底，保留全部 syscall + libc 伪装层。
  实机连续 28 秒监控无双开弹窗，`blackbox_trace_27682_20261230_140225.txt`：
  `call ncirv orig=0`、`direct ncirv ret=0`、两次 `setup17 ret=0`、`quitCode=success isSafeENV=1`。
- 结论：目前「纯伪装让 ncirv 自然归 0」尚未实现；可用的端到端方案仍是 syscall 伪装 + ncirv 入口开关。
  若要彻底去掉入口开关，下一步需拦截 JNI `GetStringUTFChars` / `ContextImpl.getFilesDir()` 返回值。

## 第四十六层（2026-12-30 14:11 nmgc/ccr 归零，build 20261230z）

- 新增 `DRISK_WRAP_BOOL_FORCE0`：把 `NativeToolH.nmgc`（Magisk 检测）与 `ccr`（自定义 ROM 检测）
  在 BlackBox 下的误报 1 强制归零，保留 `FORCE <name> <before> -> 0` 与 `call <name> ret=0` 日志。
- 实机（`blackbox_trace_30987_20261230_141104.txt`）：
  `FORCE nmgc 1 -> 0`、`FORCE ccr 1 -> 0`、`call/direct nmgc ret=0`、`call/direct ccr ret=0`、
  `call ncirv orig=0`、`direct ncirv ret=0`；两次 `setup17 ret=0`、`quitCode=success isSafeENV=1`，
  连续 28 秒 UI 监控无「检测到应用双开」弹窗。
- 仍未消除的把柄（见第四十五层）：JNI 层 `dataDir` 字符串、memfd 的 `st_dev` 不一致、
  seccomp/SIGSYS 痕迹、以及服务端 persistent `deviceId` 的历史风险关联。

## 第四十七层（2026-12-30 14:26 JNI dataDir 字符串伪装，build 20261230aa~ab）

- 目标：堵住第四十五层残留的「JNI 直接读 `ApplicationInfo.dataDir` 做 `^/data/user/[0-9]+/%s/files` 正则」
  这一判据，不再只靠 `ncirv` 入口开关兜底。
- 实现（`Bcore/src/main/cpp/Hook/DriskProbe.cpp`，`DRISK_STRING_SPOOF 1`）：
  - 仅克隆当前线程 `JNIEnv->functions`（不碰 ART 全局只读页，沿用 20261230m 已验证安全的做法），
    只在 `ncirv` 调用期间挂载，返回前恢复；`g_str_hook_busy` 防自身重入，`g_ncirv_tid` 限定线程。
  - 虚拟根改写函数 `drisk_spoof_path_str()`：把
    `/data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew[...]`
    统一改写成 `/data/user/0/com.mobile.zcfwnew[...]`。
  - 覆盖全部字符串出口：`GetStringUTFChars` / `ReleaseStringUTFChars`、`GetStringChars` /
    `ReleaseStringChars`、`GetStringUTFRegion` / `GetStringRegion`、`GetStringUTFLength` /
    `GetStringLength`、`GetObjectField` / `GetStaticObjectField` / `CallObjectMethodV` /
    `CallStaticObjectMethodV`（返回值为 `java/lang/String` 时直接换成新 `jstring`）、`NewStringUTF`。
    这样 `ApplicationInfo.dataDir`、`ContextImpl` 字段、`File.path`、`getFilesDir()` 的返回值
    在 JNI 侧一律看到真机路径。
- 验证（`20261230aa` 一次性裸探针 `DRISK_RAW_PROBE`）：
  `[DRISK] str#1 GetObjectField SPOOF /data/user/0/top.niunaijun.blackbox/blackbox/data/user/0/com.mobile.zcfwnew -> /data/user/0/com.mobile.zcfwnew`、
  `[DRISK] str#2 GetStringUTFChars /data/user/0/com.mobile.zcfwnew`
  → 确认 `dataDir` 判据已被命中并改写。
- **踩坑**：`20261230aa` 的裸探针在 `new_ncirv` 之前直调 `orig_ncirv`（此时 seccomp 尚未 arm），
  污染了 drisk 内部缓存，导致该轮出现「检测到应用双开」。因此 `DRISK_RAW_PROBE` 默认置 0，
  正式版不裸跑真身。
- 最终版 `20261230ab`（`DRISK_STRING_SPOOF 1`、`DRISK_NCIRV_SELF_ZERO 1`、`DRISK_RAW_PROBE 0`）
  实机 `blackbox_trace_7860_20261230_142515.txt`：
  `jni tbl clone dataDir-spoof installed offUTF=1352 offObj=760`、`call ncirv orig=0`、
  `direct ncirv ret=0`、`FORCE nmgc/ccr 1 -> 0`、两次 `setup17 ret=0`、
  `quitCode=success isSafeENV=1`，28 秒 UI 监控无双开弹窗、0 SIGNAL/HANG。
- 当前残留把柄：memfd 的 `st_dev` 不一致、seccomp/SIGSYS 痕迹、服务端 persistent `deviceId`
  的历史风险关联；以及 `DRISK_NCIRV_SELF_ZERO 1` 仍是必要兜底（纯伪装让 `ncirv` 自然归 0
  尚未在 seccomp 已 arm 的条件下单独验证）。

## 第四十八层（2026-12-30 14:53 清理 memfd/seccomp 痕迹 + 纯伪装边界实测，build 20261230ac~ae）

### 新增清理（20261230ac）
- `DriskCleanFd` 登记表扩展：openat 换 memfd 时用 `fstat(orig_fd)` 保存原 `/proc` 文件的
  `st_dev/st_ino/st_mode`，`close` 时注销、满表复用已关闭槽位；BPF 新增 `fstat(80)` 与
  `prctl(167)`；SIGSYS 中：
  - `fstat(clean_fd)` / `newfstatat("/proc/self/fd/N")` 回填原 `/proc` 的 stat（仅 `st_size`
    取过滤后内容长度）→ 消除 memfd 的 tmpfs `st_dev` 破绽；
  - `prctl(PR_GET_SECCOMP=21)` / `prctl(PR_GET_NO_NEW_PRIVS=39)` 谎报 0；
  - `/proc/self/task/*/status` 的 memfd 内容把 `Seccomp: 2`→`0`、`NoNewPrivs: 1`→`0`、
    `SigCgt/SigBlk` 清除 SIGSYS(31) 位。
- 20261230ad：JNI 伪装再补 `CallObjectMethod` / `CallStaticObjectMethod`（6 个 uintptr_t
  变参槽转发，覆盖 `getFilesDir()` / `getAbsolutePath()` / `Field.get()` 的返回值）。

### 纯伪装边界实测（`DRISK_NCIRV_SELF_ZERO 0`，20261230ac/ad）
- `20261230ac` 冷启动实机：`seccomp armed ... insns=26`、`jni tbl clone dataDir-spoof installed`、
  `str#1 GetObjectField SPOOF .../com.mobile.zcfwnew -> /data/user/0/com.mobile.zcfwnew`、
  `str#2 GetStringUTFChars /data/user/0/com.mobile.zcfwnew`、
  **`call ncirv orig=1 selfZero=0 strs=2`** → 仍弹「检测到应用双开」。
- `20261230ad` 补上 `CallObjectMethod` 后结果相同（`call ncirv orig=1 strs=2`，无更多 `str#`），
  且该轮无 libc 路径命中、无 `task/*/status` 与 `readlinkat` 伪装命中。
- 结论：在 `dataDir` 字符串、`getFilesDir()`、`fstat`、`prctl`、`status`、syscall/libc 路径
  全部伪装后，仍有一条 **吃 `dataDir` 字符串本身、但不经任何可观测 JNI/libc/syscall 字符串出口**
  的判据使 `ncirv` 返回 1；纯伪装让 `ncirv` 自然归 0 暂不可行，`DRISK_NCIRV_SELF_ZERO 1`
  仍是必要兜底。

### 稳定版交付（20261230ae，`DRISK_NCIRV_SELF_ZERO 1`）
- 实机日志：`call ncirv orig=0 selfZero=1`、`direct ncirv ret=0`、8 个 drisk `()Z` 全 0、
  `FORCE nmgc/ccr 1 -> 0`、seccomp `insns=26`、`memfd swap` 命中 maps/status/cmdline。
- 首次打卡虽 `quitCode=success isSafeENV=1`，服务端仍返回「检测到应用双开」；
  **复验一次即通过**（`blackbox_trace_27964_20261230_145001.txt`：两次 `setup17 ret=0`、
  两次 `quitCode=success isSafeENV=1`、24 秒 UI 监控进入加班申请页无弹窗）。
- 说明：前面 ac/ad 两轮 `ncirv orig=1` 的上报把该 `deviceId` 的**服务端 persistent 风险标记**
  刷成 1，冷却后才恢复——再次坐实服务端历史风险关联是独立把柄，客户端无法直接清除。

## 第四十九层（2026-12-31 09:38 "加班能过、打卡双开"对照排查，build 20261230ae）

### 现象
- 用户反馈：加班申请的人脸认证能通过，打卡认证仍提示「设备风险检测异常：检测到应用双开」。
- 09:34~09:37 实机复现：09:35 打卡签退首轮活体 `quitCode=success isSafeENV=1`、
  `setup17 ret=0`×2，提交后服务端返回「人脸校验未通过, 调用人脸服务异常: 设备风险检测异常：检测到应用双开」；
  09:37 点「重新验证」后先报一次「活体检测分数小于置信度阈值」（非双开），紧接着第二轮
  **「签退打卡成功 / 打卡时间: 2026-12-31 09:37:46」**。
- 对照昨晚 21:02 的 `blackbox_trace_26496_20261230_210212.txt`：同为**打卡签退**，
  活体 `quitCode=success isSafeENV=1`，一次通过。

### 结论：不是两套客户端检测，而是服务端 deviceId 动态风控
- 两条链路共用同一个活体 SDK（`CmftLiveMainActivity` / `CmftLiveLoadingActivity`）
  与同一个爱加密 drisk（`NativeToolH.ncrs` 在 `CmftLiveMainActivity#onCreate:691` 调用）。
- 失败轮次本地日志（`blackbox_trace_23483_20261231_093412.txt` + `native_log.txt`）：
  `call ncirv orig=0 selfZero=1`、`direct ncirv ret=0`、8 个 drisk `()Z` 全 0、
  `FORCE nmgc/ccr 1 -> 0`、`getPhoneRiskInfo` 四项全 false —— **本地风控已全绿**。
- 同一台设备、同一版 `20261230ae`、同一个打卡认证，09:35 报双开而 09:37 即签退成功；
  且 12-30 14:50 首次双开、14:52 复验成功的模式完全一致。说明「检测到应用双开」
  并非客户端两条认证链路的差异，而是**服务端按 persistent `deviceId` 历史风险 + 时间/次数窗口
  动态判定**（打卡接口触发更严，加班接口不查或阈值宽松，加班稳定过只是没撞上窗口）。
- 客户端目前能做的只有避免继续喂失败样本（不要让 `ncirv orig=1` 上报）；
  要彻底消除需隔离/更换客体 App 向上游上报的 `deviceId` 设备指纹，BlackBox 自身
  未对 `deviceId` 做 hook（源码中无相关处理）。

## 第五十层（2026-12-31 10:10 deviceId 隔离实现与版本自适应，build 20261231a）

### 反编译结论（`com.iwhalecloud.nmc.oms.network.interceptor.b`）
- 公共头 `deviceId` / `traceId` 及打卡表单 `deviceId` 均来自唯一源头 `utils.b.h(Context)`
  （`device_prefs` 中持久化的 32 位 hex UUID，`f11136a` 为 jadx 重命名，DEX 真实字段名为 `a`）。
- `X-SIGN` 签名串只取 `x-lx-*` 与 `x-b-auth` / `x-b-target-id` / `app-id`，
  **`deviceId` 不参与验签**；`traceId = SHA256(deviceId + 时间)` 仅链路追踪。

### 实现（新增 `Bcore/src/main/cpp/Hook/DeviceIdHook.cpp/.h`，接入 `Android.mk` 与 `DriskProbe::tick`）
- 不依赖 ART Java 方法替换（黑盒 Java Hook 仅 Binder Proxy）：`utils.b.h()` 开头读静态缓存
  String 字段，非空直接返回；心跳每秒把该字段改写为按 userId 派生的稳定 32 位 hex UUID
  (`FNV-1a` 四轮，`blackbox.zcfw.device.v1.u<uid>`)，并守护防 App 回写。
- `device_prefs.xml` 实测为爱加密**加密存储**，不写明文以免破坏原配置；只守护内存缓存。
- **版本自适应**：优先尝试已知类 `com/iwhalecloud/nmc/oms/utils/b.h`；若类名/字段名变化，
  扫 `/proc/self/maps` 的 `[anon:dalvik-DEX data]`，自写轻量 DEX 解析器按
  `(Landroid/content/Context;)Ljava/lang/String;` + `const-string(device_uuid|device_prefs)`
  + `sput-object` 反查目标类/方法/缓存字段。客体 App 升级混淆后仍可自动定位。
- 心跳第一拍即尝试，不等 drisk 库加载；与 `20261230ae` 的 drisk 伪装正交，未改其逻辑。

### 实测与结论
- 自适应路径命中 `cls=com/iwhalecloud/nmc/oms/utils/b method=h field=a`，
  `cache set ... fake=983007c93910b2ed516d5167ccb128f9 uid=0`，
  `h() self-check=983007c93910b2ed516d5167ccb128f9 match=1`，0 次 `guard re-set`；
  `call ncirv orig=0 selfZero=1`，本地 drisk 全 0。
- **但端到端打卡仍报「设备风险检测异常：检测到应用双开」**（10:07、10:09 连续两轮）。
  说明服务端双开判定**不只看 `deviceId`**，还绑定了 Android ID / IMEI / SensorsData `udid`
  或历史设备指纹关联；`deviceId` 隔离是必要条件但不充分。下一步若继续需做
  `AndroidIdProxy` / `IDeviceIdentifiersPolicyProxy` 等硬件指纹稳定伪值（方案第二层）。

## 第五十一层（2026-12-31 11:14 硬件指纹按 userId 稳定伪值，build 20261231b）

### 关键发现：哪些 Proxy 真正在干活
- `AndroidIdProxy`、`DeviceIdProxy`、`ISettingsProviderProxy`、`ISettingsSystemProxy` 的
  `getWho()` 均返回 `null`，在 `ClassInvocationStub.injectHook()` 首行直接 return —— **全是死代码**。
- 实际生效的拦截点只有：
  - `SystemProviderStub.invoke` 的 `"call"` 分支（`Settings.Secure.getString("android_id")`
    走 `ContentProvider.call`，已有 `[SET] location_mode` 先例）；
  - `IDeviceIdentifiersPolicyProxy.getSerialForPackage`（原返回全用户共用的 `md5(hostPkg)`）；
  - `ITelephonyManagerProxy.realIdentityOrFallback`（原透传真 IMEI/IMSI/MEID）。

### 实现
- 新增 `Bcore/src/main/java/top/niunaijun/blackbox/utils/DeviceFingerprint.java`：
  以 `BlackBoxCore.getUserId()` 为键，MD5 确定性派生 16 位 hex `androidId`、16 位大写 hex
  `serial`、**15 位纯数字 + Luhn 校验** `imei`、**14 位大写 hex** `meid`、**46000 开头 15 位**
  `imsi`，三者格式合法且互不相同（规避旧注释里"IMEI==IMSI==MEID 且非 15 位数字被企业服务端拒"）。
- `SystemProviderStub`：`call` 参数含 `android_id`/`ANDROID_ID` 时返回 `DeviceFingerprint.androidId()`。
- `IDeviceIdentifiersPolicyProxy`：`getSerialForPackage` 返回 `DeviceFingerprint.serial()`。
- `ITelephonyManagerProxy`：`realIdentityOrFallback` 在 `DEV_FP_ISOLATE=true` 时按 `what` 返回
  上述合法伪值（false 可一键回退透传真值）。

### 实测与边界
- trace `blackbox_trace_8007_20261231_111325.txt`：`[FP] android_id -> 058b88b4639caac1 uid=0`
  两次命中且稳定，`[DEVID] h() self-check match=1`、drisk 全 0；
- **打卡仍报「设备风险检测异常：检测到应用双开」**；本轮未见 `[FP] getImei` /
  `getSerialForPackage` 命中（客体该流程未调用这些接口），且改 IMSI/IMEI 触发了一次
  运营商「手机快捷登录授权确认」弹窗（最终通过）——属于副作用，`DEV_FP_ISOLATE` 可回退。
- 结论：客户端侧已隔离 `deviceId` + `android_id` 两项主要上报因子，服务端双开判定仍命中，
  说明存在**客户端不可见通道/历史关联**（爱加密云端 `ajmRiskCheck`、SensorsData `udid`、
  账号+IP+历史设备指纹绑定等）。若要继续需抓服务端请求/响应解密内容定位具体风险字段，
  或接受服务端风险冷却后复验通过。

## 第五十二层（2026-12-31 11:32 设备身份全部回真机，build 20261231c）

- 服务端 11:14:18 返回「您已经连续打卡失败超过5次，请调整一下，10分钟后再来」
  （请求序列号 `c35f9bc4b1b34a7a9047f16023fb1cba`）——属按账号/设备的连续失败限流，
  与设备信息真假无关，密集复测会把窗口不断后推。
- 用户要求设备信息全部返回真机值以消除"伪 IMEI/Android ID 配真机 Build/IP"的交叉校验破绽
  （外加伪 IMSI 触发运营商一键登录授权弹窗的副作用）。
- 以开关回退（保留代码，便于日后恢复）：
  - `DriskProbe.cpp`：`DRISK_DEVICE_ID_ISOLATE 0`（停用 `DeviceIdHook::tick`，`deviceId` 回 App 自身持久化值）
  - `SystemProviderStub.java`：`DEV_FP_ISOLATE = false`（`android_id` 透传真机）
  - `IDeviceIdentifiersPolicyProxy.java`：`DEV_FP_ISOLATE = false`（`getSerialForPackage` 改为 `method.invoke` 透传真机 serial，不再返回 `md5(hostPkg)`）
  - `ITelephonyManagerProxy.java`：`DEV_FP_ISOLATE = false`（IMEI/IMSI/MEID/deviceId 透传真值）
- 实机 `20261231c`：`SelfGuard rev=... real-device-id`，`[DEVID]` / `[FP]` 日志全消失；
  相机修复与 drisk 全链路反多开伪装（`SelfGuard` + `DriskProbe`）保持不变。

## 第五十三层（2026-12-31 13:52 "首轮双开、重试即过"规律定性）

- 实机 `blackbox_trace_8550_20261231_135013.txt`（`20261231c`，设备身份全真）：
  13:50:42 / 13:51:00 / 13:51:26 三次活体 `setup17 ret=0`、`quitCode=success isSafeENV=1`；
  `call ncirv orig=0 selfZero=1`、`direct ncirv ret=0`、8 个 drisk `()Z` 全 0、
  `[DEVID]`/`[FP]` 全无。首轮提交后服务端返回「检测到应用双开」，紧接着第二轮即打卡成功。
- 与 12-30 14:50→14:52、12-31 09:35→09:37 完全同构；而 10:07/10:09 用假 deviceId 时
  连续两轮都失败。
- 定性：这不是客户端现场检测，也不再是设备信息不一致——**服务端按账号+真机指纹保存了
  历史风险快照**（源自早前诊断轮次 `ncirv orig=1` 的上报）。每轮打卡提交都会携带最新
  `ncirv=0` 并刷新服务端风险快照；首轮读到旧快照判双开，同轮提交把快照覆盖为安全值，
  因此重试即过。换假 deviceId/android_id 反而使新 ID 无法覆盖挂在真机指纹上的旧快照，
  这也是回真机后"首轮失败、重试成功"能稳定复现的原因。
- 当前可用形态：遇到首轮双开直接点「重新验证」即可；等服务端历史风险自然过期后
  首次即可通过。客户端无需再做设备身份伪装。
