package com.kibo.overlay;

import android.content.Context;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.concurrent.ConcurrentLinkedQueue;

/**
 * 悬浮窗进程（模块 App）→ 游戏进程的 IPC 客户端。
 * 传输：抽象 Unix socket "kibo.&lt;包名&gt;"（游戏侧由 native/src/game/ipc_server.cpp accept），
 * 协议：JSON 行。
 *
 * 本类对外提供：
 *   - 连接状态（statusText()，给顶栏/页脚显示「已连接/未连接」）；
 *   - 游戏侧 status 里的 names / il2cppBase / features（已接入控件 id）缓存与 UI 线程回调；
 *   - 线程安全的发送队列：sendCommand(json) / sendSet / sendSetText 可从任意线程调用，
 *     连接线程每 200ms flush 一次（轮询 status 每 2s 一次）。
 * 连不上只 warning + 2s 重连：不阻塞主线程、不影响悬浮窗、断开不崩。
 */
final class KiboSocketClient {

    interface Listener {
        void onState(boolean connected, String detail);

        /** 游戏侧 names/features 变化（可能来自后台线程，调用方需自己切主线程）。 */
        void onData(boolean namesReady, String[] available);

        /** 游戏侧回传的坐标（读取坐标/传送后），供菜单更新 X/Y/Z 滑块。 */
        void onPosition(double x, double y, double z);

        /** 动态下拉选项（宿舍换装）：raw = "hero:item|item;…" */
        void onComboOptions(String id, int hero, String raw);
    }

    private static final String TAG = "Kibo";
    private static final String[] TARGETS = {
            "com.manjuu.promilia",
            "com.manjuu.promilia.bilibili",
            "com.jimi.azurpromilia",
    };
    private static final int CONNECT_RETRY_MS = 2000;
    private static final int FLUSH_MS = 200;
    private static final int STATUS_EVERY_TICKS = 10;  // 200ms * 10 = 2s 一次 status
    private static final int SO_TIMEOUT_MS = 3000;
    private static final int MAX_LINE = 64 * 1024;
    private static final int MAX_BATCH = 32;

    private static volatile boolean sConnected = false;
    private static volatile int sPid = -1;
    private static volatile String sDetail = "未连接";
    private static volatile boolean sNamesReady = false;
    private static volatile String[] sAvailable = new String[0];
    private static volatile boolean sTickOnBg = false;

    public static boolean isConnected() {
        return sConnected;
    }

    public static int pid() {
        return sPid;
    }

    /** 给悬浮窗/Activity 显示用的一行状态。 */
    public static String statusText() {
        return sDetail;
    }

    public static boolean namesReady() {
        return sNamesReady;
    }

    public static boolean tickOnBg() {
        return sTickOnBg;
    }

    /** 游戏侧已注册且当前可用的控件 id（拷贝，可跨线程读）。 */
    public static String[] availableIds() {
        String[] v = sAvailable;
        return v == null ? new String[0] : v.clone();
    }

    public static String availableCsv() {
        String[] v = sAvailable;
        if (v == null || v.length == 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < v.length; i++) {
            if (i > 0) sb.append(',');
            sb.append(v[i]);
        }
        return sb.toString();
    }

    private final ConcurrentLinkedQueue<String> outbox =
            new ConcurrentLinkedQueue<String>();
    private volatile boolean running;
    private Thread thread;
    private volatile Listener listener;

    void start(Context ctx, Listener l) {
        listener = l;
        if (running) {
            notifyState();
            notifyData();
            return;
        }
        running = true;
        thread = new Thread(new Runnable() {
            @Override
            public void run() {
                loop();
            }
        }, "kibo-ipc");
        thread.setDaemon(true);
        thread.start();
    }

    void stop() {
        running = false;
        Thread t = thread;
        thread = null;
        if (t != null) {
            t.interrupt();
        }
        outbox.clear();
        setState(false, "未连接");
        sNamesReady = false;
        sAvailable = new String[0];
    }

