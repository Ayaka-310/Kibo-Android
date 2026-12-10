package com.kibo.overlay;

import android.app.AlertDialog;
import android.app.Notification;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.view.Gravity;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * 悬浮窗 Service（前台服务，模块 App 自己进程）：
 *   - 菜单视图：KiboOverlayView(EGL/ImGui)
 *   - 悬浮小球：KiboOverlayView 点 ✕ 后折叠成小球，点小球重新展开
 * 状态机：STOPPED / MENU / BALL / HIDDEN（服务在跑但不显示）。
 * Activity 通过静态 getState() + 监听器拿真实状态，保证「打开/关闭」始终有效。
 */
public class OverlayService extends Service {

    public static final String ACTION_SHOW = "com.kibo.overlay.action.SHOW";
    public static final String ACTION_BALL = "com.kibo.overlay.action.BALL";
    public static final String ACTION_HIDE = "com.kibo.overlay.action.HIDE";

    public static final int STATE_STOPPED = 0;
    public static final int STATE_MENU = 1;
    public static final int STATE_BALL = 2;
    public static final int STATE_HIDDEN = 3;

    public interface StateListener {
        void onOverlayStateChanged(int state);
    }

    private static final String TAG = "Kibo";
    private static final int NOTIFICATION_ID = 0x4b1b;
    private static final String PREF = "kibo_overlay";
    private static final String KEY_STATE = "ui_state";
    private static final String CHANNEL_ID = "kibo_overlay";

    private static volatile int sState = STATE_STOPPED;
    private static final CopyOnWriteArrayList<StateListener> sListeners =
            new CopyOnWriteArrayList<StateListener>();

    public static int getState() {
        return sState;
    }

    public static boolean isRunning() {
        return sState != STATE_STOPPED;
    }

    public static void addStateListener(StateListener l) {
        if (l != null && !sListeners.contains(l)) sListeners.add(l);
    }

    public static void removeStateListener(StateListener l) {
        sListeners.remove(l);
    }

    private static void setState(int state) {
        sState = state;
        for (StateListener l : sListeners) {
            try {
                l.onOverlayStateChanged(state);
            } catch (Throwable t) {
                Log.w(TAG, "[overlay] listener error: " + t);
            }
        }
    }

    private final Handler main = new Handler(Looper.getMainLooper());

    // 游戏前台/后台：LSPosed 侧广播过来，后台时把悬浮窗收起来，避免盖住最近任务/桌面。
    private BroadcastReceiver gameStateReceiver;
    private boolean gameForeground = true;

