package com.kibo.module;

import android.os.Handler;
import android.os.Looper;
import android.view.Choreographer;

/**
 * UI 线程每帧驱动：Choreographer 回调（Unity 主线程 = Android UI 线程）里调 nativeTick。
 * 这是所有"需要每帧"的功能（战斗 Tick、世界 Tick）的驱动，不 patch 任何游戏代码。
 */
final class UiFramePump {

    private static final String TAG = "Kibo";
    private static boolean sStarted;
    private static long sFrames;

    private UiFramePump() {
    }

    static void start() {
        if (sStarted) return;
        sStarted = true;
        final Handler main = new Handler(Looper.getMainLooper());
        main.post(new Runnable() {
            @Override
            public void run() {
                try {
                    Choreographer.getInstance().postFrameCallback(new Choreographer.FrameCallback() {
                        @Override
                        public void doFrame(long frameTimeNanos) {
                            try {
                                NativeEntry.nativeTick();
                                sFrames++;
                                if (sFrames == 1) {
                                    BootLog.write("[ui-pump] first frame tick");
                                }
                            } catch (Throwable ignored) {
                            }
                            Choreographer.getInstance().postFrameCallback(this);
                        }
                    });
                } catch (Throwable t) {
                    BootLog.write("[ui-pump] start failed", t);
                }
            }
        });
    }
}