    // ------------------------------------------------------------ 对外发送（任意线程）
    /**
     * 把一条 JSON 命令排进发送队列（连接线程每 200ms flush 一批）；未连接时命令保留到重连后。
     * 例：{"cmd":"set","id":"movement.fpsUnlock","value":1}
     */
    public void sendCommand(String json) {
        if (json == null) {
            return;
        }
        String line = json.trim();
        if (line.length() == 0) {
            return;
        }
        if (line.indexOf('\n') >= 0 || line.indexOf('\r') >= 0) {
            line = line.replace('\n', ' ').replace('\r', ' ');
        }
        outbox.offer(line);
    }

    public void sendSet(String id, double value) {
        if (id == null || id.length() == 0) {
            return;
        }
        double v = value;
        if (Double.isNaN(v) || Double.isInfinite(v)) {
            v = 0;
        }
        final String num = (v == Math.rint(v) && Math.abs(v) < 1e15)
                ? String.valueOf((long) v)
                : String.valueOf(v);
        sendCommand("{\"cmd\":\"set\",\"id\":\"" + jsonEscape(id) + "\",\"value\":" + num + "}");
    }

    public void sendSetText(String id, String text) {
        if (id == null || id.length() == 0) {
            return;
        }
        sendCommand("{\"cmd\":\"setText\",\"id\":\"" + jsonEscape(id) + "\",\"text\":\""
                + jsonEscape(text == null ? "" : text) + "\"}");
    }

    // ------------------------------------------------------------ 连接循环
    private void loop() {
        boolean warned = false;
        while (running) {
            Connection c = connectAny();
            if (c == null) {
                if (!warned) {
                    Log.w(TAG, "[ipc] 未连接游戏进程（仅 warning，悬浮窗继续可用）");
                    warned = true;
                }
                setState(false, "未连接");
                sleep(CONNECT_RETRY_MS);
                continue;
            }
            warned = false;
            try {
                c.send("{\"cmd\":\"ping\"}");
                updateState(c.readJson());
                flush(c);
                int ticks = 0;
                while (running) {
                    if (!sleep(FLUSH_MS)) {
                        break;
                    }
                    flush(c);  // 200ms 内把悬浮窗菜单变更发出去
                    if (++ticks % STATUS_EVERY_TICKS == 0) {
                        c.send("{\"cmd\":\"status\"}");
                        updateState(c.readJson());
                    }
                }
            } catch (Throwable t) {
                if (running) {
                    Log.w(TAG, "[ipc] 连接断开: " + t.getMessage());
                }
            } finally {
                c.close();
                setState(false, "未连接");
            }
        }
    }

    /** 三条抽象 socket 轮流试连（不知道当前跑的是哪个服）；都失败返回 null（没游戏时是常态）。 */
    /** 优先 TCP 回环（不触发跨 App unix socket 的 SELinux 检查），失败再退回抽象 unix socket。 */
    private static final int TCP_PORT_FIRST = 39271;
    private static final int TCP_PORT_LAST = 39290;

    private Connection connectTcp(String pkg) {
        for (int port = TCP_PORT_FIRST; port <= TCP_PORT_LAST; ++port) {
            java.net.Socket s = null;
            try {
                s = new java.net.Socket();
                s.connect(new java.net.InetSocketAddress("127.0.0.1", port), 300);
                s.setSoTimeout(SO_TIMEOUT_MS);
                Connection c = new Connection(pkg, s);
                // 握手校验：端口可能被别的程序占用，确认对面确实是这个游戏进程
                c.send("{\"cmd\":\"ping\"}");
                JSONObject resp = c.readJson();
                if (resp != null && resp.optBoolean("ok", false)
                        && pkg.equals(resp.optString("pkg", ""))) {
                    return c;
                }
                c.close();
            } catch (Throwable t) {
                try {
                    if (s != null) s.close();
                } catch (Throwable ignored) {
                }
            }
        }
        return null;
    }

