#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace strutil {

// 严格解析十进制整数（整串必须都是数字、允许前导 +/-, 不允许溢出）。
std::optional<int64_t> parseInt64(const std::string& text);

// 去掉首尾的 ASCII 空白（空格 \t \n \r \v \f）。
// /proc 与 /sys 节点都带尾部换行，读出来必须裁掉。
std::string trim(const std::string& s);

// 仅把 ASCII 大写字母转小写，不依赖 locale。
std::string lower(const std::string& s);

// 按连续 ASCII 空白切分，等价于 Go 的 strings.Fields（空串返回空列表）。
std::vector<std::string> splitWhitespace(const std::string& s);

// 按单个分隔符切分，保留空字段；空串返回 {""}，与 Go 的 strings.Split 一致。
std::vector<std::string> splitChar(const std::string& s, char sep);

bool startsWith(const std::string& s, const std::string& prefix);

// 解码 URL 里的 %XX；加号保持原样（路径中它是字面加号）。
// 转义不合法时返回 false 且不修改 output。
bool urlDecode(const std::string& input, std::string& output);

// 解码 text[index] 开始的一个 UTF-8 序列。成功返回字节数并写出码点；
// 非法序列（过长编码、代理区、越界、被截断）返回 0，调用方应按 1 字节前进。
size_t utf8Decode(const std::string& text, size_t index, uint32_t& codePoint);

// 把码点按 UTF-8 追加到 out。
void appendUtf8(std::string& out, uint32_t codePoint);

}  // namespace strutil
