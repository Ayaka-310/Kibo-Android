package com.kibo.overlay;

import android.content.res.AssetManager;
import android.view.Surface;

/**
 * Java -> native(libkibo.so) 桥：EGL + ImGui(GLES3) 悬浮窗渲染、菜单数据、字体/探测诊断。
 * 所有渲染相关方法必须在同一个渲染线程调用；nativeTouch 可从 UI 线程调用（内部入队）。
 */
public final class NativeBridge {

    private static volatile boolean sLoaded = false;

    private NativeBridge() {
    }

    public static synchronized boolean ensureLoaded() {
        if (sLoaded) {
            return true;
        }
        try {
            System.loadLibrary("kibo");
            sLoaded = true;
        } catch (Throwable t) {
            android.util.Log.e("Kibo", "[native] load libkibo.so failed", t);
            return false;
        }
        return true;
    }

    public static boolean isLoaded() {
        return sLoaded;
    }

    /** 解析 assets/menu.json + 初始化字体；返回页数，<=0 表示失败（native 内部已回落占位）。 */
    public static native int nativeInit(AssetManager assets, String fontPath);

    public static native boolean nativeSetSurface(Surface surface, int width, int height);

    public static native void nativeResize(int width, int height);

    /** 渲染一帧；返回 1 表示菜单点了 ✕（宿主应折叠成小球）。 */
    public static native int nativeRender();

    /** action: 0=down 1=move 2=up；返回是否被菜单消费。 */
    public static native boolean nativeTouch(int action, float x, float y);

    /** 持久化用状态串（page/scale/pos/collapsed/tab）。 */
    public static native String nativeGetState();

    public static native void nativeSetState(String state);

    public static native void nativeReleaseSurface();

    public static native void nativeShutdown();

    /** 目标进程内只读探测报告（libil2cpp 基址 + dlsym 命中清单）。 */
    public static native String nativeProbe();

    /** 字体诊断：{"path":"...","found":N,"needed":N,"error":"..."} */
    public static native String nativeFontInfo();

    /** 游戏进程上报的"已接入控件 id"（逗号分隔），菜单据此显示 已接入/未接入。 */
    public static native void nativeSetAvailableCsv(String csv);

    /** 后端数值回传：例如读取坐标后更新菜单 X/Y/Z 滑块。 */
    public static native void nativeSetNumber(String id, double value);

    public static native boolean nativeSaveConfig(String path);
    public static native boolean nativeLoadConfig(String path);

    public static native void nativeReapplyAll();

    public static native String nativePollTextRequest();
    public static native void nativeApplyText(String id, String text);

    /** 后端动态下拉选项：csv = "value|label;…" */
    public static native void nativeSetComboOptions(String id, String csv);

    // ------------------------------------------------------------ 宿主窗口同步
    // 悬浮窗窗口不再是 MATCH_PARENT：窗口尺寸/位置 = 当前可见内容矩形。
    // 全屏像素尺寸（打开悬浮窗/转屏时传；native 用它在屏内夹菜单位置）。
    public static native void nativeSetScreenSize(int width, int height);

    /** 当前可见模式：0=隐藏 1=菜单 2=小球（决定 nativeGetVisibleRect 返回的 mode）。 */
    public static native void nativeSetVisibleMode(int mode);

    /** 小球矩形（屏幕像素坐标）；mode=2 时 nativeGetVisibleRect 原样返回。 */
    public static native void nativeSetBallRect(int x, int y, int width, int height);

    /**
     * 读当前可见内容矩形：out[0]=x out[1]=y out[2]=w out[3]=h out[4]=mode（0隐藏/1菜单/2小球）。
     * out 长度必须 >= 5；失败返回 false（native 未就绪，本帧忽略即可）。
     */
    public static native boolean nativeGetVisibleRect(int[] out);

    /**
     * 取走一条控件变更："id\ttype\tvalue[\ttext]"；没有返回 null。
     * 宿主拿到后转成 IPC {"cmd":"set","id":..,"value":..} 发给游戏进程。
     */
    public static native String nativePollChange();
}
