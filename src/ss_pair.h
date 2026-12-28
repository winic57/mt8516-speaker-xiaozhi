// ss_pair.h —— Sendspin 凭据与配对码（设备侧自管理）
//
// 一台设备需要两组密钥（都必须持久化到 /data，丢了就得重新配对）
// --------------------------------------------------------------
//   identity     32 字节 X25519 私钥，决定 client_id（= 公钥的 base64url）
//   pairing_psk  32 字节 CSPRNG 随机数，用于首次配对（规范要求每台独立，禁止共用）
//   long_term_psk 配对成功后由 MA 下发，之后连接都用它（本模块不生成，只管存/读）
//
// 配对码格式（规范 v0，实测与 aiosendspin 一致）
// -------------------------------------------
//   "SP:" + "0" + base32(client_id_raw32 || pairing_psk32)，去掉 '=' 填充，
//   且把 '2' 替换成 '9'（避免 2/Z 混淆）。
//   ★ 是 base32 不是 base64 —— 早期我按 base64 推过，长度对不上。
#pragma once

#include <cstdint>
#include <string>

namespace ss_pair {

// 读 32 字节；文件不存在则用 CSPRNG 生成并写盘（0644）。
// 返回 false 表示既读不到也写不了（目录不可写），调用方应视为致命错误。
bool load_or_create(const std::string &path, uint8_t out[32]);

// 已存在的 32 字节文件；不存在返回 false（不生成）
bool load(const std::string &path, uint8_t out[32]);

// 从 CSPRNG 取 32 字节（配对成功后要生成的长期 PSK 用它）
bool random32(uint8_t out[32]);

// 原子写 32 字节（先写 .tmp 再 rename，掉电不会留半截文件）
bool save(const std::string &path, const uint8_t data[32]);

// Curve25519 公钥 → base64url（无填充，43 字符）
std::string client_id_from_private(const uint8_t priv[32]);

// 生成配对码。identity 与 pairing_psk 都必须已存在/已生成。
// 失败返回空串。
std::string pairing_token(const std::string &identity_path, const std::string &pairing_psk_path);

// 单独暴露给测试：base32（RFC4648 字母表，'2'→'9'，无填充）
std::string base32_token_encode(const uint8_t *data, size_t len);

std::string base64url(const uint8_t *data, size_t len);

}  // namespace ss_pair
