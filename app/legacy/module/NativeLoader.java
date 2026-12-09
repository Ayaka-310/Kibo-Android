package com.kibo.module;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * 加载 libkibo.so。
 * - 模块 App 自己：lib 随 APK 安装（extractNativeLibs），System.loadLibrary 直接可用。
 * - 注入到游戏进程（LSPosed）：模块 APK 里的 so 需要解到游戏私有目录再 System.load。
 */
public final class NativeLoader {
    private static final String SO_ENTRY = "lib/arm64-v8a/libkibo.so";
    private static volatile boolean sLoaded = false;

    private NativeLoader() {}

    public static synchronized boolean ensureLoaded(Context ctx) {
        if (sLoaded && NativeBridge.isLoaded()) return true;
        if (NativeBridge.load()) {
            sLoaded = true;
            KiboLog.i("libkibo.so 已从 APK native 库加载");
            return true;
        }
        String apk = moduleApkPath(ctx);
        if (apk == null) {
            KiboLog.e("找不到模块 APK 路径，无法解出 libkibo.so");
            return false;
        }
        File dir = ctx.getDir("kibo_native", Context.MODE_PRIVATE);
        File so = new File(dir, "libkibo.so");
        try {
            if (!extract(apk, so)) {
                KiboLog.e("解压 libkibo.so 失败: " + apk);
                return false;
            }
            System.load(so.getAbsolutePath());
            sLoaded = true;
            KiboLog.i("libkibo.so 已解压并加载: " + so.getAbsolutePath());
            return true;
        } catch (Throwable t) {
            KiboLog.e("System.load 失败", t);
            return false;
        }
    }

    /** 模块 APK 路径：注入进程里用 code source，普通进程用 PackageManager。 */
    public static String moduleApkPath(Context ctx) {
        try {
            java.security.CodeSource cs = KiboModule.class.getProtectionDomain().getCodeSource();
            if (cs != null && cs.getLocation() != null) {
                String p = cs.getLocation().toURI().getPath();
                if (p != null && new File(p).isFile()) return p;
            }
        } catch (Throwable ignored) {
        }
        try {
            if (ctx != null) {
                PackageManager pm = ctx.getPackageManager();
                ApplicationInfo ai = pm.getApplicationInfo(ctx.getPackageName(), 0);
                if (ai != null && ai.sourceDir != null) return ai.sourceDir;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static boolean extract(String apkPath, File target) throws Throwable {
        ZipFile zip = new ZipFile(apkPath);
        try {
            ZipEntry entry = zip.getEntry(SO_ENTRY);
            if (entry == null) return false;
            if (target.exists() && target.length() == entry.getSize() && target.length() > 0) {
                return true;
            }
            File tmp = new File(target.getAbsolutePath() + ".tmp");
            InputStream in = zip.getInputStream(entry);
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                byte[] buf = new byte[64 * 1024];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            } finally {
                try { in.close(); } catch (Throwable ignored) {}
                try { out.close(); } catch (Throwable ignored) {}
            }
            if (target.exists()) target.delete();
            if (!tmp.renameTo(target)) {
                tmp.delete();
                return false;
            }
            return true;
        } finally {
            try { zip.close(); } catch (Throwable ignored) {}
        }
    }
}
