#pragma once
// 最小 JSON 值 + 解析/序列化（零依赖）。MCP stdio 协议（JSON-RPC 2.0）用：
// 请求解析、响应构造。纯逻辑，可独立单测。不追求通用库完备性：
// 对象保插入序、数字统一 double、字符串支持 \uXXXX（含代理对 → UTF-8）。
#include <string>
#include <utility>
#include <vector>

namespace logc {

struct JsonValue {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type = Type::kNull;
  bool boolean = false;
  double number = 0;
  std::string str;
  std::vector<JsonValue> arr;
  std::vector<std::pair<std::string, JsonValue>> obj;

  static JsonValue of(bool b) {
    JsonValue v;
    v.type = Type::kBool;
    v.boolean = b;
    return v;
  }
  static JsonValue of(double d) {
    JsonValue v;
    v.type = Type::kNumber;
    v.number = d;
    return v;
  }
  static JsonValue of(const char *s) { return of(std::string(s)); }
  static JsonValue of(const std::string &s) {
    JsonValue v;
    v.type = Type::kString;
    v.str = s;
    return v;
  }
  static JsonValue array() {
    JsonValue v;
    v.type = Type::kArray;
    return v;
  }
  static JsonValue object() {
    JsonValue v;
    v.type = Type::kObject;
    return v;
  }

  bool isNull() const { return type == Type::kNull; }
  bool isBool() const { return type == Type::kBool; }
  bool isNumber() const { return type == Type::kNumber; }
  bool isString() const { return type == Type::kString; }
  bool isArray() const { return type == Type::kArray; }
  bool isObject() const { return type == Type::kObject; }

  // 对象成员查找；非对象或不存在返回 nullptr。
  const JsonValue *find(const std::string &key) const;
  // 类型不符时返回默认值的便捷取值。
  std::string asString(const std::string &def = "") const;
  double asNumber(double def = 0) const;
  bool asBool(bool def = false) const;

  // 对象写成员（同名覆盖，否则追加）；数组追加。
  void set(const std::string &key, JsonValue v);
  void push(JsonValue v);

  std::string dump() const;
};

// JSON 字符串转义（dump 与协议输出共用）。
std::string jsonEscape(const std::string &s);

// 解析完整 JSON 文本（允许首尾空白，拒绝尾随内容）。失败返回 false，
// err 承载原因与偏移。深度上限 128，防恶意嵌套爆栈。
bool jsonParse(const std::string &text, JsonValue *out, std::string *err);

}  // namespace logc