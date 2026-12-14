#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace logc {

const JsonValue *JsonValue::find(const std::string &key) const {
  if (type != Type::kObject) return nullptr;
  for (const auto &kv : obj)
    if (kv.first == key) return &kv.second;
  return nullptr;
}

std::string JsonValue::asString(const std::string &def) const {
  return type == Type::kString ? str : def;
}
double JsonValue::asNumber(double def) const {
  return type == Type::kNumber ? number : def;
}
bool JsonValue::asBool(bool def) const {
  return type == Type::kBool ? boolean : def;
}

void JsonValue::set(const std::string &key, JsonValue v) {
  for (auto &kv : obj)
    if (kv.first == key) {
      kv.second = std::move(v);
      return;
    }
  obj.emplace_back(key, std::move(v));
}
void JsonValue::push(JsonValue v) { arr.push_back(std::move(v)); }

std::string jsonEscape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

std::string JsonValue::dump() const {
  switch (type) {
    case Type::kNull: return "null";
    case Type::kBool: return boolean ? "true" : "false";
    case Type::kNumber: {
      // 整数值（|v| < 2^53）按整数输出：JSON-RPC id 回显不变成 1.0。
      if (std::isfinite(number) && number == std::floor(number) &&
          std::fabs(number) < 9007199254740992.0) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(number));
        return buf;
      }
      char buf[40];
      std::snprintf(buf, sizeof buf, "%.17g", number);
      return buf;
    }
    case Type::kString: return "\"" + jsonEscape(str) + "\"";
    case Type::kArray: {
      std::string out = "[";
      for (size_t i = 0; i < arr.size(); ++i) {
        if (i) out += ",";
        out += arr[i].dump();
      }
      return out + "]";
    }
    case Type::kObject: {
      std::string out = "{";
      for (size_t i = 0; i < obj.size(); ++i) {
        if (i) out += ",";
        out += "\"" + jsonEscape(obj[i].first) + "\":" + obj[i].second.dump();
      }
      return out + "}";
    }
  }
  return "null";
}

namespace {

struct Parser {
  const std::string &s;
  size_t i = 0;
  int depth = 0;
  std::string err;

  explicit Parser(const std::string &text) : s(text) {}

