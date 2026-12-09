#include "json.hpp"

#include <cctype>
#include <cstdlib>
#include <cstdio>

namespace kibo {
namespace json {
namespace {

struct Parser {
  const std::string& s;
  size_t i = 0;

  explicit Parser(const std::string& text) : s(text) {}

  void Skip() {
    while (i < s.size()) {
      char c = s[i];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++i;
      } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
        while (i < s.size() && s[i] != '\n') ++i;
      } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
        i += 2;
        while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) ++i;
        i = (i + 1 < s.size()) ? i + 2 : s.size();
      } else {
        break;
      }
    }
  }

  bool Fail(std::string* err, const char* what) {
    if (err) {
      char buf[128];
      snprintf(buf, sizeof(buf), "%s at byte %zu", what, i);
      *err = buf;
    }
    return false;
  }

  bool ParseValue(Value* v, std::string* err) {
    Skip();
    if (i >= s.size()) return Fail(err, "unexpected end");
    char c = s[i];
    if (c == '{') return ParseObject(v, err);
    if (c == '[') return ParseArray(v, err);
    if (c == '"') {
      v->type = Value::STR;
      return ParseString(&v->str, err);
    }
    if (c == 't') {
      if (s.compare(i, 4, "true") != 0) return Fail(err, "bad literal");
      i += 4; v->type = Value::BOOL; v->b = true; return true;
    }
    if (c == 'f') {
      if (s.compare(i, 5, "false") != 0) return Fail(err, "bad literal");
      i += 5; v->type = Value::BOOL; v->b = false; return true;
    }
    if (c == 'n') {
      if (s.compare(i, 4, "null") != 0) return Fail(err, "bad literal");
      i += 4; v->type = Value::NUL; return true;
    }
    return ParseNumber(v, err);
  }

  bool ParseNumber(Value* v, std::string* err) {
    size_t start = i;
    while (i < s.size() && (isdigit(static_cast<unsigned char>(s[i])) || s[i] == '-' || s[i] == '+' ||
                            s[i] == '.' || s[i] == 'e' || s[i] == 'E')) {
      ++i;
    }
    if (start == i) return Fail(err, "bad number");
    v->type = Value::NUM;
    v->num = strtod(s.c_str() + start, nullptr);
    return true;
  }

  bool ParseString(std::string* out, std::string* err) {
    if (s[i] != '"') return Fail(err, "expect string");
    ++i;
    out->clear();
    while (i < s.size()) {
      char c = s[i++];
      if (c == '"') return true;
      if (c != '\\') { out->push_back(c); continue; }
      if (i >= s.size()) return Fail(err, "bad escape");
      char e = s[i++];
      switch (e) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          if (i + 4 > s.size()) return Fail(err, "bad \\u");
          unsigned cp = static_cast<unsigned>(strtoul(s.substr(i, 4).c_str(), nullptr, 16));
          i += 4;
          // UTF-16 代理对
          if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
            unsigned lo = static_cast<unsigned>(strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16));
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              i += 6;
            }
          }
          AppendUtf8(out, cp);
          break;
        }
        default: return Fail(err, "unknown escape");
      }
    }
    return Fail(err, "unterminated string");
  }

  static void AppendUtf8(std::string* out, unsigned cp) {
    if (cp < 0x80) {
      out->push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  bool ParseArray(Value* v, std::string* err) {
    ++i;  // [
    v->type = Value::ARR;
    Skip();
    if (i < s.size() && s[i] == ']') { ++i; return true; }
    while (true) {
      Value item;
      if (!ParseValue(&item, err)) return false;
      v->arr.push_back(std::move(item));
      Skip();
      if (i < s.size() && s[i] == ',') { ++i; continue; }
      if (i < s.size() && s[i] == ']') { ++i; return true; }
      return Fail(err, "expect , or ]");
    }
  }

  bool ParseObject(Value* v, std::string* err) {
    ++i;  // {
    v->type = Value::OBJ;
    Skip();
    if (i < s.size() && s[i] == '}') { ++i; return true; }
    while (true) {
      Skip();
      std::string key;
      if (!ParseString(&key, err)) return false;
      Skip();
      if (i >= s.size() || s[i] != ':') return Fail(err, "expect :");
      ++i;
      Value item;
      if (!ParseValue(&item, err)) return false;
      v->obj[key] = std::move(item);
      Skip();
      if (i < s.size() && s[i] == ',') { ++i; continue; }
      if (i < s.size() && s[i] == '}') { ++i; return true; }
      return Fail(err, "expect , or }");
    }
  }
};

}  // namespace

const Value* Value::Get(const std::string& key) const {
  if (type != OBJ) return nullptr;
  auto it = obj.find(key);
  return it == obj.end() ? nullptr : &it->second;
}

std::string Value::GetStr(const std::string& key, const std::string& def) const {
  const Value* v = Get(key);
  return (v && v->type == STR) ? v->str : def;
}

double Value::GetNum(const std::string& key, double def) const {
  const Value* v = Get(key);
  return (v && v->type == NUM) ? v->num : def;
}

bool Value::GetBool(const std::string& key, bool def) const {
  const Value* v = Get(key);
  return (v && v->type == BOOL) ? v->b : def;
}

std::string Value::AsString() const {
  switch (type) {
    case STR: return str;
    case NUM: {
      char b[64];
      if (num == static_cast<double>(static_cast<long long>(num))) {
        snprintf(b, sizeof(b), "%lld", static_cast<long long>(num));
      } else {
        snprintf(b, sizeof(b), "%g", num);
      }
      return b;
    }
    case BOOL: return b ? "true" : "false";
    case NUL: return "null";
    default: return "";
  }
}

bool Parse(const std::string& text, Value* out, std::string* err) {
  Parser p(text);
  if (!p.ParseValue(out, err)) return false;
  p.Skip();
  if (p.i != text.size()) return p.Fail(err, "trailing chars");
  return true;
}

std::string Escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char b[8];
          snprintf(b, sizeof(b), "\\u%04x", c);
          out += b;
        } else {
          out.push_back(c);
        }
    }
  }
  return out;
}

}  // namespace json
}  // namespace kibo
