// noise_stubs.cpp —— 给 noise-c 里「我们不使用」的算法补空实现
//
// 为什么需要
// ----------
// noise-c 的 protocol 层在「按 ID / 名字查算法」时，会直接引用每个 backend 的构造函数
// （internal.c / hashstate.c / dhstate.c / signstate.c 里的查表）。即使我们从不使用这些
// 算法，链接期也要求符号存在。
//
// Sendspin 只需要 ChaChaPoly + SHA256 + Curve25519 三件套。把整套 AES(rijndael+ghash)、
// BLAKE2b/s、SHA512、Curve448(+goldilocks)、NewHope、Ed25519(还依赖 openssl 的随机数)
// 全编进来，既增大体积又引入一堆依赖，不划算。
//
// 给空实现而不是删掉调用点：改第三方源码会让"以后升级 noise-c"变麻烦。空实现的行为也
// 是明确的 —— 万一有人真按名字去 new 这些算法，会立刻拿到 nullptr（noise-c 自己转成
// NOISE_ERROR_UNKNOWN_ID），不会静默用错算法。
#include <noise/protocol.h>

extern "C" {

#define STUB_CIPHER(name) NoiseCipherState *name(void) { return nullptr; }
#define STUB_HASH(name) NoiseHashState *name(void) { return nullptr; }
#define STUB_DH(name) NoiseDHState *name(void) { return nullptr; }
#define STUB_SIGN(name) NoiseSignState *name(void) { return nullptr; }

// ---- AESGCM ----
// 注意：noise_aesgcm_new() 本身由 noise-c 的 internal.c 定义（它是个分派函数），
// 这里只补它真正转发的那个实现。USE_OPENSSL/USE_LIBSODIUM 都没开，所以只需要 _ref。
STUB_CIPHER(noise_aesgcm_new_ref)

// ---- BLAKE2 ----
STUB_HASH(noise_blake2b_new)
STUB_HASH(noise_blake2s_new)

// ---- SHA512（SHA256 已编入）----
STUB_HASH(noise_sha512_new)

// ---- Curve448 / NewHope（DH）----
STUB_DH(noise_curve448_new)
STUB_DH(noise_newhope_new)

// ---- Ed25519（签名，Sendspin 不用）----
STUB_SIGN(noise_ed25519_new)

// ---- Curve25519 公钥推导 ----
// noise-c 的 dh-curve25519.c 用 ed25519 里的 curved25519_scalarmult_basepoint()
// 来算公钥（图它比通用 ladder 快）。那个函数实际做的就是 X25519 的 basepoint
// 标量乘（内部同样 clamp 私钥），与 curve25519_donna(pk, sk, {9}) 数学等价。
//
// 为了不把整套 ed25519 编进来（它还依赖 openssl 的随机数），这里用 donna 直接实现。
// ★ 正确性不靠推理靠实测：算出的公钥必须在 base64url 后等于 Python 侧已知的 client_id，
//   否则整个握手都会错 —— tools/sendspin_step2_probe.py 打印过那个值，可以直接对。
int curve25519_donna(unsigned char *mypublic, const unsigned char *secret,
                     const unsigned char *basepoint);

void curved25519_scalarmult_basepoint(unsigned char *pk, const unsigned char *e) {
  static const unsigned char kBasePoint[32] = {9};  // X25519 的标准基点 u=9
  curve25519_donna(pk, e, kBasePoint);
}

}  // extern "C"
