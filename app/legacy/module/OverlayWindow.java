package com.kibo.module;

import android.content.Context;
import android.graphics.PixelFormat;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;

/**
 * 悬浮窗本体：WindowManager(TYPE_APPLICATION_OVERLAY) + SurfaceView，
 * 渲染线程驱动 native(EGL + ImGui)；触摸事件转给 ImGui IO。
 */
public final class OverlayWindow implements SurfaceHolder.Callback {
    private static final int TYPE_APPLICATION_OVERLAY = 2038;
    private static final int ACTION_SCROLL = 8;  // MotionEvent.ACTION_SCROLL，API 26

    public interface Listener {
        void onRequestClose();
    }

    private final Context ctx;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Listener listener;

    private WindowManager wm;
    private SurfaceView view;
    private volatile boolean running = false;
    private volatile boolean surfaceReady = false;
    private Thread renderThread;

    public OverlayWindow(Context ctx, Listener listener) {
        this.ctx = ctx;
        this.listener = listener;
    }

    public boolean show() {
        if (view != null) return true;
        wm = (WindowManager) ctx.getSystemService(Context.WINDOW_SERVICE);
        if (wm == null) {
            KiboLog.e("拿不到 WindowManager");
            return false;
        }
        SurfaceView sv = new SurfaceView(ctx);
        sv.setZOrderOnTop(true);
        sv.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        sv.getHolder().addCallback(this);
        sv.setOnTouchListener(new View.OnTouchListener() {
            @Override
            public boolean onTouch(View v, MotionEvent e) {
                forwardTouch(e);
                return true;
            }
        });

        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
        lp.type = TYPE_APPLICATION_OVERLAY;
        lp.format = PixelFormat.TRANSLUCENT;
        lp.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS;
        lp.width = WindowManager.LayoutParams.MATCH_PARENT;
        lp.height = WindowManager.LayoutParams.MATCH_PARENT;
        lp.gravity = Gravity.TOP | Gravity.START;
        lp.x = 0;
        lp.y = 0;
        lp.setTitle("Kibo Overlay");

        try {
            wm.addView(sv, lp);
        } catch (Throwable t) {
            KiboLog.e("addView 失败（悬浮窗权限？）", t);
            return false;
        }
        view = sv;
        running = true;
        startRenderThread();
        KiboLog.i("悬浮窗已添加");
        return true;
    }

    public void hide() {
        running = false;
        Thread t = renderThread;
        renderThread = null;
        if (t != null) {
            try {
                t.join(500);
            } catch (InterruptedException ignored) {
            }
        }
        SurfaceView v = view;
        view = null;
        if (v != null && wm != null) {
            try {
                wm.removeView(v);
            } catch (Throwable ignored) {
            }
        }
        KiboLog.i("悬浮窗已移除");
    }

    private void startRenderThread() {
        renderThread = new Thread(new Runnable() {
            @Override
            public void run() {
                renderLoop();
            }
        }, "kibo-render");
        renderThread.start();
    }

    private void renderLoop() {
        while (running) {
            if (!surfaceReady || !NativeBridge.isLoaded()) {
                sleep(20);
                continue;
            }
            int flags;
            try {
                flags = NativeBridge.nativeRender();
            } catch (Throwable t) {
                KiboLog.e("nativeRender 异常", t);
                sleep(250);
                continue;
            }
            if ((flags & 4) != 0) {
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        if (listener != null) listener.onRequestClose();
                    }
                });
                break;
            }
            if ((flags & 2) != 0) {
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        if (listener != null) listener.onRequestClose();
                    }
                });
                break;
            }
            if ((flags & 1) == 0) sleep(10);
        }
    }

    private static void sleep(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException ignored) {
        }
    }

    private void forwardTouch(MotionEvent e) {
        if (!NativeBridge.isLoaded()) return;
        int action = e.getActionMasked();
        float x = e.getX();
        float y = e.getY();
        try {
            switch (action) {
                case MotionEvent.ACTION_DOWN:
                    NativeBridge.nativeTouch(0, x, y);
                    break;
                case MotionEvent.ACTION_MOVE:
                    NativeBridge.nativeTouch(2, x, y);
                    break;
                case MotionEvent.ACTION_UP:
                    NativeBridge.nativeTouch(1, x, y);
                    break;
                case MotionEvent.ACTION_CANCEL:
                    NativeBridge.nativeTouch(3, x, y);
                    break;
                case ACTION_SCROLL:
                    NativeBridge.nativeTouch(8, 0, e.getAxisValue(MotionEvent.AXIS_VSCROLL));
                    break;
                default:
                    break;
            }
        } catch (Throwable t) {
            KiboLog.w("touch 转发失败: " + t);
        }
    }

    // ------------------------------------------------- SurfaceHolder.Callback
    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        if (!NativeBridge.isLoaded()) return;
        Surface s = holder.getSurface();
        boolean ok = NativeBridge.nativeSetSurface(s);
        surfaceReady = ok;
        KiboLog.i("surfaceCreated ok=" + ok);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (!NativeBridge.isLoaded()) return;
        NativeBridge.nativeSurfaceChanged(width, height);
        surfaceReady = true;
        KiboLog.i("surfaceChanged " + width + "x" + height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        if (NativeBridge.isLoaded()) NativeBridge.nativeSurfaceDestroyed();
        KiboLog.i("surfaceDestroyed");
    }
}
