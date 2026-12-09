package com.kibo.module;

import android.content.Context;
import android.os.Build;
import android.os.Process;
import android.util.Log;

import com.kibo.overlay.NativeBridge;

import java.io.BufferedReader;
import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.StringReader;
import java.util.ArrayList;
import java.util.List;

/**
 * 目标进程内只读探测（M1）：包名 / pid+uid / libil2cpp.so 基址与路径 /
 * dlopen(RTLD_NOLOAD) 句柄 / dlsym 探测清单命中或 miss / 一行 KIBO_PROBE 汇总。
 * 全部打到 logcat tag=Kibo，不修改进程状态、不注册游戏 hook。
 */
final class Probe {

    static final String TAG = "Kibo";

    static final String[] DLSYM_NAMES = {
            "il2cpp_domain_get",
            "il2cpp_domain_assembly_open",
            "il2cpp_class_from_name",
            "il2cpp_class_get_method_from_name",
            "il2cpp_method_from_name",
            "il2cpp_field_get_offset",
            "il2cpp_thread_attach",
            "il2cpp_thread_current",
            "il2cpp_runtime_invoke",
            "il2cpp_string_new",
            "il2cpp_object_new",
            "il2cpp_gc_disable",
            "il2cpp_assembly_get_image",
    };

    private static boolean started = false;
    private static boolean nativeLoaded = false;
    private static boolean nativeTried = false;

    private Probe() {
    }

    static void logError(String where, Throwable t) {
        Log.e(TAG, "[probe] " + where + " failed: "
                + (t == null ? "null" : (t.getClass().getSimpleName() + ": " + t.getMessage())));
    }

    /** 每个目标进程只跑一次。 */
    static synchronized void runOnce(Context ctx, String where) {
        if (started) {
            return;
        }
        started = true;
        try {
            final String pkg = ctx.getPackageName();
            final int pid = Process.myPid();
            final int uid = uid();
            Log.i(TAG, "[hook] " + where + " fired, pkg=" + pkg + " pid=" + pid + " uid=" + uid
                    + " sdk=" + Build.VERSION.SDK_INT
                    + " abi=" + (Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "?"));

            MapsInfo mi = readMaps();
            if (mi == null) {
                Log.w(TAG, "[maps] /proc/self/maps 不可读");
            } else if (mi.libil2cppPath == null) {
                Log.w(TAG, "[maps] libil2cpp.so 尚未加载");
            } else {
                Log.i(TAG, String.format("[maps] libil2cpp.so base=0x%x size=0x%x path=%s",
                        mi.libil2cppBase, mi.libil2cppSize, mi.libil2cppPath));
            }

            if (!ensureNative(ctx)) {
                Log.w(TAG, "[probe] libkibo.so 在目标进程不可用，dlsym 清单跳过");
                return;
            }
            String report = NativeBridge.nativeProbe();
            List<String> lines = splitLines(report);
            int hit = 0;
            boolean dlopenOk = false;
            for (String line : lines) {
                if (line.startsWith("[dlsym] ") && line.contains("=0x")) {
                    hit++;
                }
                if (line.startsWith("[dlopen]") && line.contains("handle=")) {
                    dlopenOk = true;
                }
                Log.i(TAG, line);
            }
            long base = mi == null ? 0 : mi.libil2cppBase;
            Log.i(TAG, "KIBO_PROBE pkg=" + pkg + " pid=" + pid + " uid=" + uid
                    + " sdk=" + Build.VERSION.SDK_INT
                    + String.format(" il2cpp=0x%x", base)
                    + " dlopen=" + (dlopenOk ? "ok" : "miss")
                    + " dlsym=" + hit + "/" + DLSYM_NAMES.length);
        } catch (Throwable t) {
            logError("runOnce", t);
        }
    }

    private static int uid() {
        try {
            Object v = android.os.Process.class.getMethod("myUid").invoke(null);
            if (v instanceof Integer) {
                return ((Integer) v).intValue();
            }
        } catch (Throwable ignored) {
        }
        return -1;
    }

    // ------------------------------------------------------------ /proc/self/maps
    private static final class MapsInfo {
        String libil2cppPath;
        long libil2cppBase;
        long libil2cppSize;
    }

    private static MapsInfo readMaps() {
        BufferedReader r = null;
        try {
            r = new BufferedReader(new StringReader(readAll(new File("/proc/self/maps"))));
            MapsInfo info = new MapsInfo();
            String line;
            while ((line = r.readLine()) != null) {
                if (!line.contains("libil2cpp.so")) {
                    continue;
                }
                int sp = line.indexOf(' ');
                if (sp <= 0) {
                    continue;
                }
                String range = line.substring(0, sp);
                int dash = range.indexOf('-');
                if (dash <= 0) {
                    continue;
                }
                long lo = Long.parseLong(range.substring(0, dash), 16);
                long hi = Long.parseLong(range.substring(dash + 1), 16);
                if (info.libil2cppPath == null) {
                    info.libil2cppBase = lo;
                    info.libil2cppSize = hi - lo;
                    int p = line.indexOf('/');
                    if (p > 0) {
                        String path = line.substring(p).trim();
                        String deleted = " (deleted)";
                        if (path.endsWith(deleted)) {
                            path = path.substring(0, path.length() - deleted.length());
                        }
                        info.libil2cppPath = path;
                    }
                } else {
                    info.libil2cppSize = hi - info.libil2cppBase;
                }
            }
            return info;
        } catch (Throwable t) {
            return null;
        } finally {
            closeQuietly(r);
        }
    }

    // ------------------------------------------------------------ native lib
    /**
     * libkibo.so 在目标进程的加载统一交给 GameNative（从模块 APK 解出 -> code_cache -> System.load），
     * 避免同一进程出现两份 libkibo.so。此处只做状态缓存 + 日志。
     */
    static synchronized boolean ensureNative(Context ctx) {
        if (nativeLoaded) {
            return true;
        }
        if (nativeTried) {
            return nativeLoaded;
        }
        nativeTried = true;
        nativeLoaded = GameNative.ensureLoaded(ctx);
        if (nativeLoaded) {
            Log.i(TAG, "[native] libkibo.so 已在目标进程加载，dlsym 清单可用");
        }
        return nativeLoaded;
    }

    // ------------------------------------------------------------ helpers
    private static String readAll(File f) throws Exception {
        FileInputStream in = null;
        try {
            in = new FileInputStream(f);
            byte[] buf = new byte[8192];
            StringBuilder sb = new StringBuilder();
            int n;
            while ((n = in.read(buf)) > 0) {
                sb.append(new String(buf, 0, n, "UTF-8"));
            }
            return sb.toString();
        } finally {
            closeQuietly(in);
        }
    }

    private static List<String> splitLines(String s) {
        List<String> out = new ArrayList<String>();
        if (s == null) {
            return out;
        }
        for (String line : s.split("\n")) {
            if (line.length() > 0) {
                out.add(line);
            }
        }
        return out;
    }

    private static void closeQuietly(Object c) {
        if (c == null) {
            return;
        }
        try {
            if (c instanceof Closeable) {
                ((Closeable) c).close();
            }
        } catch (Throwable ignored) {
        }
    }
}
