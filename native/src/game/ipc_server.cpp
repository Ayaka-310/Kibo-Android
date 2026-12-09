// 游戏进程侧 IPC 服务：抽象 Unix socket "kibo.<包名>"（Java LocalSocket ABSTRACT），
// JSON 行协议（每条命令一行，响应一行）：
//   {"cmd":"ping"}   -> {"ok":true,"pid":..,"pkg":..,"il2cppBase":"0x..","il2cppSize":"0x.."}
//   {"cmd":"status"} -> {"ok":true,...,"hooks":N,"uptimeMs":..,"ready":bool}
//   {"cmd":"action","id":"world.teleport"} -> 按钮动作（features::ApplyAction）
//   {"cmd":"hooktest"} -> 跑一次 hook 后端自检（kibo::hooktest，返回单行 JSON 报告）
//   {"cmd":"lua","code":"return 1+2"} -> 在游戏 Lua 线程执行，{"ok":true,"result":"3"}
#include "ipc_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "game.hpp"
#include "hooktest/hooktest.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "kibo/lua.hpp"
#include "json.hpp"
#include "log.hpp"

namespace kibo {
namespace game {
namespace {

constexpr size_t kMaxLine = 64 * 1024;

std::atomic<bool> g_running{false};
std::atomic<int> g_listen_fd{-1};
std::atomic<int> g_tcp_fd{-1};
std::string g_sock_name;

// 未接住的控件 id：30s 内只记一次、且不再反复调 ApplySet（features 内部会 LOGW，避免刷屏）。
constexpr uint64_t kRejectTtlMs = 30000;
std::mutex g_reject_mu;
std::map<std::string, uint64_t> g_rejected;

uint64_t MonoMs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

bool RejectRecently(const std::string& id, uint64_t ttl_ms) {
  std::lock_guard<std::mutex> lk(g_reject_mu);
  auto it = g_rejected.find(id);
  if (it == g_rejected.end()) return false;
  if (MonoMs() - it->second < ttl_ms) return true;
  g_rejected.erase(it);
  return false;
}

void MarkRejected(const std::string& id) {
  std::lock_guard<std::mutex> lk(g_reject_mu);
  if (g_rejected.size() > 256) g_rejected.clear();
  g_rejected[id] = MonoMs();
}

bool SendAll(int fd, const std::string& s) {
  const char* p = s.data();
  size_t left = s.size();
  while (left > 0) {
    ssize_t n = send(fd, p, left, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    p += n;
    left -= static_cast<size_t>(n);
  }
  return true;
}

// 一条命令 -> 一行响应 JSON（不含换行）。
std::string CommandToJson(const std::string& line) {
  kibo::json::Value v;
  std::string err;
  if (!kibo::json::Parse(line, &v, &err) || !v.isObject()) {
    return "{\"ok\":false,\"error\":\"bad json\"}";
  }
  const std::string cmd = v.GetStr("cmd");
  if (cmd == "ping") {
    uint64_t base = 0, size = 0;
    std::string path;
    LibInfo(&base, &size, &path);
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"pid\":%d,\"pkg\":\"%s\",\"il2cppBase\":\"0x%llx\","
             "\"il2cppSize\":\"0x%llx\"}",
             static_cast<int>(getpid()), kibo::json::Escape(PackageName()).c_str(),
             static_cast<unsigned long long>(base), static_cast<unsigned long long>(size));
    return std::string(buf);
  }
  if (cmd == "status") {
    return BuildStatusJson();
  }
  if (cmd == "set" || cmd == "setText") {
    const std::string id = v.GetStr("id");
    if (id.empty()) return "{\"ok\":false,\"error\":\"missing id\"}";
    const std::string fail = std::string("{\"ok\":false,\"id\":\"") +
                             kibo::json::Escape(id) + "\",\"error\":\"unsupported\"}";
    // 同一个未接住的 id 30s 内直接静默拒绝：不反复进 features、不刷 logcat。
    if (RejectRecently(id, kRejectTtlMs)) return fail;
    bool ok = false;
    if (cmd == "set") {
      const double value = v.GetNum("value", 0.0);
      ok = kibo::features::ApplySet(id.c_str(), value);
    } else {
      const std::string text = v.GetStr("text");
      ok = kibo::features::ApplySetText(id.c_str(), text.c_str());
    }
    if (!ok) {
      MarkRejected(id);
      LOGW("[Kibo] ipc %s: control id not handled: %s (suppressed 30s)", cmd.c_str(), id.c_str());
      return fail;
    }
    return std::string("{\"ok\":true,\"id\":\"") + kibo::json::Escape(id) + "\"}";
  }
  if (cmd == "action") {
    const std::string id = v.GetStr("id");
    if (id.empty()) return "{\"ok\":false,\"error\":\"missing id\"}";
    const std::string fail = std::string("{\"ok\":false,\"id\":\"") +
                             kibo::json::Escape(id) + "\",\"error\":\"unsupported\"}";
    // 按钮动作在"还没进对局/没读到坐标"时会失败：5s 内不重复调 ApplyAction，避免点一次刷一行 log。
    constexpr uint64_t kActionRejectTtlMs = 5000;
    if (RejectRecently(id, kActionRejectTtlMs)) return fail;
    const bool ok = kibo::features::ApplyAction(id.c_str());
    if (!ok) {
      MarkRejected(id);
      LOGW("[Kibo] ipc action: control id not handled: %s (suppressed 5s)", id.c_str());
      return fail;
    }
    return std::string("{\"ok\":true,\"id\":\"") + kibo::json::Escape(id) + "\"}";
  }
  if (cmd == "api_probe") {
    // il2cpp API 解析自检：符号命中数 / domain / attached / 样例类·方法·字段解析
    return std::string(kibo_api_probe_json());
  }
  if (cmd == "avail") {
    return std::string("{\"ok\":true,\"ids\":") + AvailableJsonSafe() + "}";
  }
  if (cmd == "hooktest") {
    // ShadowHook 后端的完整自检（入口/中间地址/libc/批量卸载），返回单行 JSON；
    // 同一条命令的详细报告也会打在 logcat tag=Kibo（"hooktest OK: {...}"）。
    return kibo::hooktest::HandleIpcCommand(line);
  }
  if (cmd == "lua") {
    // 游戏 Lua 线程执行（内部自动 Start + 等 libxlua + 排队 + 默认 4s 超时），不会抛异常。
    return kibo::lua::RunIpcJson(v.GetStr("code"));
  }
  if (cmd.empty()) return "{\"ok\":false,\"error\":\"missing cmd\"}";
  return "{\"ok\":false,\"error\":\"unknown cmd:" + kibo::json::Escape(cmd) + "\"}";
}

void ServeClient(int fd) {
  std::string buf;
  char tmp[1024];
  while (g_running.load()) {
    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    buf.append(tmp, static_cast<size_t>(n));
    if (buf.size() > kMaxLine) {
      LOGW("[Kibo] ipc line too long, dropping client");
      break;
    }
    bool broken = false;
    for (;;) {
      size_t pos = buf.find('\n');
      if (pos == std::string::npos) break;
      std::string line = buf.substr(0, pos);
      buf.erase(0, pos + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      if (!SendAll(fd, CommandToJson(line) + "\n")) {
        broken = true;
        break;
      }
    }
    if (broken) break;
  }
  close(fd);
  LOGD("[Kibo] ipc client disconnected");
}

void AcceptLoop(int lfd) {
  while (g_running.load()) {
    int c = accept(lfd, nullptr, nullptr);
    if (c < 0) {
      if (errno == EINTR) continue;
      if (!g_running.load()) break;
      LOGW("[Kibo] ipc accept failed: %s", strerror(errno));
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    LOGI("[Kibo] ipc client connected");
    std::thread(ServeClient, c).detach();
  }
}

}  // namespace

bool StartIpc(const std::string& pkg, std::string* err) {
  if (g_running.load()) return true;
  const std::string name = "kibo." + pkg;
  if (name.size() + 1 > sizeof(sockaddr_un::sun_path)) {
    if (err) *err = "socket name too long: " + name;
    return false;
  }
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    if (err) *err = std::string("socket: ") + strerror(errno);
    return false;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  addr.sun_path[0] = '\0';  // 抽象命名空间
  memcpy(addr.sun_path + 1, name.data(), name.size());
  const socklen_t len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
    if (err) *err = std::string("bind @") + name + ": " + strerror(errno);
    close(fd);
    return false;
  }
  if (listen(fd, 4) != 0) {
    if (err) *err = std::string("listen: ") + strerror(errno);
    close(fd);
    return false;
  }
  g_sock_name = name;
  g_listen_fd = fd;
  g_running = true;
  std::thread(AcceptLoop, fd).detach();
  LOGI("[Kibo] ipc listening @%s (abstract)", name.c_str());
  // 备用通道：TCP 127.0.0.1。跨 App 的抽象 Unix socket 会被 SELinux connectto 拒绝
  // （untrusted_app_29 -> untrusted_app_32），TCP 回环不受这条策略影响。
  for (int port = 39271; port <= 39290; ++port) {
    const int tfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (tfd < 0) break;
    const int one = 1;
    setsockopt(tfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(tfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(tfd, 4) != 0) {
      close(tfd);
      continue;
    }
    g_tcp_fd.store(tfd);
    std::thread(AcceptLoop, tfd).detach();
    LOGI("[Kibo] ipc listening tcp 127.0.0.1:%d", port);
    break;
  }
  return true;
}

void StopIpc() {
  g_running = false;
  const int fd = g_listen_fd.exchange(-1);
  if (fd >= 0) shutdown(fd, SHUT_RDWR);
}

}  // namespace game
}  // namespace kibo
