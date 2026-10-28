package com.doubao.ime.noensuggest;

import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;

import java.util.concurrent.atomic.AtomicBoolean;

/** 注册在豆包输入法进程内，向模块控制页提供状态、日志和重启能力。 */
final class TargetControlBridge {
    private static final AtomicBoolean INSTALLED = new AtomicBoolean(false);
    private static final AtomicBoolean RETRYING = new AtomicBoolean(false);
    private static volatile Context sContext;

    private TargetControlBridge() {
    }

    static void installEventually() {
        install();
        if (INSTALLED.get() || !RETRYING.compareAndSet(false, true)) {
            return;
        }
        Handler handler = new Handler(Looper.getMainLooper());
        handler.postDelayed(new Runnable() {
            private int attempts;

            @Override
            public void run() {
                install();
                if (INSTALLED.get() || ++attempts >= 24) {
                    RETRYING.set(false);
                    return;
                }
                handler.postDelayed(this, 250L);
            }
        }, 250L);
    }

    static void install() {
        if (INSTALLED.get()) {
            return;
        }
        Context context = NativeBridge.currentApplication();
        if (context == null || !ModuleMain.TARGET_PACKAGE.equals(context.getPackageName())) {
            return;
        }
        if (!INSTALLED.compareAndSet(false, true)) {
            return;
        }
        sContext = context.getApplicationContext();
        IntentFilter filter = new IntentFilter();
        filter.addAction(ModuleStatusProtocol.ACTION_QUERY);
        filter.addAction(ModuleStatusProtocol.ACTION_RESTART);
        filter.addAction(ModuleStatusProtocol.ACTION_GET_LOGS);
        filter.addAction(ModuleStatusProtocol.ACTION_CLEAR_LOGS);
        filter.addAction(ModuleStatusProtocol.ACTION_SET_LOGGING);
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                sContext.registerReceiver(RECEIVER, filter, Context.RECEIVER_EXPORTED);
            } else {
                //noinspection UnspecifiedRegisterReceiverFlag
                sContext.registerReceiver(RECEIVER, filter);
            }
            FileLogger.iRaw("TargetControlBridge registered");
            reportStatus();
        } catch (Throwable t) {
            INSTALLED.set(false);
            FileLogger.iRaw("TargetControlBridge register failed: " + t);
        }
    }

    static void reportStatus() {
        Context context = sContext;
        if (context == null) {
            return;
        }
        Intent report = ModuleStatusProtocol.response(ModuleStatusProtocol.ACTION_REPORT)
                .putExtra(ModuleStatusProtocol.EXTRA_JAVA_READY, ProbeHooks.isInstalled())
                .putExtra(ModuleStatusProtocol.EXTRA_NATIVE_READY, NativeBridge.isReadyQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_PID, Process.myPid())
                .putExtra(ModuleStatusProtocol.EXTRA_REPORTED_AT, System.currentTimeMillis())
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_PATH, FileLogger.currentPath())
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_ENABLED, FileLogger.isEnabled())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_BUILD, loadedModuleVersion())
                .putExtra(ModuleStatusProtocol.EXTRA_RUNTIME_DETAIL, buildRuntimeDetail(context))
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_OK, NativeBridge.getHookOkCountQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_TOTAL, NativeBridge.getHookTotalCountQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_FAIL, NativeBridge.getHookFailCountQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_FAIL_NAMES,
                        NativeBridge.getHookFailNamesQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_BEHAVIOR_OFFSET,
                        NativeBridge.getBehaviorOffsetQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_SKIP_NAMES,
                        NativeBridge.getHookSkipNamesQuiet())
                .putExtra(ModuleStatusProtocol.EXTRA_HOOK_STATUS_MAP,
                        NativeBridge.getHookStatusMapQuiet());
        context.sendBroadcast(report);
    }

    /** 注入进程内已加载的模块类版本（与磁盘安装版本可能不一致）。 */
    private static String loadedModuleVersion() {
        return BuildConfig.VERSION_NAME + "（" + BuildConfig.VERSION_CODE + "）";
    }

    private static String installedModuleVersion(Context context) {
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(
                    ModuleStatusProtocol.MODULE_PACKAGE, 0);
            long code = Build.VERSION.SDK_INT >= Build.VERSION_CODES.P
                    ? info.getLongVersionCode() : info.versionCode;
            String name = info.versionName == null ? "?" : info.versionName;
            return name + "（" + code + "）";
        } catch (PackageManager.NameNotFoundException e) {
            return "未知";
        }
    }

    /** 仅在磁盘版本与进程内已加载版本不一致时返回提示。 */
    private static String buildRuntimeDetail(Context context) {
        String installed = installedModuleVersion(context);
        String loaded = loadedModuleVersion();
        if (installed.equals(loaded)) {
            return "";
        }
        return "⚠ 磁盘已装 " + installed + "，与进程内不一致，请重启豆包输入法";
    }

    private static void sendLogs(long offset, int requestId, boolean cleared) {
        Context context = sContext;
        if (context == null) {
            return;
        }
        FileLogger.LogChunk chunk = FileLogger.readChunk(offset, 16 * 1024);
        Intent result = ModuleStatusProtocol.response(ModuleStatusProtocol.ACTION_LOGS_RESULT)
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_TEXT, chunk.text)
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_PATH, FileLogger.currentPath())
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_CLEARED, cleared)
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_ENABLED, FileLogger.isEnabled())
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_NEXT_OFFSET, chunk.nextOffset)
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_HAS_MORE, chunk.hasMore)
                .putExtra(ModuleStatusProtocol.EXTRA_LOG_REQUEST_ID, requestId)
                .putExtra(ModuleStatusProtocol.EXTRA_REPORTED_AT, System.currentTimeMillis());
        context.sendBroadcast(result);
    }

    private static final BroadcastReceiver RECEIVER = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (!ModuleStatusProtocol.isTrusted(intent)) {
                return;
            }
            String action = intent.getAction();
            if (ModuleStatusProtocol.ACTION_QUERY.equals(action)) {
                reportStatus();
                return;
            }
            if (ModuleStatusProtocol.ACTION_GET_LOGS.equals(action)) {
                long offset = intent.getLongExtra(ModuleStatusProtocol.EXTRA_LOG_OFFSET, 0L);
                int requestId = intent.getIntExtra(
                        ModuleStatusProtocol.EXTRA_LOG_REQUEST_ID, 0);
                new Thread(() -> sendLogs(offset, requestId, false),
                        "noensuggest-log-read").start();
                return;
            }
            if (ModuleStatusProtocol.ACTION_CLEAR_LOGS.equals(action)) {
                int requestId = intent.getIntExtra(
                        ModuleStatusProtocol.EXTRA_LOG_REQUEST_ID, 0);
                new Thread(() -> {
                    FileLogger.clear();
                    sendLogs(0L, requestId, true);
                }, "noensuggest-log-clear").start();
                return;
            }
            if (ModuleStatusProtocol.ACTION_SET_LOGGING.equals(action)) {
                boolean enabled = intent.getBooleanExtra(
                        ModuleStatusProtocol.EXTRA_LOG_ENABLED, false);
                NativeBridge.setLoggingEnabledQuiet(enabled);
                // 进程启动时首次安装往往早于日志开关。日志打开后若还没挂上任何 hook，再试一次。
                if (enabled && !NativeBridge.isReadyQuiet()
                        && NativeBridge.getHookTotalCountQuiet() == 0) {
                    ProbeHooks.tryInstallNative(null);
                }
                FileLogger.iRaw(enabled ? "logging enabled by module UI" : "logging disabled");
                reportStatus();
                return;
            }
            if (ModuleStatusProtocol.ACTION_RESTART.equals(action)) {
                FileLogger.iRaw("restart requested by module UI");
                reportStatus();
                scheduleProcessWake(context);
                new Handler(Looper.getMainLooper()).postDelayed(
                        () -> Process.killProcess(Process.myPid()), 180L);
            }
        }
    };

    private static void scheduleProcessWake(Context context) {
        try {
            Intent service = new Intent().setComponent(new ComponentName(
                    ModuleMain.TARGET_PACKAGE,
                    ModuleMain.TARGET_PACKAGE + ".ImeService"));
            PendingIntent pending = PendingIntent.getService(
                    context,
                    27015,
                    service,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            AlarmManager alarm = (AlarmManager) context.getSystemService(Context.ALARM_SERVICE);
            if (alarm != null) {
                alarm.set(
                        AlarmManager.ELAPSED_REALTIME_WAKEUP,
                        SystemClock.elapsedRealtime() + 900L,
                        pending);
            }
        } catch (Throwable t) {
            FileLogger.iRaw("schedule process wake failed: " + t);
        }
    }
}