    private Connection connectAny() {
        for (String pkg : TARGETS) {
            Connection c = connectTcp(pkg);
            if (c != null) return c;
        }
        for (String pkg : TARGETS) {
            LocalSocket s = new LocalSocket();
            try {
                s.connect(new LocalSocketAddress("kibo." + pkg,
                        LocalSocketAddress.Namespace.ABSTRACT));
                s.setSoTimeout(SO_TIMEOUT_MS);
                return new Connection(pkg, s);
            } catch (Throwable t) {
                try {
                    s.close();
                } catch (Throwable ignored) {
                }
            }
        }
        return null;
    }

    /** 发队列里的命令；发失败的那条重新入队（重连后再试），不丢用户操作。 */
    private void flush(Connection c) throws IOException {
        for (int i = 0; i < MAX_BATCH; i++) {
            String line = outbox.poll();
            if (line == null) {
                return;
            }
            try {
                c.send(line);
                JSONObject resp = c.readJson();
                if (resp == null || !resp.optBoolean("ok", false)) {
                    Log.w(TAG, "[ipc] command rejected: " + line);
                }
            } catch (IOException e) {
                outbox.offer(line);
                throw e;
            }
        }
    }

    private void updateState(JSONObject o) {
        if (o == null) {
            return;
        }
        if (!o.optBoolean("ok", false)) {
            setState(false, "连接异常");
            return;
        }
        final String pkg = o.optString("pkg", "");
        final int pid = o.optInt("pid", -1);
        if (pid > 0) {
            sPid = pid;
        }
        final String base = o.optString("il2cppBase", "");
        final int hooks = o.optInt("hooks", -1);
        final boolean names = o.optBoolean("names", false);
        final boolean tickOnBg = o.optBoolean("tickOnBg", false);

        // 宿舍换装下拉：游戏侧给出 hero:item|item;…，这里转成悬浮窗菜单用的 "itemId|标签;…"
        if (o.has("selOpts")) {
            final String opts = o.optString("selOpts", "");
            final int hero = o.optInt("selHero", 0);
            Listener l = listener;
            if (l != null && opts.length() > 0) {
                try {
                    l.onComboOptions("world.selections", hero, opts);
                } catch (Throwable t) {
                    Log.w(TAG, "[ipc] combo listener error: " + t);
                }
            }
        }

        // 坐标回传：菜单 X/Y/Z 滑块在悬浮窗进程，游戏侧读到的坐标通过 status 带过来
        if (o.has("posX") && o.has("posY") && o.has("posZ")) {
            final double px = o.optDouble("posX", Double.NaN);
            final double py = o.optDouble("posY", Double.NaN);
            final double pz = o.optDouble("posZ", Double.NaN);
            if (!Double.isNaN(px) && !Double.isNaN(py) && !Double.isNaN(pz)) {
                Listener l = listener;
                if (l != null) {
                    try {
                        l.onPosition(px, py, pz);
                    } catch (Throwable t) {
                        Log.w(TAG, "[ipc] position listener error: " + t);
                    }
                }
            }
        }

        String[] ids = parseIds(o.optJSONArray("features"));
        final boolean dataChanged = names != sNamesReady || !Arrays.equals(ids, sAvailable);
        sNamesReady = names;
        sTickOnBg = tickOnBg;
        if (dataChanged) {
            sAvailable = ids;
            notifyData();
        }

        StringBuilder sb = new StringBuilder("已连接");
        if (pkg.length() > 0) {
            sb.append(" · ").append(pkg);
        }
        if (pid > 0) {
            sb.append(" · pid ").append(pid);
        }
        if (base.length() > 0) {
            sb.append(" · il2cpp ").append(base);
        }
        if (hooks >= 0) {
            sb.append(" · hooks ").append(hooks);
        }
        if (names) {
            sb.append(" · 表就绪");
        }
        if (ids.length > 0) {
            sb.append(" · ").append(ids.length).append(" 项已接入");
        }
        if (tickOnBg) {
            sb.append(" · bgTick");
        }
        setState(true, sb.toString());
    }

