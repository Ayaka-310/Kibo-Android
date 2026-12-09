package com.kibo.overlay;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.ColorDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.text.SpannableString;
import android.text.Spanned;
import android.text.style.ForegroundColorSpan;
import android.util.Log;
import android.util.TypedValue;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/**
 * 入口 Activity：打开/关闭悬浮窗、引导悬浮窗权限、显示真实状态。
 * 状态从 OverlayService 静态状态拉取 + 监听，保证与服务一致（不会再出现「实际在跑但显示未打开」）。
 */
public class MainActivity extends Activity implements OverlayService.StateListener {

    private static final String TAG = "Kibo";

    private TextView status;
    private Button openBtn;
    private Button closeBtn;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setBackgroundDrawable(new ColorDrawable(Color.parseColor("#14161B")));
        setContentView(buildUi());
        // 打开 App / 安装包后不要自动弹悬浮窗：只由用户点"打开悬浮窗"启动，
        // 或点击悬浮小球展开；游戏前后台广播只恢复用户自己打开过的视图。
        refresh();
    }

    @Override
    protected void onResume() {
        super.onResume();
        OverlayService.addStateListener(this);
        refresh();
    }

    @Override
    protected void onPause() {
        OverlayService.removeStateListener(this);
        super.onPause();
    }

    @Override
    public void onOverlayStateChanged(int state) {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                refresh();
            }
        });
    }

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#14161B"));
        scroll.setFillViewport(true);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(24), dp(20), dp(24));
        root.setBackgroundColor(Color.parseColor("#14161B"));
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("Kibo · 悬浮窗");
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("M1 悬浮窗骨架 · 所有功能控件暂未实现");
        sub.setTextColor(Color.parseColor("#8A93A5"));
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        sub.setPadding(0, dp(4), 0, dp(16));
        root.addView(sub);

        status = new TextView(this);
        status.setTextColor(Color.parseColor("#C9D1E0"));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        status.setPadding(0, 0, 0, dp(18));
        status.setTextIsSelectable(true);
        root.addView(status);

        openBtn = new Button(this);
        openBtn.setText("打开悬浮窗");
        openBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (!hasOverlayPermission()) {
                    requestOverlayPermission();
                    return;
                }
                // 只显示悬浮小球（收起态）；点小球才展开菜单
                OverlayService.collapseToBall(MainActivity.this);
                refresh();
            }
        });
        root.addView(openBtn);

        closeBtn = new Button(this);
        closeBtn.setText("关闭悬浮窗（退出服务）");
        closeBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                OverlayService.shutdown(MainActivity.this);
                refresh();
            }
        });
        root.addView(closeBtn);

        Button perm = new Button(this);
        perm.setText("授权悬浮窗（SYSTEM_ALERT_WINDOW）");
        perm.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                requestOverlayPermission();
            }
        });
        root.addView(perm);

        TextView help = new TextView(this);
        help.setText("怎么用（无需游戏）：\n"
                + "1. 授权悬浮窗 → 打开悬浮窗；悬浮窗可拖动标题栏、右下角缩放；\n"
                + "2. 悬浮窗右上 × = 收起成悬浮小球，点小球重新展开；\n"
                + "3. 悬浮窗只在手动点「打开悬浮窗」或点小球时展开，打开游戏/App 不会自动弹出。\n\n"
                + "LSPosed 注入验证：作用域勾选 3 个包，启动游戏后 logcat -s Kibo 看 [Kibo] injected。");
        help.setTextColor(Color.parseColor("#8A93A5"));
        help.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        help.setPadding(0, dp(20), 0, dp(24));
        root.addView(help);
        return scroll;
    }

    private boolean hasOverlayPermission() {
        return Build.VERSION.SDK_INT < 23 || Settings.canDrawOverlays(this);
    }

    private void requestOverlayPermission() {
        try {
            Intent i = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + getPackageName()));
            startActivity(i);
        } catch (Throwable t) {
            Log.e(TAG, "[ui] open overlay settings failed", t);
        }
    }

    private void refresh() {
        int state = OverlayService.getState();
        boolean perm = hasOverlayPermission();
        StringBuilder sb = new StringBuilder();
        sb.append("悬浮窗权限：").append(perm ? "已授权" : "未授权").append('\n');
        sb.append("悬浮窗状态：").append(stateName(state)).append('\n');
        sb.append("游戏进程 IPC：").append(KiboSocketClient.statusText()).append('\n');
        if (NativeBridge.isLoaded()) {
            String font = "?";
            try {
                font = NativeBridge.nativeFontInfo();
            } catch (Throwable ignored) {
            }
            sb.append("字体：").append(font);
        } else {
            sb.append("字体：尚未初始化（先打开一次悬浮窗）");
        }
        status.setText(sb.toString());
        openBtn.setEnabled(state != OverlayService.STATE_MENU);
        closeBtn.setEnabled(state != OverlayService.STATE_STOPPED);
    }

    private static String stateName(int state) {
        switch (state) {
            case OverlayService.STATE_MENU:
                return "悬浮窗已打开";
            case OverlayService.STATE_BALL:
                return "悬浮窗已打开";
            case OverlayService.STATE_HIDDEN:
                return "服务在后台（无视图）";
            default:
                return "未打开";
        }
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
                getResources().getDisplayMetrics());
    }
}
