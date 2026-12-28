// conf_file.h —— 按行读写 key=value 配置：保留注释、空行与顺序
//
// 只做"改值"这一件事：找到 key 所在行，替换等号右侧；键不存在才在末尾追加。
// 注释行、空行、行内空格风格一律不动 —— 用户手写的注释是资产。
#pragma once

#include <string>
#include <vector>

namespace xw {

struct ConfEntry {
  std::string raw;   // 原始整行（不含换行符）
  std::string key;   // 非 kv 行为空
  std::string val;
  bool is_kv = false;
};

class ConfFile {
 public:
  bool load(const std::string &path, std::string *err);
  bool get(const std::string &key, std::string *val) const;
  bool set(const std::string &key, const std::string &val);
  bool save(std::string *err);

  const std::vector<ConfEntry> &entries() const { return entries_; }
  const std::string &path() const { return path_; }

 private:
  std::string path_;
  std::vector<ConfEntry> entries_;
  bool loaded_ = false;
};

enum FieldType { F_STR, F_INT, F_FLOAT, F_BOOL, F_ENUM };

struct FieldDef {
  const char *key;
  const char *group;
  FieldType type;
  double min_v;
  double max_v;
  const char *enums;  // F_ENUM 用逗号分隔
  bool secret;
};

const std::vector<FieldDef> &schema();
const FieldDef *find_field(const std::string &key);
bool validate(const FieldDef &f, const std::string &v, std::string *err);
bool secret_key(const std::string &key);
std::string mask_value(const std::string &v);

}  // namespace xw
