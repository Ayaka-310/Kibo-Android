package com.kibo.overlay;

import android.content.Context;
import android.graphics.PixelFormat;
import android.util.Log;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

/**
 * 悬浮窗自绘 Surface：EGL + ImGui(GLES3) 渲染线程，触摸转发给 native。
 */
final class KiboOverlayView extends SurfaceView implements SurfaceHolder.Callback, Runnable {

    interface Listener {
        /** 菜单点了 ✕：宿主应收起成小球。 */
        void onCloseRequested();

        /** 每渲染完一帧回调（渲染线程）：宿主借此同步 WindowManager 窗口矩形。 */
        void onFrameRendered();
    }

    private static final String TAG = "Kibo";

    private final Listener listener;
    private Thread thread;
    private volatile boolean running;
    private volatile int nextW;
    private volatile int nextH;
    private volatile boolean sizeChanged;
    private volatile boolean surfacePending;

    // 窗口当前在屏幕上的左上角：触摸坐标用 raw - 该锚点换算成 ImGui 的窗口内坐标。
    // 拖动标题栏时窗口会跟着手指移动，锚点必须在 ACTION_DOWN 时固定，
    // 否则窗口移动会抵消手指位移（拖不动/抖动）。
    private volatile int windowX;
    private volatile int windowY;
    private int touchAnchorX;
    private int touchAnchorY;

    KiboOverlayView(Context ctx, Listener listener) {
        super(ctx);
        this.listener = listener;
        getHolder().addCallback(this);
        getHolder().setFormat(PixelFormat.TRANSLUCENT);
        setZOrderOnTop(true);
        setFocusable(false);
        setClickable(true);
        setBackgroundColor(0x00000000);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        running = true;
        surfacePending = true;
        if (thread == null) {
            thread = new Thread(this, "kibo-render");
            thread.start();
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        nextW = width;
        nextH = height;
        sizeChanged = true;
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        running = false;
        Thread t = thread;
        thread = null;
        if (t != null) {
            try {
                t.join(1500);
            } catch (InterruptedException ignored) {
            }
        }
        // 线程退出时已 nativeReleaseSurface；若线程没起来这里兜底一次
        NativeBridge.nativeReleaseSurface();
    }

    /** 宿主在 addView / updateViewLayout 后同步窗口位置（触摸坐标锚点）。 */
    void setWindowOrigin(int x, int y) {
        windowX = x;
        windowY = y;
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int a;
        if (action == MotionEvent.ACTION_DOWN) {
            a = 0;
            // 一次手势内锚点固定，窗口拖动时坐标仍然连续
            touchAnchorX = windowX;
            touchAnchorY = windowY;
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            a = 2;
        } else if (action == MotionEvent.ACTION_MOVE) {
            a = 1;
        } else {
            return true;
        }
        // ImGui 坐标系 = 窗口内坐标（native 把菜单画在窗口 (0,0)）；
        // 用 raw 屏坐标减手势开始时的窗口原点，菜单拖动/缩放才不会被窗口移动抵消。
        NativeBridge.nativeTouch(a, event.getRawX() - touchAnchorX,
                event.getRawY() - touchAnchorY);
        return true;
    }

    @Override
    public void run() {
        SurfaceHolder holder = getHolder();
        Surface surface = holder.getSurface();
        int w = getWidth();
        int h = getHeight();
        if (!surface.isValid() || w <= 0 || h <= 0) {
            Log.e(TAG, "[overlay] invalid surface " + w + "x" + h);
            running = false;
            return;
        }
        if (!NativeBridge.nativeSetSurface(surface, w, h)) {
            Log.e(TAG, "[overlay] nativeSetSurface failed");
            running = false;
            return;
        }
        Log.i(TAG, "[overlay] render loop start " + w + "x" + h);
        long lastLog = 0;
        int frames = 0;
        try {
            while (running) {
                if (sizeChanged) {
                    sizeChanged = false;
                    NativeBridge.nativeResize(nextW, nextH);
                }
                int rc;
                try {
                    rc = NativeBridge.nativeRender();
                } catch (Throwable t) {
                    Log.e(TAG, "[overlay] nativeRender crashed", t);
                    break;
                }
                frames++;
                if (frames == 1) {
                    Log.i(TAG, "[overlay] first frame rendered");
                }
                if (rc == 1) {
                    running = false;
                    final Listener l = listener;
                    if (l != null) {
                        post(new Runnable() {
                            @Override
                            public void run() {
                                l.onCloseRequested();
                            }
                        });
                    }
                    break;
                }
                final Listener frameListener = listener;
                if (frameListener != null) {
                    frameListener.onFrameRendered();
                }
                long now = System.currentTimeMillis();
                if (now - lastLog > 10000) {
                    lastLog = now;
                }
                try {
                    Thread.sleep(16);
                } catch (InterruptedException ignored) {
                    break;
                }
            }
        } finally {
            NativeBridge.nativeReleaseSurface();
            Log.i(TAG, "[overlay] render loop stop, frames=" + frames);
        }
    }
}
