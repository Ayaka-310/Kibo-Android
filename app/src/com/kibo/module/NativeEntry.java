package com.kibo.module;

/**
 * 游戏进程 native 入口（Java -> libkibo.so 的 Java_com_kibo_module_NativeEntry_*）。
 * 由 KiboEntry 在命中三个服务器包、且 libkibo.so 已加载后调用（见 GameNative）。
 */
public final class NativeEntry {

    private NativeEntry() {
    }

    /**
     * 幂等：缓存 JavaVM、起抽象 Unix socket 服务 kibo.&lt;packageName&gt;、
     * 等 libil2cpp.so 映射后打 "[Kibo] game native ready base=0x..."。
     * libkibo.so 的 JNI_OnLoad 已经自动启动时这里直接返回 true。
     */
    public static native boolean nativeStart(String packageName);

    /** native 侧是否已初始化（日志/诊断用）。 */
    public static native boolean nativeStarted();

    /**
     * 给游戏进程的 native 指定 RVA 表路径（Java 从模块 APK 的 assets/rva/&lt;包名&gt;.rvdb 解出来）。
     * 成功后 native 注册所有功能控件，并起 150ms 驱动线程。
     */
    public static native boolean nativeSetRvaPath(String path);

    /** 已注册且当前可用的控件 id（JSON 数组字符串），悬浮窗显示"已接入"用。 */
    public static native String nativeAvailableJson();

    /** UI 线程每帧驱动（Choreographer 调用）：跑战斗/移动/世界的 Tick。返回累计帧号。 */
    public static native long nativeTick();
}
