# third_party/dlna —— DLNA 解码相关外部代码

来源、版本、许可、以及**我们对上游做的改动**，全部记在这里。改外部代码不记录，
下次换版本就会莫名编译失败或行为变了。

## 1. minimp4.h

| 项 | 值 |
|---|---|
| 用途 | 解 MP4/M4A 封装（取 `stsd`→`mp4a`→`esds` 的 ASC，再按 `stsz`/`stco` 取每个 AAC 帧） |
| 来源 | https://github.com/lieff/minimp4 |
| 获取 | 单头文件，`raw.githubusercontent.com/lieff/minimp4/master/minimp4.h` |
| 许可 | CC0 / 公共领域（作者声明可自由使用） |
| 改动 | 无 |

## 2. faad2-master

| 项 | 值 |
|---|---|
| 用途 | AAC-LC 解码（2026-12-13 实测：网易云会给 MP4/AAC-LC 44.1k/2ch，见 `docs/DLNA-方案.md` §6.1） |
| 来源 | https://github.com/knik0/faad2 （master 分支快照，2026-12-13 拉取） |
| 原始包 | `faad2.tar.gz`（662KB，保留以便复现） |
| **许可** | **GPL-2.0**（COPYING 首行写明"非 GPL 用途禁止"）。本项目不对外分发二进制，可接受；若将来要发布固件，需重新评估或换 Helix AAC（RPSL/RCSL） |
| 体积 | 精简后 2.6MB（源码），aarch64 产物 392KB |

### 对上游的改动（2 处，都必要）

**① `libfaad/common.h:359` 删掉多余的一行 `#error`**

上游 master 这一段是：
```c
#ifdef HAVE_SINF
#  define sin sinf
#error            ← 与上一行意图矛盾，定义 HAVE_SINF 就必定编译失败
#endif
```
删掉 `#error`，保留 `#define sin sinf`。这是上游的笔误，不是我们的适配问题。

**② 新增 `config.h`（在仓库根，被 `libfaad/common.h` 以 `../config.h` 引用）**

不用 autotools/cmake，手写最小配置：只开 glibc 2.23 确实具备的 `HAVE_*`
（`stdint/inttypes/string/strings/sys_types/sys_stat/unistd` + 单精度数学函数）。
依据是 `libfaad/common.h` 里所有 `#ifdef HAVE_*` 分支，逐条核过。
内容见该文件头的注释。

### 删掉的目录（不参与编译，删了减小仓库）

`.github` `docs` `fuzz` `frontend` `CMakeLists.txt` `BUILD.bazel` `WORKSPACE.bazel`
`workspace.bzl` `properties.json` `libfaad2.def` `.bazelrc`
—— 只保留 `libfaad/`（38 个 .c）、`include/`、`COPYING`、`README.md`、`AUTHORS`、`ChangeLog`、`config.h`。

### 交叉编译方式（不用 autotools）

```sh
ZIG=zig
FAAD=third_party/dlna/faad2-master
for f in $FAAD/libfaad/*.c; do
  $ZIG cc -target aarch64-linux-gnu.2.23 -Os -DHAVE_CONFIG_H \
      -I $FAAD/include -I $FAAD/libfaad -c "$f" -o build/faad_a64/$(basename ${f%.c}).o
done
```
38 个文件全部通过（2026-12-13 实测），产物合计 392KB。

**待做**（P3 阶段）：把这段并进 `build.sh`（与 opus 同样的"整体判定"策略），
并把 `libfaad/*.o` 一起参与最终链接。
