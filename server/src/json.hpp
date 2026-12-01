#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// 只实现本服务需要的部分：一个足够小的 JSON 解析器（读 /api/stop 的请求体）
// 和几个写入辅助函数（生成响应）。不引入第三方库，避免 APK 里多带一份运行时。
namespace json {

// 把 s 写成 JSON 字符串字面量（含首尾引号）。
//
// 转义规则对齐 Go 的 encoding/json：
//   " \ \n \r \t 以及所有 < 0x20 的控制字符用 \u00XX；
//   < > & 用 \u003c \u003e \u0026（防 HTML 注入）；
//   U+2028 / U+2029 也转义；
//   非法 UTF-8 字节每个替换成一个 \ufffd（与 Go 一致，否则前端 JSON.parse 会失败）。
void writeString(std::string& out, const std::string& s);

// 浮点数输出最短可往返表示（与 Go 的 strconv.AppendFloat(-1) 同形）。
void writeNumber(std::string& out, double value);

void writeInt(std::string& out, int64_t value);
void writeBool(std::string& out, bool value);

// 供请求体解析是用的最小 JSON 值。
struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    bool integerLiteral = false;  // 数字字面量中没有 '.' / 'e'（Go 解码到 int 时要求这个）
    std::string text;
    std::vector<Value> items;                              // Array
    std::vector<std::pair<std::string, Value>> members;    // Object

    // 查找对象成员；重复键时返回最后一次出现的那个（与 Go 的覆盖行为一致）。
    const Value* find(const std::string& key) const;

    bool asInt(int& out) const;
    bool asString(std::string& out) const;
    bool asBool(bool& out) const;
};

bool parse(const std::string& input, Value& out, std::string& error);

}  // namespace json
