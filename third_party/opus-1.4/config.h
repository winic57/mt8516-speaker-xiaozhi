/* xiaozhi 用的 opus config.h（aarch64 / glibc / 浮点）
 *
 * 由 opus-1.4 的 config.h.in 裁剪而来；只保留 Linux 上确定成立的项。
 * 不定义 FIXED_POINT（A35 有 FPU/NEON，浮点实现更快）。
 * 不定义 USE_ALLOCA（用 VAR_ARRAYS，避免 alloca 栈风险）。
 */
#ifndef OPUS_CONFIG_H
#define OPUS_CONFIG_H

#define HAVE_ALLOCA_H 1
#define HAVE_DLFCN_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
#define HAVE_MEMORY_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1

#define VAR_ARRAYS 1
#define OPUS_BUILD 1

#define PACKAGE_VERSION "1.4"

#endif /* OPUS_CONFIG_H */
