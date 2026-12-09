package com.kibo.module;

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.provider.Settings;

/** 承载悬浮窗菜单的 Service（模块 App 自己进程，无游戏也能起）。 */
public final class FloatingMenuService extends Service implements OverlayWindow.Listener {
    public static final String ACTION_START = "com.kibo.module.action.START";
    public static final String ACTION_STOP = "com.kibo.module.action.STOP";

    private OverlayWindow overlay;
    private IpcServer ipc;

    public static void start(Context ctx) {
        try {
            Intent i = new Intent(ctx, FloatingMenuService.class);
            i.setAction(ACTION_START);
            ctx.startService(i);
        } catch (Throwable t) {
            KiboLog.e("启动悬浮窗 Service 失败", t);
        }
    }

    public static void stop(Context ctx) {
        try {
            ctx.stopService(new Intent(ctx, FloatingMenuService.class));
        } catch (Throwable t) {
            KiboLog.w("停止悬浮窗 Service 失败: " + t);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        ensureOverlay();
        return START_STICKY;
    }

    private void ensureOverlay() {
        if (overlay != null) return;
        if (!Settings.canDrawOverlays(this)) {
            KiboLog.w("缺少悬浮窗权限（SYSTEM_ALERT_WINDOW），请在 App 里授权");
            return;
        }
        if (!NativeLoader.ensureLoaded(this)) {
            KiboLog.e("libkibo.so 加载失败，悬浮窗不可用");
            return;
        }
        String spec = MenuSpecLoader.load(this);
        float density = getResources().getDisplayMetrics().density;
        boolean inited = NativeBridge.nativeInit(getFilesDir().getAbsolutePath(), density, spec);
        KiboLog.i("nativeInit=" + inited + " version=" + NativeBridge.nativeVersion());

        overlay = new OverlayWindow(this, this);
        if (!overlay.show()) {
            overlay = null;
            return;
        }
        ipc = new IpcServer(this);
        ipc.start();
    }

    @Override
    public void onRequestClose() {
        KiboLog.i("菜单请求关闭悬浮窗");
        stopSelf();
    }

    @Override
    public void onDestroy() {
        if (ipc != null) {
            ipc.stop();
            ipc = null;
        }
        if (overlay != null) {
            overlay.hide();
            overlay = null;
        }
        if (NativeBridge.isLoaded()) {
            NativeBridge.nativeSaveState();
            NativeBridge.nativeSurfaceDestroyed();
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
