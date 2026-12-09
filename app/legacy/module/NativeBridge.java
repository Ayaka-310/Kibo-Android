package com.kibo.module;

/** libkibo.so 的 JNI 入口（native/src/native_bridge.cpp 对应实现）。 */
public final class NativeBridge {
    private static volatile boolean sLoaded = false;

    private NativeBridge() {}

    public static synchronized boolean load() {
        if (sLoaded) return true;
        try {
            System.loadLibrary("kibo");
            sLoaded = true;
            return true;
        } catch (Throwable t) {
            KiboLog.w("System.loadLibrary(kibo) 失败: " + t);
            return false;
        }
    }

    public static boolean isLoaded() {
        return sLoaded;
    }

    public static native boolean nativeInit(String filesDir, float density, String specJson);

    public static native boolean nativeSetSpec(String specJson);

    public static native boolean nativeSetSurface(android.view.Surface surface);

    public static native void nativeSurfaceChanged(int width, int height);

    public static native void nativeSurfaceDestroyed();

    /** 返回位掩码：1=已渲染 2=请求隐藏 4=请求关闭 */
    public static native int nativeRender();

    public static native boolean nativeTouch(int action, float x, float y);

    public static native String nativeCommand(String jsonLine);

    public static native String nativeStatus();

    public static native String nativeSelfTest();

    public static native String nativeVersion();

    public static native boolean nativeSaveState();
}
