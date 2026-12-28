// log.h —— 极简日志：stderr（nohup 重定向）+ 可选文件，单行、带时间戳
#pragma once

#include <string>

namespace xw {

void log_init(const std::string &file_path);
void log_info(const char *fmt, ...);
void log_warn(const char *fmt, ...);
void log_error(const char *fmt, ...);

}  // namespace xw
