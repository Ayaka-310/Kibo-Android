package com.kibo.module;

import android.content.Context;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;

/** 菜单 spec：优先 APK 内 assets/menu.json（构建时由 spec/menu.json 打包），
 *  其次外部文件（便于不重装更新菜单），都没有时返回 null → native 用 10 页占位。 */
public final class MenuSpecLoader {
    private static final String ASSET = "menu.json";
    private static final String EXTERNAL = "menu.json";

    private MenuSpecLoader() {}

    public static String load(Context ctx) {
        String external = readExternal(ctx);
        if (external != null && external.length() > 2) {
            KiboLog.i("menu spec: 外部文件 " + external.length() + " 字节");
            return external;
        }
        String asset = readAsset(ctx);
        if (asset != null && asset.length() > 2) {
            KiboLog.i("menu spec: assets/menu.json " + asset.length() + " 字节");
            return asset;
        }
        KiboLog.w("menu spec: 未找到 menu.json，使用内置 10 页占位");
        return null;
    }

    public static File externalFile(Context ctx) {
        File dir = ctx.getExternalFilesDir(null);
        return dir == null ? null : new File(dir, EXTERNAL);
    }

    private static String readExternal(Context ctx) {
        File f = externalFile(ctx);
        if (f == null || !f.isFile()) return null;
        try {
            FileInputStream in = new FileInputStream(f);
            try {
                return readAll(in);
            } finally {
                in.close();
            }
        } catch (Throwable t) {
            KiboLog.w("读外部 menu.json 失败: " + t);
            return null;
        }
    }

    private static String readAsset(Context ctx) {
        try {
            InputStream in = ctx.getAssets().open(ASSET);
            try {
                return readAll(in);
            } finally {
                in.close();
            }
        } catch (Throwable t) {
            return null;
        }
    }

    private static String readAll(InputStream in) throws Throwable {
        ByteArrayOutputStream out = new ByteArrayOutputStream(64 * 1024);
        byte[] buf = new byte[16 * 1024];
        int n;
        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        return new String(out.toByteArray(), "UTF-8");
    }
}
