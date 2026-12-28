// util.h —— 无依赖小工具：JSON 转义、URL 解码、文件读写、MIME、时间
#pragma once

#include <cstdint>
#include <string>

namespace xw {

// JSON 字符串值转义（不含两侧引号）
std::string json_esc(const std::string &s);

// "a%20b+c" -> "a b c"
std::string url_decode(const std::string &s);

// 去掉首尾空格与制表符
std::string trim(const std::string &s);

// 读整个文件，超过 max_bytes 视为失败（防止误读大文件）
bool read_file(const std::string &path, std::string *out, size_t max_bytes = 1u << 20);

// 写文件：同目录 .tmp -> fsync -> rename -> chmod，失败返回 false
bool write_file_atomic(const std::string &path, const std::string &data, int mode = 0644);

// 取文件末尾 n 行（最多读 max_bytes 字节），失败返回空串
std::string tail_lines(const std::string &path, int n, size_t max_bytes = 8192);

// 按扩展名给 Content-Type
std::string mime_type(const std::string &path);

int64_t now_ms();

// "2026-12-05 19:40:12"
std::string now_str();

bool parse_long(const std::string &s, long *out);
bool parse_double(const std::string &s, double *out);

}  // namespace xw
