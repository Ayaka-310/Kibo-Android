package com.kibo.module;

import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * 抽象 Unix socket + JSON 行协议，双向：
 * - 客户端发一行 JSON: {"cmd":"page","index":2}
 * - 服务端回一行 JSON: {"ok":true,...}
 * - 状态变化时主动广播: {"event":"page","index":2}
 * socket 名：kibo.&lt;包名&gt;（抽象命名空间，无文件），同时写到 files/ipc.name 方便排查。
 */
public final class IpcServer {
    private final Context ctx;
    private final List<Client> clients = new ArrayList<Client>();
    private LocalServerSocket server;
    private Thread acceptThread;
    private volatile boolean running = false;

    public IpcServer(Context ctx) {
        this.ctx = ctx;
    }

    public String socketName() {
        return "kibo." + ctx.getPackageName();
    }

    public synchronized void start() {
        if (running) return;
        try {
            LocalSocketAddress addr =
                    new LocalSocketAddress(socketName(), LocalSocketAddress.Namespace.ABSTRACT);
            server = new LocalServerSocket(addr);
            running = true;
        } catch (Throwable t) {
            KiboLog.e("IPC 监听失败: " + t);
            return;
        }
        writeSocketNameFile();
        acceptThread = new Thread(new Runnable() {
            @Override
            public void run() {
                acceptLoop();
            }
        }, "kibo-ipc");
        acceptThread.start();
        KiboLog.i("IPC 已监听: " + socketName());
    }

    public synchronized void stop() {
        running = false;
        try {
            if (server != null) server.close();
        } catch (Throwable ignored) {
        }
        server = null;
        synchronized (clients) {
            for (Client c : clients) c.close();
            clients.clear();
        }
    }

    private void acceptLoop() {
        while (running) {
            LocalSocket socket = null;
            try {
                socket = server.accept();
            } catch (Throwable t) {
                if (running) KiboLog.w("IPC accept 结束: " + t);
                break;
            }
            Client client = new Client(socket);
            synchronized (clients) {
                clients.add(client);
            }
            client.start();
            KiboLog.i("IPC 客户端接入，当前 " + clients.size() + " 个");
        }
    }

    public void broadcast(String line) {
        synchronized (clients) {
            for (Client c : clients) c.send(line);
        }
    }

    /** 命令分发：本进程能处理的直接处理，菜单相关转 native。 */
    private String handleLine(String line) {
        Object parsed = Json.parse(line);
        if (!(parsed instanceof Map)) {
            return "{\"ok\":false,\"error\":\"bad json\"}";
        }
        Map<?, ?> obj = (Map<?, ?>) parsed;
        String cmd = str(obj.get("cmd"));
        if (cmd == null) return "{\"ok\":false,\"error\":\"missing cmd\"}";

        if ("ping".equals(cmd)) {
            Map<String, Object> m = new LinkedHashMap<String, Object>();
            m.put("ok", Boolean.TRUE);
            m.put("pong", Boolean.TRUE);
            m.put("socket", socketName());
            m.put("ts", Long.valueOf(System.currentTimeMillis()));
            return Json.dump(m);
        }
        if ("selftest".equals(cmd)) {
            Map<String, Object> m = new LinkedHashMap<String, Object>();
            m.put("ok", Boolean.TRUE);
            m.put("native", Json.parse(NativeBridge.nativeSelfTest()));
            m.put("version", NativeBridge.nativeVersion());
            return Json.dump(m);
        }
        if ("socket".equals(cmd)) {
            Map<String, Object> m = new LinkedHashMap<String, Object>();
            m.put("ok", Boolean.TRUE);
            m.put("socket", socketName());
            return Json.dump(m);
        }
        if ("status".equals(cmd)) {
            Map<String, Object> m = new LinkedHashMap<String, Object>();
            m.put("ok", Boolean.TRUE);
            m.put("menu", Json.parse(NativeBridge.nativeStatus()));
            return Json.dump(m);
        }
        if (!NativeBridge.isLoaded()) {
            return "{\"ok\":false,\"error\":\"native not loaded\"}";
        }
        String reply = NativeBridge.nativeCommand(line);
        if (reply == null) return "{\"ok\":false,\"error\":\"native error\"}";
        // 页面变化广播给其它客户端（双向）
        if ("page".equals(cmd) || "tab".equals(cmd) || "toggle".equals(cmd)) {
            broadcast("{\"event\":\"state\",\"menu\":" + NativeBridge.nativeStatus() + "}");
        }
        return reply;
    }

    private static String str(Object o) {
        return o == null ? null : String.valueOf(o);
    }

    private void writeSocketNameFile() {
        try {
            File dir = ctx.getExternalFilesDir(null);
            if (dir == null) return;
            File f = new File(dir, "ipc.name");
            FileOutputStream out = new FileOutputStream(f);
            try {
                out.write((socketName() + "\n").getBytes("UTF-8"));
            } finally {
                out.close();
            }
        } catch (Throwable ignored) {
        }
    }

    private final class Client {
        private final LocalSocket socket;
        private Writer writer;
        private Thread thread;

        Client(LocalSocket socket) {
            this.socket = socket;
        }

        void start() {
            try {
                socket.setSoTimeout(0);
                writer = new OutputStreamWriter(socket.getOutputStream(), "UTF-8");
            } catch (Throwable t) {
                KiboLog.w("IPC client 初始化失败: " + t);
            }
            thread = new Thread(new Runnable() {
                @Override
                public void run() {
                    readLoop();
                }
            }, "kibo-ipc-client");
            thread.start();
        }

        private void readLoop() {
            try {
                BufferedReader reader =
                        new BufferedReader(new InputStreamReader(socket.getInputStream(), "UTF-8"));
                String line;
                while ((line = reader.readLine()) != null) {
                    line = line.trim();
                    if (line.isEmpty()) continue;
                    String reply;
                    try {
                        reply = handleLine(line);
                    } catch (Throwable t) {
                        reply = "{\"ok\":false,\"error\":\"handler error\"}";
                        KiboLog.w("IPC 处理异常: " + t);
                    }
                    send(reply);
                }
            } catch (Throwable t) {
                // 客户端断开
            } finally {
                close();
                synchronized (clients) {
                    clients.remove(this);
                }
            }
        }

        synchronized void send(String line) {
            if (writer == null) return;
            try {
                writer.write(line);
                writer.write("\n");
                writer.flush();
            } catch (Throwable t) {
                close();
            }
        }

        synchronized void close() {
            try {
                socket.close();
            } catch (Throwable ignored) {
            }
        }
    }
}
