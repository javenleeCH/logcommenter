// 最小 JSON 单测：解析/序列化/转义/\u（含代理对）/畸形输入拒绝。
// MCP stdio 协议（JSON-RPC 2.0）的承载层，纯逻辑零依赖。
#include <string>

#include "test_framework.h"
#include "logengine/json.h"

using namespace logc;

TEST_CASE(json_parse_scalars) {
  JsonValue v;
  std::string err;
  EXPECT_TRUE(jsonParse("null", &v, &err));
  EXPECT_TRUE(v.isNull());
  EXPECT_TRUE(jsonParse("true", &v, &err));
  EXPECT_TRUE(v.isBool() && v.boolean);
  EXPECT_TRUE(jsonParse("false", &v, &err));
  EXPECT_TRUE(v.isBool() && !v.boolean);
  EXPECT_TRUE(jsonParse("-12.5e2", &v, &err));
  EXPECT_TRUE(v.isNumber());
  EXPECT_EQ(v.number, -1250.0);
  EXPECT_TRUE(jsonParse("  \"hi\" \n", &v, &err));
  EXPECT_EQ(v.asString(), std::string("hi"));
}

TEST_CASE(json_parse_nested_and_access) {
  JsonValue v;
  std::string err;
  EXPECT_TRUE(
      jsonParse("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"inject\",\"arguments\":"
                "{\"file\":\"a.cpp\",\"vars\":[\"x\",\"y\"],\"write\":true}}}",
                &v, &err));
  EXPECT_TRUE(v.isObject());
  EXPECT_EQ(v.find("method")->asString(), std::string("tools/call"));
  EXPECT_EQ(v.find("id")->asNumber(), 7.0);
  const JsonValue *args = v.find("params")->find("arguments");
  EXPECT_TRUE(args != nullptr);
  EXPECT_EQ(args->find("file")->asString(), std::string("a.cpp"));
  EXPECT_TRUE(args->find("vars")->isArray());
  EXPECT_EQ(static_cast<int>(args->find("vars")->arr.size()), 2);
  EXPECT_EQ(args->find("vars")->arr[1].asString(), std::string("y"));
  EXPECT_TRUE(args->find("write")->asBool());
  EXPECT_TRUE(args->find("nope") == nullptr);
  // 类型不符的便捷取值回默认
  EXPECT_EQ(args->find("file")->asNumber(42.0), 42.0);
}

TEST_CASE(json_escape_roundtrip) {
  std::string s = "quote\" back\\ nl\n tab\t cr\r bell\b ff\f ctl\x01";
  JsonValue v = JsonValue::of(s);
  std::string dumped = v.dump();
  JsonValue back;
  std::string err;
  EXPECT_TRUE(jsonParse(dumped, &back, &err));
  EXPECT_EQ(back.asString(), s);
}

TEST_CASE(json_unicode_and_surrogates) {
  JsonValue v;
  std::string err;
  EXPECT_TRUE(jsonParse("\"\\u4e2d\\u6587\"", &v, &err));
  EXPECT_EQ(v.asString(), std::string("中文"));
  EXPECT_TRUE(jsonParse("\"\\ud83d\\ude00\"", &v, &err));
  EXPECT_EQ(v.asString(), std::string("\xF0\x9F\x98\x80"));  // U+1F600
  // BMP 边界与斜杠转义
  EXPECT_TRUE(jsonParse("\"\\u0000\\u007f\\/\"", &v, &err));
  EXPECT_EQ(v.asString(), std::string("\x00\x7f/", 3));
}

TEST_CASE(json_integer_dump) {
  EXPECT_EQ(JsonValue::of(1.0).dump(), std::string("1"));
  EXPECT_EQ(JsonValue::of(-3.0).dump(), std::string("-3"));
  JsonValue v;
  std::string err;
  EXPECT_TRUE(jsonParse(JsonValue::of(0.5).dump(), &v, &err));
  EXPECT_EQ(v.asNumber(), 0.5);
}

TEST_CASE(json_object_order_and_set) {
  JsonValue o = JsonValue::object();
  o.set("b", JsonValue::of(1.0));
  o.set("a", JsonValue::of(2.0));
  o.set("b", JsonValue::of(3.0));  // 覆盖不追加
  EXPECT_EQ(o.dump(), std::string("{\"b\":3,\"a\":2}"));
  JsonValue arr = JsonValue::array();
  arr.push(JsonValue::of("x"));
  arr.push(JsonValue());
  EXPECT_EQ(arr.dump(), std::string("[\"x\",null]"));
}

TEST_CASE(json_malformed_rejected) {
  JsonValue v;
  std::string err;
  EXPECT_TRUE(!jsonParse("", &v, &err));
  EXPECT_TRUE(!jsonParse("{", &v, &err));
  EXPECT_TRUE(!jsonParse("[1,]", &v, &err));
  EXPECT_TRUE(!jsonParse("{\"a\":1} trailing", &v, &err));
  EXPECT_TRUE(!jsonParse("\"unterminated", &v, &err));
  EXPECT_TRUE(!jsonParse("\"bad\\x\"", &v, &err));
  EXPECT_TRUE(!jsonParse("\"\\ud800\"", &v, &err));         // 孤立高代理
  EXPECT_TRUE(!jsonParse("\"\\udc00\"", &v, &err));         // 孤立低代理
  EXPECT_TRUE(!jsonParse("\"\\ud800\\u0041\"", &v, &err));  // 高代理后非低代理
  EXPECT_TRUE(!jsonParse("01", &v, &err));                  // 前导零
  EXPECT_TRUE(!jsonParse("+1", &v, &err));
  EXPECT_TRUE(!jsonParse("1.", &v, &err));
  EXPECT_TRUE(!jsonParse("tru", &v, &err));
  EXPECT_TRUE(!jsonParse("\"raw\nnewline\"", &v, &err));  // 裸控制字符
  // 深度上限
  std::string deep(200, '[');
  EXPECT_TRUE(!jsonParse(deep, &v, &err));
}