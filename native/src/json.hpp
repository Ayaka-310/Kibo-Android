// 极简 JSON（只够 menu.json / IPC 用，无第三方依赖）
#pragma once

#include <map>
#include <string>
#include <vector>

namespace kibo {
namespace json {

struct Value;

using Array = std::vector<Value>;
using Object = std::map<std::string, Value>;

struct Value {
  enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
  bool b = false;
  double num = 0;
  std::string str;
  Array arr;
  Object obj;

  bool isNull() const { return type == NUL; }
  bool isObject() const { return type == OBJ; }
  bool isArray() const { return type == ARR; }
  bool isString() const { return type == STR; }
  bool isNumber() const { return type == NUM; }
  bool isBool() const { return type == BOOL; }

  const Value* Get(const std::string& key) const;
  std::string GetStr(const std::string& key, const std::string& def = "") const;
  double GetNum(const std::string& key, double def = 0) const;
  bool GetBool(const std::string& key, bool def = false) const;

  std::string AsString() const;  // 数值/布尔/字符串转字符串
};

// 解析失败返回 false，err 给出行号附近信息。
bool Parse(const std::string& text, Value* out, std::string* err);

// 生成用于日志/状态的小 JSON
std::string Escape(const std::string& s);

}  // namespace json
}  // namespace kibo
