package com.kibo.module;

import android.util.Log;

/** 统一日志：logcat tag = Kibo；在 LSPosed 进程里额外写 Xposed 日志。 */
public final class KiboLog {
    public static final String TAG = "Kibo";

    private KiboLog() {}

    public static void i(String msg) {
        Log.i(TAG, msg);
        xposed("I", msg, null);
    }

    public static void w(String msg) {
        Log.w(TAG, msg);
        xposed("W", msg, null);
    }

    public static void e(String msg) {
        Log.e(TAG, msg);
        xposed("E", msg, null);
    }

    public static void e(String msg, Throwable t) {
        Log.e(TAG, msg, t);
        xposed("E", msg, t);
    }

    private static void xposed(String level, String msg, Throwable t) {
        try {
            Class<?> bridge = Class.forName("de.robv.android.xposed.XposedBridge");
            if (t != null) {
                bridge.getMethod("log", Throwable.class).invoke(null, t);
            }
            bridge.getMethod("log", String.class).invoke(null, "[" + level + "] " + msg);
        } catch (Throwable ignored) {
            // 非 Xposed 进程（模块 App 本体）没有该 API，忽略
        }
    }
}