    private static String[] parseIds(JSONArray arr) {
        if (arr == null) {
            return new String[0];
        }
        ArrayList<String> list = new ArrayList<String>();
        for (int i = 0; i < arr.length(); i++) {
            String s = arr.optString(i, "");
            if (s.length() > 0) {
                list.add(s);
            }
        }
        return list.toArray(new String[list.size()]);
    }

    private void setState(boolean connected, String detail) {
        if (connected == sConnected && detail.equals(sDetail)) {
            return;
        }
        sConnected = connected;
        sDetail = detail;
        notifyState();
    }

    private void notifyState() {
        Listener l = listener;
        if (l == null) {
            return;
        }
        try {
            l.onState(sConnected, sDetail);
        } catch (Throwable t) {
            Log.w(TAG, "[ipc] listener error: " + t);
        }
    }

    private void notifyData() {
        Listener l = listener;
        if (l == null) {
            return;
        }
        try {
            l.onData(sNamesReady, availableIds());
        } catch (Throwable t) {
            Log.w(TAG, "[ipc] data listener error: " + t);
        }
    }

    private boolean sleep(long ms) {
        final long end = System.currentTimeMillis() + ms;
        while (running) {
            long left = end - System.currentTimeMillis();
            if (left <= 0) {
                return true;
            }
            try {
                Thread.sleep(Math.min(left, 50));
            } catch (InterruptedException e) {
                return false;
            }
        }
        return false;
    }

    private static String jsonEscape(String s) {
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"':
                    sb.append("\\\"");
                    break;
                case '\\':
                    sb.append("\\\\");
                    break;
                case '\n':
                    sb.append("\\n");
                    break;
                case '\r':
                    sb.append("\\r");
                    break;
                case '\t':
                    sb.append("\\t");
                    break;
                default:
                    if (c < 0x20) {
                        sb.append(String.format(java.util.Locale.US, "\\u%04x", (int) c));
                    } else {
                        sb.append(c);
                    }
            }
        }
        return sb.toString();
    }

    // ------------------------------------------------------------ 单条连接
    private static final class Connection {
        final LocalSocket socket;
        final InputStream in;
        final OutputStream out;
        final java.net.Socket tcpSocket;

        Connection(String pkg, LocalSocket socket) throws IOException {
            this.socket = socket;
            this.tcpSocket = null;
            this.in = new BufferedInputStream(socket.getInputStream());
            this.out = socket.getOutputStream();
        }

        Connection(String pkg, java.net.Socket socket) throws IOException {
            this.socket = null;
            this.tcpSocket = socket;
            this.in = new BufferedInputStream(socket.getInputStream());
            this.out = socket.getOutputStream();
        }

        void send(String line) throws IOException {
            out.write((line + "\n").getBytes("UTF-8"));
            out.flush();
        }

        JSONObject readJson() throws IOException {
            String line = readLine();
            if (line == null) {
                throw new IOException("eof");
            }
            try {
                return new JSONObject(line);
            } catch (Throwable t) {
                throw new IOException("bad json: " + t.getMessage());
            }
        }

        String readLine() throws IOException {
            StringBuilder sb = new StringBuilder();
            while (true) {
                int c = in.read();
                if (c < 0) {
                    return sb.length() == 0 ? null : sb.toString();
                }
                if (c == '\n') {
                    return sb.toString();
                }
                if (c != '\r') {
                    sb.append((char) c);
                }
                if (sb.length() > MAX_LINE) {
                    throw new IOException("line too long");
                }
            }
        }

        void close() {
            try {
                if (socket != null) socket.close();
            } catch (Throwable ignored) {
            }
            try {
                if (tcpSocket != null) tcpSocket.close();
            } catch (Throwable ignored) {
            }
        }
    }
}
