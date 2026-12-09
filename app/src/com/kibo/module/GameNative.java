package com.kibo.module;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.os.Build;
import android.os.Process;
import android.util.Log;

import java.io.Closeable;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * 目标游戏进程内的 libkibo.so 加载器。
 *
 * LSPosed 注入后模块 native 库不在游戏进程的 nativeLibraryPath 里，System.loadLibrary("kibo")
 * 必然失败；这里按 task-4 的方案从模块 APK（PackageManager 查 com.kibo.module 的 sourceDir）
 * 解出 lib/arm64-v8a/libkibo.so 到目标进程 code_cache/kibo/，再 System.load。
 * 失败只打 logcat(tag=Kibo) 说明原因，不影响游戏。
 */
final class GameNative {

    private static final String TAG = "Kibo";
    private static final String MODULE_PKG = "com.kibo.module";
    private static final String LIB_ENTRY = "lib/arm64-v8a/libkibo.so";
    private static final String LIB_NAME = "libkibo.so";

    private static boolean loadTried;
    private static boolean loaded;
    private static boolean startTried;

    private GameNative() {
    }

    /** 在游戏进程里加载 libkibo.so（幂等）；失败返回 false，原因已写 logcat。 */
    static synchronized boolean ensureLoaded(Context ctx) {
        if (loaded) {
            return true;
        }
        if (loadTried) {
            return false;
        }
        loadTried = true;
        if (ctx == null) {
            Log.e(TAG, "[game] context 为空，无法加载 libkibo.so");
            return false;
        }
        BootLog.write("[game] ensureLoaded pkg=" + ctx.getPackageName());
        final String abi = Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "?";
        if (!"arm64-v8a".equals(abi)) {
            Log.e(TAG, "[game] ABI=" + abi + "，模块只带 arm64-v8a/libkibo.so，跳过加载");
            return false;
        }
        File so = null;
        try {
            final String apk = moduleApkPath(ctx);
            if (apk == null) {
                Log.e(TAG, "[game] 找不到模块 APK（PackageManager 查 " + MODULE_PKG
                        + " 与模块类 CodeSource 都失败）");
                return false;
            }
            final File dir = targetDir(ctx);
            if (dir == null) {
                Log.e(TAG, "[game] 目标进程 code_cache/kibo 目录不可写");
                return false;
            }
            so = new File(dir, LIB_NAME);
            if (!extractLib(apk, so)) {
                return false;
            }
            so.setReadable(true, true);
            so.setExecutable(true, true);
            System.load(so.getAbsolutePath());
            loaded = true;
            BootLog.write("[game] libkibo.so loaded " + so.getAbsolutePath() + " (" + so.length() + "B)");
            startRvaTable(ctx, apk);
            Log.i(TAG, "[game] libkibo.so loaded into " + ctx.getPackageName()
                    + " pid=" + Process.myPid() + " (" + so.length() + "B, from " + apk + ")");
            return true;
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "[game] System.load(" + (so == null ? "?" : so.getAbsolutePath())
                    + ") 失败: " + e.getMessage());
            return false;
        } catch (Throwable t) {
            Log.e(TAG, "[game] 加载 libkibo.so 失败: "
                    + t.getClass().getSimpleName() + ": " + t.getMessage());
            return false;
        }
    }

    /** 加载 + 通知 native 启动游戏侧服务（幂等）；只在游戏主进程调用。 */
    static synchronized void ensureStarted(Context ctx) {
        if (startTried) {
            return;
        }
        startTried = true;
        if (!ensureLoaded(ctx)) {
            return;
        }
        try {
            final String pkg = ctx.getPackageName();
            final boolean ok = NativeEntry.nativeStart(pkg);
            Log.i(TAG, "[game] nativeStart(" + pkg + ") -> " + ok);
        } catch (Throwable t) {
            Log.e(TAG, "[game] nativeStart 调用失败: " + t);
        }
    }

    // ------------------------------------------------------------ 取模块 APK
    /** 把模块 APK 里 assets/rva/<包名>.rvdb 解到 code_cache/kibo/，再交给 native。 */
    private static void startRvaTable(Context ctx, String apk) {
        try {
            final File dir = targetDir(ctx);
            if (dir == null) return;
            final String pkg = ctx.getPackageName();
            final String entry = "assets/rva/" + pkg + ".rvdb";
            final File out = new File(dir, "rva.rvdb");
            ZipFile zf = new ZipFile(apk);
            try {
                ZipEntry ze = zf.getEntry(entry);
                if (ze == null) {
                    Log.w(TAG, "[game] 模块 APK 没有 " + entry + "（该服未生成 RVA 表）");
                    return;
                }
                // 用 size+CRC 判断版本：只比 size 时，同尺寸重新打包会复用旧表（审计 #2）
                final String want = ze.getSize() + ":" + ze.getCrc();
                final File marker = new File(dir, "rva.rvdb.crc");
                final String have = marker.exists() ? readText(marker) : "";
                if (!out.exists() || out.length() != ze.getSize() || !want.equals(have)) {
                    InputStream in = zf.getInputStream(ze);
                    FileOutputStream fos = new FileOutputStream(out);
                    byte[] buf = new byte[64 * 1024];
                    int n;
                    while ((n = in.read(buf)) > 0) fos.write(buf, 0, n);
                    in.close();
                    fos.close();
                    writeText(marker, want);
                }
            } finally {
                zf.close();
            }
            final boolean ok = NativeEntry.nativeSetRvaPath(out.getAbsolutePath());
            BootLog.write("[game] RVA 表 " + (ok ? "加载成功" : "加载失败") + "（" + pkg + ", "
                    + out.length() + "B）");
        } catch (Throwable t) {
            Log.w(TAG, "[game] RVA 表准备失败", t);
        }
    }

    private static String moduleApkPath(Context ctx) {
        try {
            ApplicationInfo ai = ctx.getPackageManager().getApplicationInfo(MODULE_PKG, 0);
            if (ai != null && ai.sourceDir != null && new File(ai.sourceDir).isFile()) {
                return ai.sourceDir;
            }
        } catch (Throwable t) {
            // Android 11+ 包可见性限制下可能 NameNotFoundException：走模块类 CodeSource 兜底
            Log.w(TAG, "[game] PackageManager 查 " + MODULE_PKG + " 失败: "
                    + t.getClass().getSimpleName());
        }
        try {
            java.security.CodeSource cs = KiboEntry.class.getProtectionDomain().getCodeSource();
            if (cs != null && cs.getLocation() != null) {
                File f = new File(cs.getLocation().toURI());
                if (f.isFile()) {
                    return f.getAbsolutePath();
                }
            }
        } catch (Throwable ignored) {
        }
        // 最后兜底：从模块类所在 ClassLoader 的 dexElements 里找 apk 路径
        try {
            ClassLoader cl = KiboEntry.class.getClassLoader();
            Class<?> bclClass = Class.forName("dalvik.system.BaseDexClassLoader");
            java.lang.reflect.Field plField = bclClass.getDeclaredField("pathList");
            plField.setAccessible(true);
            Object pathList = plField.get(cl);
            java.lang.reflect.Field deField = pathList.getClass().getDeclaredField("dexElements");
            deField.setAccessible(true);
            Object[] elements = (Object[]) deField.get(pathList);
            if (elements != null) {
                for (Object el : elements) {
                    java.lang.reflect.Field pathField = el.getClass().getDeclaredField("path");
                    pathField.setAccessible(true);
                    Object v = pathField.get(el);
                    if (v instanceof String && ((String) v).endsWith(".apk")
                            && new File((String) v).isFile()) {
                        return (String) v;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static File targetDir(Context ctx) {
        try {
            File base = ctx.getCodeCacheDir();
            if (base == null) {
                base = ctx.getCacheDir();
            }
            if (base == null) {
                return null;
            }
            File dir = new File(base, "kibo");
            if (!dir.isDirectory() && !dir.mkdirs() && !dir.isDirectory()) {
                return null;
            }
            return dir;
        } catch (Throwable t) {
            Log.e(TAG, "[game] 取 code_cache 目录失败: " + t);
            return null;
        }
    }

    // ------------------------------------------------------------ 解压 so
    private static String readText(File f) {
        try {
            if (!f.isFile()) return "";
            final byte[] b = new byte[(int) f.length()];
            final java.io.FileInputStream in = new java.io.FileInputStream(f);
            try {
                int off = 0;
                while (off < b.length) {
                    final int n = in.read(b, off, b.length - off);
                    if (n <= 0) break;
                    off += n;
                }
                return new String(b, 0, off, java.nio.charset.StandardCharsets.UTF_8).trim();
            } finally {
                in.close();
            }
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static void writeText(File f, String text) {
        try {
            final java.io.FileOutputStream out = new java.io.FileOutputStream(f);
            try {
                out.write(text.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            } finally {
                out.close();
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean extractLib(String apkPath, File out) {
        ZipFile zip = null;
        InputStream in = null;
        FileOutputStream os = null;
        final File tmp = new File(out.getAbsolutePath() + ".tmp");
        try {
            zip = new ZipFile(apkPath);
            ZipEntry e = zip.getEntry(LIB_ENTRY);
            if (e == null) {
                Log.e(TAG, "[game] 模块 APK 内没有 " + LIB_ENTRY);
                return false;
            }
            // 只比大小不可靠（不同构建的 so 大小可能完全相同），用 zip 的 CRC + 大小做版本标记，
            // 否则装了新 APK 后游戏进程会一直加载 code_cache 里的旧 so（新代码不生效）。
            final File marker = new File(out.getAbsolutePath() + ".crc");
            final String want = e.getSize() + ":" + e.getCrc();
            if (out.isFile() && out.length() > 0 && out.length() == e.getSize()) {
                final String have = readText(marker);
                if (want.equals(have)) {
                    return true;
                }
            }
            in = zip.getInputStream(e);
            os = new FileOutputStream(tmp);
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) {
                os.write(buf, 0, n);
            }
            os.flush();
            os.close();
            os = null;
            if (tmp.length() == 0 || (e.getSize() > 0 && tmp.length() != e.getSize())) {
                Log.e(TAG, "[game] 解压 " + LIB_ENTRY + " 不完整 (" + tmp.length()
                        + "/" + e.getSize() + "B)");
                tmp.delete();
                return false;
            }
            if (!tmp.renameTo(out)) {
                if (!out.delete() || !tmp.renameTo(out)) {
                    Log.e(TAG, "[game] 移动解压后的 so 到 " + out + " 失败");
                    tmp.delete();
                    return false;
                }
            }
            writeText(marker, want);
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "[game] 从模块 APK 解压 " + LIB_ENTRY + " 失败: "
                    + t.getClass().getSimpleName() + ": " + t.getMessage());
            return false;
        } finally {
            closeQuietly(in);
            closeQuietly(os);
            if (zip != null) {
                try {
                    zip.close();
                } catch (Throwable ignored) {
                }
            }
            if (tmp.exists()) {
                tmp.delete();
            }
        }
    }

    private static void closeQuietly(Object c) {
        if (c == null) {
            return;
        }
        try {
            ((Closeable) c).close();
        } catch (Throwable ignored) {
        }
    }
}
