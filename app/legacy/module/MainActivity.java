package com.kibo.module;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.text.SpannableString;
import android.text.style.ForegroundColorSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/** 模块 App 界面：授权悬浮窗 → 启动菜单（不依赖游戏，可先验收 UI）。 */
public final class MainActivity extends Activity {
    private TextView status;
    private Button startBtn;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        refreshStatus();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshStatus();
    }

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(18);
        root.setPadding(pad, pad, pad, pad);
        root.setBackgroundColor(Color.parseColor("#0E1116"));
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("Kibo · M1 菜单骨架");
        title.setTextColor(Color.parseColor("#5CC2FF"));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("菜单骨架 · 功能未启用\n所有功能控件均为占位（禁用态），仅用于验收界面。");
        sub.setTextColor(Color.parseColor("#9AA4B2"));
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        sub.setPadding(0, dp(6), 0, dp(14));
        root.addView(sub);

        status = new TextView(this);
        status.setTextColor(Color.parseColor("#E8EDF5"));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        status.setPadding(0, 0, 0, dp(14));
        status.setTextIsSelectable(true);
        root.addView(status);

        startBtn = new Button(this);
        startBtn.setText("启动悬浮窗菜单");
        startBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (!Settings.canDrawOverlays(MainActivity.this)) {
                    requestOverlayPermission();
                } else {
                    FloatingMenuService.start(MainActivity.this);
                    finish();
                }
            }
        });
        root.addView(startBtn);

        Button perm = new Button(this);
        perm.setText("授权悬浮窗（SYSTEM_ALERT_WINDOW）");
        perm.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                requestOverlayPermission();
            }
        });
        root.addView(perm);

        Button stop = new Button(this);
        stop.setText("停止悬浮窗菜单");
        stop.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                FloatingMenuService.stop(MainActivity.this);
                refreshStatus();
            }
        });
        root.addView(stop);

        Button selfTest = new Button(this);
        selfTest.setText("native 自检");
        selfTest.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                runSelfTest();
            }
        });
        root.addView(selfTest);

        TextView help = new TextView(this);
        help.setText(helpText());
        help.setTextColor(Color.parseColor("#9AA4B2"));
        help.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        help.setPadding(0, dp(16), 0, dp(24));
        root.addView(help);
        return scroll;
    }

    private String helpText() {
        return "怎么用（无需游戏）：\n"
                + "1. 点「授权悬浮窗」，在系统设置里允许本应用显示在其他应用上层。\n"
                + "2. 点「启动悬浮窗菜单」，回到桌面即可看到菜单。\n"
                + "3. 菜单可拖动标题栏、右上角折叠、底部「缩放」0.8~1.6x，位置/页面/缩放会记忆。\n"
                + "4. 全部功能控件为灰态，悬停/副标题显示「暂未实现」。\n\n"
                + "LSPosed 注入验证（可选，需游戏）：\n"
                + "· 在 LSPosed 里启用本模块，作用域勾选下面 3 个包；\n"
                + "· 启动游戏后执行：adb shell logcat | grep -E \"tag|Kibo\"\n"
                + "· 命中会打印「注入命中 &lt;包名&gt;」。M1 不注册任何 hook。\n\n"
                + "目标包：\n"
                + "· com.manjuu.promilia（官服/国内）\n"
                + "· com.manjuu.promilia.bilibili（B服）\n"
                + "· com.jimi.azurpromilia（国际/另一服）";
    }

    private void requestOverlayPermission() {
        try {
            Intent i = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + getPackageName()));
            startActivity(i);
        } catch (Throwable t) {
            KiboLog.e("打开悬浮窗授权页失败", t);
        }
    }

    private void runSelfTest() {
        if (!NativeLoader.ensureLoaded(this)) {
            status.setText("native 未加载：libkibo.so 缺失或 ABI 不匹配");
            return;
        }
        float density = getResources().getDisplayMetrics().density;
        NativeBridge.nativeInit(getFilesDir().getAbsolutePath(), density,
                MenuSpecLoader.load(this));
        String st = NativeBridge.nativeSelfTest();
        status.setText("native 自检：\n" + st);
        KiboLog.i("自检: " + st);
    }

    private void refreshStatus() {
        boolean overlayOk = Settings.canDrawOverlays(this) || Build.VERSION.SDK_INT < 23;
        String injected = KiboModule.lastInjectedPackage();
        String text = "悬浮窗权限：" + (overlayOk ? "已授权" : "未授权")
                + "\nlibkibo.so：" + (NativeBridge.isLoaded() ? "已加载" : "未加载")
                + "\n菜单 spec：" + (MenuSpecLoader.load(this) == null ? "内置 10 页占位" : "menu.json")
                + "\nLSPosed 注入（本进程无关）：" + (injected == null ? "未检测" : injected);
        status.setText(text);
        startBtn.setText(overlayOk ? "启动悬浮窗菜单" : "授权并启动悬浮窗菜单");
    }

    private int dp(float v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }
}
