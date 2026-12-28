/* faad2 交叉编译用的最小 config.h（不用 autotools/cmake）
 * 依据：libfaad/common.h 里所有 #ifdef HAVE_* 分支，glibc 2.23 全部具备。
 * 2026-12-13 由 zig cc 实测确认（见 docs/DLNA-方案.md §6.1）。 */
#ifndef FAAD2_MIN_CONFIG_H
#define FAAD2_MIN_CONFIG_H
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_UNISTD_H 1
#define HAVE_SINF 1
#define HAVE_COSF 1
#define HAVE_LOGF 1
#define HAVE_EXPF 1
#define HAVE_SQRTF 1
#define HAVE_FLOORF 1
#define HAVE_CEILF 1
#define HAVE_LRINTF 1
#define PACKAGE_VERSION "2.11.1-vendored"
#endif
