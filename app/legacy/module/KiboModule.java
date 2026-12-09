package com.kibo.module;

import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.XC_LoadPackage;
import de.robv.android.xposed.XposedBridge;

/**
 * LSPosed 入口（assets/xposed_init 指向本类）。
 * M1 只证明注入成功：命中三个包名后打 logcat(tag Kibo) / Xposed 日志，
 * 尝试解压并加载 libkibo.so 做一次自检；不注册任何 hook、不加载任何功能。
 */
public class KiboModule implements IXposedHookLoadPackage {

    public static final String[] TARGET_PACKAGES = {
            "com.manjuu.promilia",
            "com.manjuu.promilia.bilibili",
            "com.jimi.azurpromilia",
    };

    private static volatile String sLastInjectedPackage = null;
    private static volatile boolean sLastLoadOk = false;

    public static boolean isTarget(String packageName) {
        if (packageName == null) return false;
        for (String p : TARGET_PACKAGES) {
            if (p.equals(packageName)) return true;
        }
        return false;
    }

    public static String lastInjectedPackage() {
        return sLastInjectedPackage;
    }

    public static boolean lastLoadOk() {
        return sLastLoadOk;
    }

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (lpparam == null || !isTarget(lpparam.packageName)) return;

        sLastInjectedPackage = lpparam.packageName;
        log("注入命中 " + lpparam.packageName + "（process=" + lpparam.processName + "）");
        log("M1 骨架：不注册 hook、不加载功能");

        // 只验证 native 侧可加载（M1 不需要在游戏里画菜单）
        try {
            Class<?> ctxClass = Class.forName("android.app.ActivityThread");
            java.lang.reflect.Method m = ctxClass.getMethod("currentApplication");
            android.app.Application app = (android.app.Application) m.invoke(null);
            if (app != null) {
                sLastLoadOk = NativeLoader.ensureLoaded(app);
                log("libkibo.so 加载" + (sLastLoadOk ? "成功" : "失败"));
                if (sLastLoadOk) {
                    log("native 自检: " + NativeBridge.nativeSelfTest());
                }
            } else {
                log("拿不到 Application，跳过 so 加载（注入本身已生效）");
            }
        } catch (Throwable t) {
            sLastLoadOk = false;
            log("native 加载异常: " + t);
        }
        log("M1 注入验证完成: " + lpparam.packageName);
    }

    private static void log(String msg) {
        KiboLog.i(msg);
        try {
            XposedBridge.log("[Kibo] " + msg);
        } catch (Throwable ignored) {
        }
    }
}