    // 菜单控件变更 -> 游戏进程命令（200ms 轮询 native 队列；菜单渲染线程只入队）
    private final Runnable changesPoller = new Runnable() {
        @Override
        public void run() {
            if (ipcClient == null) {
                return;
            }
            try {
                String line;
                int guard = 0;
                while ((line = NativeBridge.nativePollChange()) != null && guard++ < 32) {
                    final String[] parts = line.split("\t", 4);
                    if (parts.length < 3) continue;
                    final String id = parts[0];
                    final int type;
                    final double value;
                    try {
                        type = (int) Double.parseDouble(parts[1]);
                        value = Double.parseDouble(parts[2]);
                    } catch (Throwable bad) {
                        continue;
                    }
                    if ("ui.config.save".equals(id) || "ui.config.load".equals(id)) {
                        // 配置在悬浮窗进程本地读写，不下发游戏
                        final String path = configPath();
                        if ("ui.config.save".equals(id)) {
                            NativeBridge.nativeSaveConfig(path);
                            toast("配置已保存");
                        } else {
                            NativeBridge.nativeLoadConfig(path);
                            toast("配置已读取");
                        }
                        continue;
                    }
                    if (type == 3) {
                        ipcClient.sendCommand("{\"cmd\":\"action\",\"id\":\"" + id + "\"}");
                    } else if (type == 2 && parts.length >= 4) {
                        ipcClient.sendSetText(id, parts[3]);
                    } else {
                        ipcClient.sendSet(id, value);
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "[overlay] poll menu change: " + t);
            }
            // 文本输入请求：菜单点中文本框 → 弹一个可输入的悬浮窗（系统输入法可用）
            try {
                final String req = NativeBridge.nativePollTextRequest();
                if (req != null) {
                    final int nl = req.indexOf('\n');
                    final String id = nl >= 0 ? req.substring(0, nl) : req;
                    final String cur = nl >= 0 ? req.substring(nl + 1) : "";
                    if (!id.isEmpty()) showTextInputWindow(id, cur);
                }
            } catch (Throwable t) {
                Log.w(TAG, "[overlay] poll text request: " + t);
            }
            main.postDelayed(this, 200);
        }
    };
    private WindowManager windowManager;
    private KiboOverlayView menuView;
    private WindowManager.LayoutParams menuLp;
    private BallView ballView;
    private WindowManager.LayoutParams ballLp;
    private boolean foregroundStarted;

    // 窗口 = 当前可见内容：渲染线程每帧读 native 矩形，主线程按需 updateViewLayout。
    private final int[] rectBuf = new int[5];
    private volatile boolean rectSyncPending;
    private int lastRectX = Integer.MIN_VALUE;
    private int lastRectY = Integer.MIN_VALUE;
    private int lastRectW = Integer.MIN_VALUE;
    private int lastRectH = Integer.MIN_VALUE;
    // 游戏切后台前用户看到的模式：回到前台时恢复它（而不是无条件弹菜单）
    private int stateBeforeGameBackground = STATE_STOPPED;
    private TextView ipcStatusView;
    private WindowManager.LayoutParams ipcStatusLp;
    private KiboSocketClient ipcClient;

    public static void showMenu(Context ctx) {
        Intent i = new Intent(ctx, OverlayService.class);
        i.setAction(ACTION_SHOW);
        try {
            ctx.startService(i);
        } catch (Throwable t) {
            Log.e(TAG, "[overlay] startService failed: " + t);
        }
    }

    public static void collapseToBall(Context ctx) {
        Intent i = new Intent(ctx, OverlayService.class);
        i.setAction(ACTION_BALL);
        try {
            ctx.startService(i);
        } catch (Throwable t) {
            Log.e(TAG, "[overlay] startService failed: " + t);
        }
    }

    public static void shutdown(Context ctx) {
        Intent i = new Intent(ctx, OverlayService.class);
        i.setAction(ACTION_HIDE);
        try {
            ctx.startService(i);
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] stopService failed: " + t);
        }
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void registerGameStateReceiver() {
        if (gameStateReceiver != null) return;
        gameStateReceiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                final String action = intent == null ? null : intent.getAction();
                if (action == null) return;
                if ("com.kibo.action.GAME_BG".equals(action)) {
                    gameForeground = false;
                    Log.i(TAG, "[overlay] game -> background, hide overlay");
                    main.post(new Runnable() {
                        @Override
                        public void run() {
                            // 记住切后台前的模式，回前台时只恢复用户自己打开过的视图
                            // （只记菜单/小球；已经隐藏的保持隐藏，重复广播不会覆盖）
                            final int before = getState();
                            if (before == STATE_MENU || before == STATE_BALL) {
                                stateBeforeGameBackground = before;
                            }
                            hideAllViews();
                        }
                    });
                } else if ("com.kibo.action.GAME_FG".equals(action)) {
                    gameForeground = true;
                    main.post(new Runnable() {
                        @Override
                        public void run() {
                            if (!hasOverlayPermission()) return;
                            if (getState() == STATE_STOPPED) return;
                            // 不主动弹菜单：只恢复切后台前的菜单/小球；隐藏状态保持隐藏
                            final int restore = stateBeforeGameBackground;
                            stateBeforeGameBackground = STATE_STOPPED;
                            if (restore == STATE_MENU) {
                                Log.i(TAG, "[overlay] game -> foreground, restore menu");
                                showMenu();
                            } else if (restore == STATE_BALL) {
                                Log.i(TAG, "[overlay] game -> foreground, restore ball");
                                showBall();
                            } else {
                                Log.i(TAG, "[overlay] game -> foreground, keep overlay hidden");
                            }
                        }
                    });
                }
            }
        };
        IntentFilter f = new IntentFilter();
        f.addAction("com.kibo.action.GAME_BG");
        f.addAction("com.kibo.action.GAME_FG");
        registerReceiver(gameStateReceiver, f);
    }

    public int onStartCommand(Intent intent, int flags, int startId) {
        registerGameStateReceiver();
        startForegroundSafe();
        final String action = intent == null ? null : intent.getAction();
        if (ACTION_HIDE.equals(action)) {
            hideAllViews();
            persistState();
            stopSelf();
            return START_NOT_STICKY;
        }
        if (action == null) {
            // 系统重建 Service（START_STICKY）时 intent 为空：不能因此自动弹悬浮窗，
            // 只有用户点「打开悬浮窗」或点击小球才展开。
            Log.i(TAG, "[overlay] service restarted without intent, stay hidden");
            hideAllViews();
            persistState();
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!hasOverlayPermission()) {
            Log.w(TAG, "[overlay] no SYSTEM_ALERT_WINDOW");
            toast("缺少悬浮窗权限，请先在 Kibo App 里授权");
            stopSelf();
            return START_NOT_STICKY;
        }
        startIpcClient();
        if (ACTION_BALL.equals(action)) {
            showBall();
        } else {
            showMenu();
        }
        return START_STICKY;  // Activity 退出后小球/服务继续活着
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        // 转屏/分屏后屏幕尺寸变了：重新给 native 传全屏尺寸，菜单矩形会在下一帧重算
        applyScreenSizeToNative();
        clampBallPosition();
        pushBallRectToNative();
        scheduleMenuRectSync();
    }

    @Override
    public void onDestroy() {
        if (gameStateReceiver != null) {
            try {
                unregisterReceiver(gameStateReceiver);
            } catch (Throwable ignored) {
            }
            gameStateReceiver = null;
        }
        stopIpcClient();
        hideAllViews();
        persistState();
        setState(STATE_STOPPED);
        if (foregroundStarted) {
            try {
                stopForeground(true);
            } catch (Throwable ignored) {
            }
            foregroundStarted = false;
        }
        super.onDestroy();
    }

    // ------------------------------------------------------------ 前台服务
    private void ensureChannel() {
        if (Build.VERSION.SDK_INT < 26) return;
        try {
            Object nm = getSystemService(NOTIFICATION_SERVICE);
            Class<?> channelCls = Class.forName("android.app.NotificationChannel");
            Object channel = channelCls
                    .getConstructor(String.class, CharSequence.class, int.class)
                    .newInstance(CHANNEL_ID, "Kibo 悬浮窗", 2 /* IMPORTANCE_LOW */);
            nm.getClass().getMethod("createNotificationChannel", channelCls).invoke(nm, channel);
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] createNotificationChannel failed: " + t);
        }
    }

    private void startForegroundSafe() {
        if (foregroundStarted) return;
        try {
            ensureChannel();
            Notification.Builder b = new Notification.Builder(this)
                    .setContentTitle("Kibo 悬浮窗")
                    .setContentText("悬浮窗运行中")
                    .setSmallIcon(android.R.drawable.ic_menu_view)
                    .setOngoing(true);
            if (Build.VERSION.SDK_INT >= 26) {
                b.getClass().getMethod("setChannelId", String.class).invoke(b, CHANNEL_ID);
            }
            startForeground(NOTIFICATION_ID, b.build());
            foregroundStarted = true;
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] startForeground failed（不影响悬浮窗）: " + t);
        }
    }

    // ------------------------------------------------------------ 悬浮窗（菜单）视图
    private void showMenu() {
        if (menuView != null) {
            setState(STATE_MENU);
            showIpcStatus();
            applyAvailableToMenu(KiboSocketClient.availableCsv());
            scheduleMenuRectSync();
            return;
        }
        removeBall();
        windowManager = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
        if (windowManager == null) {
            stopSelf();
            return;
        }
        if (!ensureNative()) {
            stopSelf();
            return;
        }
        try {
            // 1) 全屏尺寸 + 持久化位姿先给 native（它据此算出菜单矩形）
            applyScreenSizeToNative();
            String saved = prefs().getString(KEY_STATE, null);
            if (saved != null && saved.length() > 0) {
                NativeBridge.nativeSetState(saved);
            } else {
                float density = getResources().getDisplayMetrics().density;
                float initial = Math.max(1.0f, Math.min(1.6f, density / 2.0f));
                NativeBridge.nativeSetState(String.format(java.util.Locale.US, "v1|scale=%.3f", initial));
            }
            // 2) 窗口 = 菜单矩形（不是 MATCH_PARENT）：窗口外的触摸直接落到游戏上
            NativeBridge.nativeSetVisibleMode(1);
            readNativeRect(rectBuf);
            int mx = rectBuf[0];
            int my = rectBuf[1];
            int mw = rectBuf[2];
            int mh = rectBuf[3];
            if (mw <= 0 || mh <= 0) {
                int[] screen = screenSize();
                mw = screen[0];
                mh = screen[1];
                mx = 0;
                my = 0;
                Log.w(TAG, "[overlay] native rect unavailable, fallback fullscreen " + mw + "x" + mh);
            }
            menuView = new KiboOverlayView(this, new KiboOverlayView.Listener() {
                @Override
                public void onCloseRequested() {
                    // ✕ = 关闭悬浮窗，收成悬浮小球（服务继续）
                    Log.i(TAG, "[overlay] overlay ✕ -> collapse to ball");
                    persistState();
                    showBall();
                }

                @Override
                public void onFrameRendered() {
                    // 渲染线程每帧回调：菜单拖动/缩放后主线程同步窗口矩形
                    scheduleMenuRectSync();
                }
            });
            menuLp = baseParams();
            menuLp.x = mx;
            menuLp.y = my;
            menuLp.width = mw;
            menuLp.height = mh;
            menuView.setWindowOrigin(mx, my);
            lastRectX = mx;
            lastRectY = my;
            lastRectW = mw;
            lastRectH = mh;
            windowManager.addView(menuView, menuLp);
            setState(STATE_MENU);
            showIpcStatus();
            applyAvailableToMenu(KiboSocketClient.availableCsv());
            main.removeCallbacks(changesPoller);
            main.postDelayed(changesPoller, 200);
            Log.i(TAG, "[overlay] overlay shown window=" + mw + "x" + mh + " @" + mx + "," + my);
        } catch (Throwable t) {
            Log.e(TAG, "[overlay] show overlay failed", t);
            throwable(t);
            hideAllViews();
            stopSelf();
        }
    }

    private boolean ensureNative() {
        if (!NativeBridge.ensureLoaded()) {
            toast("libkibo.so 加载失败（ABI/安装问题）");
            return false;
        }
        String font = ensureHdFont();
        try {
            int pages = NativeBridge.nativeInit(getAssets(), font);
            Log.i(TAG, "[overlay] menu model pages=" + pages + " font=" + font);
            return pages > 0;
        } catch (Throwable t) {
            Log.e(TAG, "[overlay] nativeInit failed", t);
            return false;
        }
    }

    // ------------------------------------------------------------ 悬浮小球
    private void showBall() {
        if (ballView != null) {
            setState(STATE_BALL);
            pushBallRectToNative();
            return;
        }
        hideIpcStatus();
        removeMenu();
        if (NativeBridge.isLoaded()) {
            NativeBridge.nativeSetVisibleMode(2);
        }
        windowManager = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
        if (windowManager == null) {
            stopSelf();
            return;
        }
        final int sizePx = dp(44);
        ballView = new BallView(this, new BallView.Listener() {
            @Override
            public void onTap() {
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        showMenu();
                    }
                });
            }

            @Override
            public void onLongPress() {
                main.post(new Runnable() {
                    @Override
                    public void run() {
                        showBallMenu();
                    }
                });
            }

            @Override
            public void onDragBy(float dx, float dy) {
                if (ballLp == null || windowManager == null || ballView == null) return;
                ballLp.x += (int) dx;
                ballLp.y += (int) dy;
                try {
                    windowManager.updateViewLayout(ballView, ballLp);
                } catch (Throwable ignored) {
                }
                pushBallRectToNative();
            }

            @Override
            public void onDragEnd() {
                snapBallToEdge();
            }
        });
        ballLp = baseParams();
        ballLp.width = sizePx;
        ballLp.height = sizePx;
        ballLp.x = 0;
        ballLp.y = dp(160);
        try {
            windowManager.addView(ballView, ballLp);
            setState(STATE_BALL);
            pushBallRectToNative();
            Log.i(TAG, "[overlay] ball shown " + sizePx + "px @" + ballLp.x + "," + ballLp.y);
        } catch (Throwable t) {
            Log.e(TAG, "[overlay] show ball failed", t);
            ballView = null;
            stopSelf();
        }
    }

    private void showBallMenu() {
        if (ballView == null) return;
        try {
            AlertDialog dlg = new AlertDialog.Builder(this)
                    .setTitle("Kibo 悬浮窗")
                    .setItems(new String[]{"隐藏小球（保留服务）", "退出 Kibo"}, new DialogInterface.OnClickListener() {
                        @Override
                        public void onClick(DialogInterface dialog, int which) {
                            if (which == 0) {
                                hideAllViews();
                                setState(STATE_HIDDEN);
                                Log.i(TAG, "[overlay] ball hidden, service alive");
                            } else {
                                hideAllViews();
                                persistState();
                                stopSelf();
                            }
                        }
                    })
                    .create();
            dlg.getWindow().setType(overlayType());
            dlg.show();
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] dialog failed: " + t);
        }
    }

    private void snapBallToEdge() {
        if (ballView == null || ballLp == null || windowManager == null) return;
        try {
            int screenW = getResources().getDisplayMetrics().widthPixels;
            int screenH = getResources().getDisplayMetrics().heightPixels;
            int size = ballLp.width;
            ballLp.x = (ballLp.x + size / 2 < screenW / 2) ? 0 : Math.max(0, screenW - size);
            ballLp.y = Math.max(0, Math.min(ballLp.y, screenH - size));
            windowManager.updateViewLayout(ballView, ballLp);
            pushBallRectToNative();
        } catch (Throwable ignored) {
        }
    }

    private void clampBallPosition() {
        if (ballView != null && ballLp != null) snapBallToEdge();
    }

    // ------------------------------------------------------------ 窗口矩形同步
    /** 给 native 传全屏像素尺寸（菜单用它决定大小 / 把菜单夹在屏内）。 */
    private void applyScreenSizeToNative() {
        if (!NativeBridge.isLoaded()) return;
        try {
            int[] s = screenSize();
            NativeBridge.nativeSetScreenSize(s[0], s[1]);
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] set screen size failed: " + t);
        }
    }

    /** 物理屏幕像素（LAYOUT_IN_SCREEN 窗口用全屏坐标，含系统栏）。 */
    private int[] screenSize() {
        int w = 0, h = 0;
        try {
            if (windowManager != null) {
                android.graphics.Point pt = new android.graphics.Point();
                windowManager.getDefaultDisplay().getRealSize(pt);
                w = pt.x;
                h = pt.y;
            }
        } catch (Throwable ignored) {
        }
        if (w <= 0 || h <= 0) {
            android.util.DisplayMetrics dm = getResources().getDisplayMetrics();
            w = dm.widthPixels;
            h = dm.heightPixels;
        }
        return new int[]{w, h};
    }

    /** 小球矩形交给 native 记录（mode=2 时 nativeGetVisibleRect 原样返回）。 */
    private void pushBallRectToNative() {
        if (ballView == null || ballLp == null || !NativeBridge.isLoaded()) return;
        try {
            NativeBridge.nativeSetBallRect(ballLp.x, ballLp.y, ballLp.width, ballLp.height);
        } catch (Throwable ignored) {
        }
    }

    /** 渲染线程每帧回调：合并成一次主线程同步，避免每帧刷主线程消息。 */
    private void scheduleMenuRectSync() {
        if (rectSyncPending || menuView == null || menuLp == null) return;
        rectSyncPending = true;
        main.post(new Runnable() {
            @Override
            public void run() {
                rectSyncPending = false;
                syncMenuRect();
            }
        });
    }

    /** 读 native 当前可见矩形（out 长度 >= 5：x,y,w,h,mode）。 */
    private boolean readNativeRect(int[] out) {
        if (out == null || out.length < 5) return false;
        return NativeBridge.nativeGetVisibleRect(out);
    }

    /** 主线程：把 native 的菜单矩形应用到 WindowManager（位置/尺寸变了才 updateViewLayout）。 */
    private void syncMenuRect() {
        if (menuView == null || menuLp == null || windowManager == null) return;
        if (!NativeBridge.isLoaded()) return;
        try {
            if (!NativeBridge.nativeGetVisibleRect(rectBuf)) return;
        } catch (Throwable t) {
            return;
        }
        if (rectBuf[4] != 1) return;  // 只有菜单模式才按矩形同步窗口
        final int x = rectBuf[0], y = rectBuf[1];
        final int w = rectBuf[2], h = rectBuf[3];
        if (w <= 0 || h <= 0) return;
        if (x == lastRectX && y == lastRectY && w == lastRectW && h == lastRectH) return;
        lastRectX = x;
        lastRectY = y;
        lastRectW = w;
        lastRectH = h;
        menuLp.x = x;
        menuLp.y = y;
        menuLp.width = w;
        menuLp.height = h;
        menuView.setWindowOrigin(x, y);
        try {
            windowManager.updateViewLayout(menuView, menuLp);
            Log.i(TAG, "[overlay] window -> " + w + "x" + h + " @" + x + "," + y);
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] update overlay window failed: " + t);
        }
    }

    // ------------------------------------------------------------ 清理
    private void removeMenu() {
        if (menuView != null) {
            try {
                if (windowManager != null) windowManager.removeView(menuView);
            } catch (Throwable ignored) {
            }
            menuView = null;
        }
        menuLp = null;
    }

    private void removeBall() {
        if (ballView != null) {
            try {
                if (windowManager != null) windowManager.removeView(ballView);
            } catch (Throwable ignored) {
            }
            ballView = null;
        }
    }

    private void hideAllViews() {
        main.removeCallbacks(changesPoller);
        hideIpcStatus();
        removeMenu();
        removeBall();
        if (NativeBridge.isLoaded()) {
            try {
                NativeBridge.nativeSetVisibleMode(0);
            } catch (Throwable ignored) {
            }
        }
        setState(STATE_HIDDEN);
    }

    private void persistState() {
        try {
            String state = NativeBridge.nativeGetState();
            if (state != null && state.length() > 0) {
                prefs().edit().putString(KEY_STATE, state).commit();
            }
        } catch (Throwable ignored) {
        }
    }

    // ------------------------------------------------------------ IPC（游戏进程）
    /** 连游戏进程的 native IPC（kibo.<包名>）；连不上只 warning，悬浮窗照常可用。 */
    private void startIpcClient() {
        if (ipcClient != null) {
            return;
        }
        ipcClient = new KiboSocketClient();
        ipcClient.start(this, new KiboSocketClient.Listener() {
            @Override
            public void onState(boolean connected, String detail) {
                if (connected) {
                    final int pid = KiboSocketClient.pid();
                    if (pid > 0 && pid != lastGamePid) {
                        final boolean first = (lastGamePid == -1);
                        lastGamePid = pid;
                        if (!first) {
                            pendingReapply = true;
                        }
                    }
                }
                updateIpcStatus(connected, detail);
            }

            @Override
            public void onData(boolean namesReady, String[] available) {
                updateAvailable(namesReady, available);
            }

            @Override
            public void onComboOptions(final String id, final int hero, final String raw) {
                // raw = "heroId:item|item;heroId2:item|…;"，取当前英雄那一段，转成 "item|item;…"
                String items = null;
                for (String seg : raw.split(";")) {
                    if (seg.length() == 0) continue;
                    final int colon = seg.indexOf(':');
                    if (colon <= 0) continue;
                    final int h;
                    try {
                        h = Integer.parseInt(seg.substring(0, colon));
                    } catch (Throwable t) {
                        continue;
                    }
                    if (h == hero || items == null) {
                        items = seg.substring(colon + 1);
                        if (h == hero) break;
                    }
                }
                if (items == null || items.length() == 0) return;
                final StringBuilder csv = new StringBuilder();
                for (String it : items.split("\\|")) {
                    if (it.length() == 0) continue;
                    if (csv.length() > 0) csv.append(';');
                    csv.append(it).append('|').append(it);
                }
                if (csv.length() == 0) return;
                final String out = csv.toString();
                final Handler h2 = main;
                h2.post(new Runnable() {
                    @Override
                    public void run() {
                        try {
                            NativeBridge.nativeSetComboOptions(id, out);
                        } catch (Throwable ignored) {
                        }
                    }
                });
            }

            @Override
            public void onPosition(final double x, final double y, final double z) {
                // 回传到悬浮窗菜单（native 侧在 UI 线程改 ImGui 状态）
                final Handler h = main;
                h.post(new Runnable() {
                    @Override
                    public void run() {
                        try {
                            NativeBridge.nativeSetNumber("movement.teleportX", x);
                            NativeBridge.nativeSetNumber("movement.teleportY", y);
                            NativeBridge.nativeSetNumber("movement.teleportZ", z);
                        } catch (Throwable ignored) {
                        }
                    }
                });
            }
        });
    }

    private void stopIpcClient() {
        KiboSocketClient c = ipcClient;
        ipcClient = null;
        if (c != null) {
            c.stop();
        }
    }

    /** 菜单打开时在底部显示 IPC 状态（「已连接 · pid… · il2cpp…」/「未连接」），不拦触摸。 */
    // 悬浮窗上的「IPC: 已连接…」是一个独立的 overlay 窗口，容易在切后台时残留、挡系统界面；
    // 已停用，连接状态改在 Kibo App 里看（菜单底部仍有"已接入 N"）。
    private static final boolean SHOW_IPC_CHIP = false;

    private void showIpcStatus() {
        if (!SHOW_IPC_CHIP) {
            return;
        }
        if (windowManager == null) {
            return;
        }
        try {
            if (ipcStatusView == null) {
                ipcStatusView = new TextView(this);
                ipcStatusView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
                ipcStatusView.setPadding(dp(10), dp(5), dp(10), dp(5));
                GradientDrawable bg = new GradientDrawable();
                bg.setColor(0xCC14161B);
                bg.setCornerRadius(dp(10));
                ipcStatusView.setBackground(bg);
                ipcStatusView.setText(KiboSocketClient.statusText());
                ipcStatusLp = baseParams();
                ipcStatusLp.width = WindowManager.LayoutParams.WRAP_CONTENT;
                ipcStatusLp.height = WindowManager.LayoutParams.WRAP_CONTENT;
                ipcStatusLp.gravity = Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL;
                ipcStatusLp.y = dp(10);
                ipcStatusLp.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN;
                windowManager.addView(ipcStatusView, ipcStatusLp);
                updateIpcStatus(KiboSocketClient.isConnected(), KiboSocketClient.statusText());
            } else {
                updateIpcStatus(KiboSocketClient.isConnected(), KiboSocketClient.statusText());
            }
        } catch (Throwable t) {
            ipcStatusView = null;
            Log.w(TAG, "[overlay] ipc status view failed: " + t);
        }
    }

    private void hideIpcStatus() {
        if (ipcStatusView == null) {
            return;
        }
        try {
            if (windowManager != null) {
                windowManager.removeView(ipcStatusView);
            }
        } catch (Throwable ignored) {
        }
        ipcStatusView = null;
    }

    private void updateIpcStatus(final boolean connected, final String detail) {
        if (!SHOW_IPC_CHIP) {
            return;
        }
        main.post(new Runnable() {
            @Override
            public void run() {
                if (ipcStatusView == null) {
                    return;
                }
                ipcStatusView.setText(connected ? ("IPC: " + detail) : "IPC: 未连接");
                ipcStatusView.setTextColor(connected ? 0xFF9FE6A0 : 0xFFC9D1E0);
            }
        });
    }

    /** 游戏进程上报 names/features 变化（IPC 线程回调）→ 切主线程转给 native 菜单。 */
    private int lastGamePid = -1;
    private boolean pendingReapply = false;

    private void updateAvailable(final boolean namesReady, final String[] available) {
        if (namesReady && pendingReapply && available != null && available.length > 0) {
            pendingReapply = false;
            if (NativeBridge.isLoaded()) {
                try {
                    NativeBridge.nativeReapplyAll();
                    Log.i(TAG, "[overlay] 游戏重连：已重放所有开关/数值");
                } catch (Throwable t) {
                    Log.w(TAG, "[overlay] nativeReapplyAll failed: " + t);
                }
            }
        }
        final String csv = joinIds(available);
        main.post(new Runnable() {
            @Override
            public void run() {
                applyAvailableToMenu(csv);
                Log.i(TAG, "[overlay] available controls: names=" + namesReady
                        + " count=" + (available == null ? 0 : available.length));
            }
        });
    }

    /** 告诉 native 菜单哪些控件在游戏进程里已接入（不在列表的显示「未接入」）。 */
    private void applyAvailableToMenu(String csv) {
        if (!NativeBridge.isLoaded()) {
            return;
        }
        try {
            NativeBridge.nativeSetAvailableCsv(csv == null ? "" : csv);
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] nativeSetAvailableCsv failed: " + t);
        }
    }

    private static String joinIds(String[] ids) {
        if (ids == null || ids.length == 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < ids.length; i++) {
            if (i > 0) {
                sb.append(',');
            }
            sb.append(ids[i]);
        }
        return sb.toString();
    }

    // ------------------------------------------------------------ 工具
    private boolean hasOverlayPermission() {
        return Build.VERSION.SDK_INT < 23 || Settings.canDrawOverlays(this);
    }

    private int overlayType() {
        return Build.VERSION.SDK_INT >= 26 ? 2038 : 2002;
    }

    private WindowManager.LayoutParams baseParams() {
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams();
        lp.type = overlayType();
        lp.format = PixelFormat.TRANSLUCENT;
        // 窗口只覆盖"当前可见内容"（菜单/小球矩形）。NOT_FOCUSABLE + NOT_TOUCH_MODAL 让
        // 窗口外的触摸直接传给下面的游戏；LAYOUT_NO_LIMITS/IN_SCREEN 让 x/y 用全屏坐标。
        lp.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS;
        lp.gravity = Gravity.TOP | Gravity.START;
        lp.x = 0;
        lp.y = 0;
        return lp;
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
                getResources().getDisplayMetrics());
    }

    private SharedPreferences prefs() {
        return getSharedPreferences(PREF, Context.MODE_PRIVATE);
    }

    private void toast(String msg) {
        try {
            Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
        } catch (Throwable ignored) {
        }
    }

    private void throwable(Throwable t) {
        toast("Kibo 悬浮窗启动失败: " + t);
    }

    /** APK 内 assets/font/DroidSansFallback.ttf 解压到 filesDir/kibo/font.ttf（首帧前给 native）。 */
    private String ensureHdFont() {
        try {
            File dir = new File(getFilesDir(), "kibo");
            if (!dir.exists() && !dir.mkdirs()) {
                return null;
            }
            File out = new File(dir, "font.ttf");
            File ascii = new File(dir, "ascii.ttf");
            final boolean cjkOk = out.isFile() && out.length() > 100 * 1024;
            if (!(ascii.isFile() && ascii.length() > 50 * 1024)) {
                try {
                    InputStream ain = getAssets().open("font/ascii.ttf");
                    FileOutputStream afos = new FileOutputStream(ascii);
                    byte[] ab = new byte[64 * 1024];
                    int an;
                    while ((an = ain.read(ab)) > 0) afos.write(ab, 0, an);
                    ain.close();
                    afos.close();
                } catch (Throwable ignored) {
                }
            }
            if (cjkOk) {
                return ascii.isFile() ? out.getAbsolutePath() + "|" + ascii.getAbsolutePath()
                        : out.getAbsolutePath();
            }
            InputStream in = getAssets().open("font/DroidSansFallback.ttf");
            FileOutputStream fos = new FileOutputStream(out);
            try {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) > 0) fos.write(buf, 0, n);
            } finally {
                try {
                    in.close();
                } catch (Throwable ignored) {
                }
                try {
                    fos.close();
                } catch (Throwable ignored) {
                }
            }
            Log.i(TAG, "[overlay] extracted bundled font " + out.length() + " bytes ascii="
                    + ascii.length());
            return ascii.isFile() ? out.getAbsolutePath() + "|" + ascii.getAbsolutePath()
                    : out.getAbsolutePath();
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] extract font failed: " + t);
            return null;
        }
    }

    private String configPath() {
        return new java.io.File(getFilesDir(), "kibo_config.json").getAbsolutePath();
    }

    // ---------------------------------------------------------------- 文本输入悬浮窗
    // ImGui 菜单里的输入框唤不起系统输入法：点中文本控件时由宿主弹这个窗口。
    private View textInputView;

    private void showTextInputWindow(final String id, String current) {
        if (windowManager == null) return;
        hideTextInputWindow();
        final LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setPadding(28, 24, 28, 24);
        panel.setBackgroundColor(0xF214161B);
        final EditText edit = new EditText(this);
        edit.setText(current);
        edit.setSingleLine(true);
        edit.setTextColor(0xFFE6EBF5);
        edit.setHintTextColor(0xFF7A8290);
        edit.setHint("输入内容");
        edit.setTextSize(16);
        panel.addView(edit, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        final LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        final Button ok = new Button(this);
        ok.setText("确定");
        ok.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                final String text = edit.getText() == null ? "" : edit.getText().toString().trim();
                try {
                    NativeBridge.nativeApplyText(id, text);
                } catch (Throwable ignored) {
                }
                hideTextInputWindow();
            }
        });
        final Button cancel = new Button(this);
        cancel.setText("取消");
        cancel.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                hideTextInputWindow();
            }
        });
        row.addView(ok, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        row.addView(cancel, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        panel.addView(row);
        final WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                2038,  /* TYPE_APPLICATION_OVERLAY */
                WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.CENTER;
        lp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE
                | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        try {
            windowManager.addView(panel, lp);
            textInputView = panel;
            edit.requestFocus();
            final InputMethodManager imm =
                    (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
            if (imm != null) {
                edit.postDelayed(new Runnable() {
                    @Override
                    public void run() {
                        imm.showSoftInput(edit, InputMethodManager.SHOW_IMPLICIT);
                    }
                }, 150);
            }
        } catch (Throwable t) {
            Log.w(TAG, "[overlay] text input window failed: " + t);
        }
    }

    private void hideTextInputWindow() {
        if (textInputView == null || windowManager == null) return;
        try {
            windowManager.removeView(textInputView);
        } catch (Throwable ignored) {
        }
        textInputView = null;
    }

}