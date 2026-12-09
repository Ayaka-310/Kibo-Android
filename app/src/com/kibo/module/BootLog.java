package com.kibo.module;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * 启动诊断日志：蓝原进程的 logcat 常常拿不到模块输出，这里同时写
 * <code_cache>/kibo/boot.log（与 native 的 kibo.log 同目录），可用 root shell 直接读。
 */
final class BootLog {

    private static final String TAG = "Kibo";
    private static File sFile;
    private static boolean sInit;

    private BootLog() {
    }

    static synchronized void init(Context ctx) {
        if (sInit || ctx == null) return;
        sInit = true;
        try {
            File dir = new File(ctx.getCodeCacheDir(), "kibo");
            if (!dir.exists() && !dir.mkdirs()) return;
            sFile = new File(dir, "boot.log");
        } catch (Throwable ignored) {
        }
    }

    static void write(String msg) {
        Log.i(TAG, msg);
        if (sFile == null) return;
        final String line = new SimpleDateFormat("HH:mm:ss.SSS", Locale.US).format(new Date())
                + " " + msg + "\n";
        try (FileOutputStream fos = new FileOutputStream(sFile, true)) {
            fos.write(line.getBytes("UTF-8"));
        } catch (Throwable ignored) {
        }
    }

    static void write(String msg, Throwable t) {
        write(msg + " | " + t);
    }
}