  bool fail(const std::string &msg) {
    if (err.empty()) err = msg + " at offset " + std::to_string(i);
    return false;
  }
  void ws() {
    while (i < s.size() &&
           (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
      ++i;
  }
  bool lit(const char *word) {
    size_t n = std::strlen(word);
    if (s.compare(i, n, word) != 0) return fail("invalid literal");
    i += n;
    return true;
  }

  bool value(JsonValue *out) {
    if (++depth > 128) return fail("nesting too deep");
    ws();
    if (i >= s.size()) return fail("unexpected end");
    bool ok = false;
    char c = s[i];
    if (c == '{') ok = object(out);
    else if (c == '[') ok = array(out);
    else if (c == '"') {
      out->type = JsonValue::Type::kString;
      ok = string(&out->str);
    } else if (c == 't') {
      ok = lit("true");
      if (ok) *out = JsonValue::of(true);
    } else if (c == 'f') {
      ok = lit("false");
      if (ok) *out = JsonValue::of(false);
    } else if (c == 'n') {
      ok = lit("null");
      if (ok) *out = JsonValue();
    } else if (c == '-' || (c >= '0' && c <= '9')) {
      ok = number(out);
    } else {
      ok = fail("unexpected character");
    }
    --depth;
    return ok;
  }

  bool object(JsonValue *out) {
    *out = JsonValue::object();
    ++i;  // '{'
    ws();
    if (i < s.size() && s[i] == '}') {
      ++i;
      return true;
    }
    for (;;) {
      ws();
      if (i >= s.size() || s[i] != '"') return fail("expected object key");
      std::string key;
      if (!string(&key)) return false;
      ws();
      if (i >= s.size() || s[i] != ':') return fail("expected ':'");
      ++i;
      JsonValue v;
      if (!value(&v)) return false;
      out->set(key, std::move(v));
      ws();
      if (i < s.size() && s[i] == ',') {
        ++i;
        continue;
      }
      if (i < s.size() && s[i] == '}') {
        ++i;
        return true;
      }
      return fail("expected ',' or '}'");
    }
  }

  bool array(JsonValue *out) {
    *out = JsonValue::array();
    ++i;  // '['
    ws();
    if (i < s.size() && s[i] == ']') {
      ++i;
      return true;
    }
    for (;;) {
      JsonValue v;
      if (!value(&v)) return false;
      out->push(std::move(v));
      ws();
      if (i < s.size() && s[i] == ',') {
        ++i;
        continue;
      }
      if (i < s.size() && s[i] == ']') {
        ++i;
        return true;
      }
      return fail("expected ',' or ']'");
    }
  }

  static void appendUtf8(std::string *out, unsigned cp) {
    if (cp < 0x80) {
      *out += static_cast<char>(cp);
    } else if (cp < 0x800) {
      *out += static_cast<char>(0xC0 | (cp >> 6));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      *out += static_cast<char>(0xE0 | (cp >> 12));
      *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      *out += static_cast<char>(0xF0 | (cp >> 18));
      *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  bool hex4(unsigned *v) {
    if (i + 4 > s.size()) return fail("truncated \\u escape");
    unsigned x = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s[i++];
      x <<= 4;
      if (c >= '0' && c <= '9') x |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') x |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') x |= static_cast<unsigned>(c - 'A' + 10);
      else return fail("invalid \\u hex");
    }
    *v = x;
    return true;
  }

  bool string(std::string *out) {
    ++i;  // opening '"'
    out->clear();
    for (;;) {
      if (i >= s.size()) return fail("unterminated string");
      unsigned char c = static_cast<unsigned char>(s[i++]);
      if (c == '"') return true;
      if (c == '\\') {
        if (i >= s.size()) return fail("unterminated escape");
        char e = s[i++];
        switch (e) {
          case '"': *out += '"'; break;
          case '\\': *out += '\\'; break;
          case '/': *out += '/'; break;
          case 'b': *out += '\b'; break;
          case 'f': *out += '\f'; break;
          case 'n': *out += '\n'; break;
          case 'r': *out += '\r'; break;
          case 't': *out += '\t'; break;
          case 'u': {
            unsigned cp = 0;
            if (!hex4(&cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              // 高代理：必须跟 \uXXXX 低代理，合成增补平面码点。
              if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u')
                return fail("lone high surrogate");
              i += 2;
              unsigned lo = 0;
              if (!hex4(&lo)) return false;
              if (lo < 0xDC00 || lo > 0xDFFF)
                return fail("invalid low surrogate");
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
              return fail("lone low surrogate");
            }
            appendUtf8(out, cp);
            break;
          }
          default: return fail("invalid escape");
        }
      } else if (c < 0x20) {
        return fail("control character in string");
      } else {
        *out += static_cast<char>(c);
      }
    }
  }

  bool number(JsonValue *out) {
    size_t start = i;
    if (s[i] == '-') ++i;
    // 整数部分：0 或 [1-9][0-9]*（拒绝前导零）
    if (i >= s.size()) return fail("truncated number");
    if (s[i] == '0') {
      ++i;
    } else if (s[i] >= '1' && s[i] <= '9') {
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    } else {
      return fail("invalid number");
    }
    if (i < s.size() && s[i] == '.') {
      ++i;
      if (i >= s.size() || s[i] < '0' || s[i] > '9')
        return fail("invalid fraction");
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      if (i >= s.size() || s[i] < '0' || s[i] > '9')
        return fail("invalid exponent");
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    }
    *out =
        JsonValue::of(std::strtod(s.substr(start, i - start).c_str(), nullptr));
    return true;
  }
};

}  // namespace

bool jsonParse(const std::string &text, JsonValue *out, std::string *err) {
  Parser p(text);
  if (!p.value(out)) {
    if (err) *err = p.err;
    return false;
  }
  p.ws();
  if (p.i != text.size()) {
    if (err) *err = "trailing content at offset " + std::to_string(p.i);
    return false;
  }
  return true;
}

}  // namespace logc