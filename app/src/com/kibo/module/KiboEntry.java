package com.kibo.module;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;

import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.XC_MethodHook;
import de.robv.android.xposed.callbacks.XC_LoadPackage;
import de.robv.android.xposed.XposedBridge;
import de.robv.android.xposed.XposedHelpers;

/**
 * LSPosed 入口（assets/xposed_init 指向本类）。
 * 命中三个服务器包名后 hook Activity.attachBaseContext/onCreate：
 *   - 游戏主进程：从模块 APK 解出 libkibo.so 到目标进程 code_cache/kibo 并 System.load，
 *     再调 NativeEntry.nativeStart 起游戏侧 native（IPC 服务 kibo.&lt;包名&gt;）；
 *   - 只读探测：pid、libil2cpp.so 基址（/proc/self/maps）、dlsym 命中清单（logcat tag=Kibo）。
 * 不注册任何游戏 hook、不改游戏逻辑。
 */
public final class KiboEntry implements IXposedHookLoadPackage {

    public static final String[] TARGET_PACKAGES = {
            "com.manjuu.promilia",
            "com.manjuu.promilia.bilibili",
            "com.jimi.azurpromilia",
    };

    private static final String TAG = "Kibo";
    private static final String MODULE_PKG = "com.kibo.module";
    public static final String ACTION_GAME_FG = "com.kibo.action.GAME_FG";
    public static final String ACTION_GAME_BG = "com.kibo.action.GAME_BG";
    private static boolean installed = false;
    /** 只有游戏主进程才加载 libkibo.so + 起游戏侧 IPC；:xxx 子进程跳过（socket 不能重名）。 */
    private static boolean sGameNativeEnabled = false;

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (lpparam == null || !isTarget(lpparam.packageName)) {
            return;
        }
        String line = "[Kibo] injected " + lpparam.packageName
                + " (process=" + lpparam.processName
                + ", first=" + lpparam.isFirstApplication + ")";
        Log.i(TAG, line);
        try {
            XposedBridge.log(line);
        } catch (Throwable ignored) {
        }

        sGameNativeEnabled = lpparam.processName == null
                || lpparam.processName.equals(lpparam.packageName)
                || lpparam.isFirstApplication;
        if (!sGameNativeEnabled) {
            Log.i(TAG, "[Kibo] skip native load in process=" + lpparam.processName);
        }

        synchronized (KiboEntry.class) {
            if (installed) {
                return;
            }
            installed = true;
        }

        final XC_MethodHook hook = new XC_MethodHook() {
            @Override
            protected void afterHookedMethod(MethodHookParam param) throws Throwable {
                if (!(param.thisObject instanceof Context)) {
                    return;
                }
                final Context ctx = (Context) param.thisObject;
                BootLog.init(ctx);
                BootLog.write("[hook] " + (param.method == null ? "?" : param.method.getName())
                        + " pkg=" + ctx.getPackageName() + " pid=" + android.os.Process.myPid());
                try {
                    if (sGameNativeEnabled) {
                        // 1) 从模块 APK 解出 libkibo.so -> System.load（JNI_OnLoad 会自动起游戏侧 native）
                        GameNative.ensureStarted(ctx);
                        // 2) UI 线程每帧驱动（Choreographer）——Unity 主线程 = Android UI 线程
                        UiFramePump.start();
                    }
                } catch (Throwable t) {
                    Probe.logError("game native start", t);
                }
                try {
                    Probe.runOnce(ctx, param.method == null ? "?" : param.method.getName());
                } catch (Throwable t) {
                    Probe.logError("probe callback", t);
                }
                // 不自动拉起悬浮窗服务：悬浮窗只由用户点「打开悬浮窗」或点击小球展开，
                // 打开游戏不再自动弹菜单（见 OverlayService.onStartCommand / GAME_FG 处理）。
            }
        };

        try {
            XposedHelpers.findAndHookMethod("android.app.Activity", lpparam.classLoader,
                    "attachBaseContext", Context.class, hook);
        } catch (Throwable t) {
            Probe.logError("hook attachBaseContext", t);
        }
        try {
            XposedHelpers.findAndHookMethod(Activity.class, "onCreate", Bundle.class, hook);
        } catch (Throwable t) {
            Probe.logError("hook onCreate", t);
        }
        // 游戏切到后台（最近任务/桌面/其它应用）时通知模块隐藏悬浮窗，避免盖住系统界面
        final Class<?> activityClass = Activity.class;
        try {
            XposedHelpers.findAndHookMethod(activityClass, "onPause", new XC_MethodHook() {
                @Override
                protected void afterHookedMethod(MethodHookParam param) throws Throwable {
                    if (param.thisObject instanceof Context) {
                        notifyGameForeground((Context) param.thisObject, false);
                    }
                }
            });
        } catch (Throwable t) {
            Probe.logError("hook onPause", t);
        }
        try {
            XposedHelpers.findAndHookMethod(activityClass, "onResume", new XC_MethodHook() {
                @Override
                protected void afterHookedMethod(MethodHookParam param) throws Throwable {
                    if (param.thisObject instanceof Context) {
                        notifyGameForeground((Context) param.thisObject, true);
                    }
                }
            });
        } catch (Throwable t) {
            Probe.logError("hook onResume", t);
        }
    }

    /** 游戏前台/后台切换：广播给模块 App，让悬浮窗跟着显示/隐藏。 */
    private static void notifyGameForeground(Context ctx, boolean foreground) {
        try {
            Intent i = new Intent(foreground ? ACTION_GAME_FG : ACTION_GAME_BG);
            i.setPackage(MODULE_PKG);
            ctx.sendBroadcast(i);
        } catch (Throwable t) {
            Log.w(TAG, "[Kibo] notify game foreground failed: " + t);
        }
    }

    public static boolean isTarget(String pkg) {
        if (pkg == null) {
            return false;
        }
        for (String p : TARGET_PACKAGES) {
            if (p.equals(pkg)) {
                return true;
            }
        }
        return false;
    }
}
