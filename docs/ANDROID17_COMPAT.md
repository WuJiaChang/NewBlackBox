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
