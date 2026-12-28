#!/usr/bin/env python3
"""静态自检（不编译）：
1. #include "..." 的文件是否存在
2. 每个头文件是否有 #pragma once / include guard
3. 大括号/圆括号是否配对（忽略字符串与注释）
4. 常见 std:: 符号是否缺少对应头（只做提示）
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src")

STD_HINTS = {
    "std::string": "<string>",
    "std::vector": "<vector>",
    "std::deque": "<deque>",
    "std::thread": "<thread>",
    "std::mutex": "<mutex>",
    "std::lock_guard": "<mutex>",
    "std::unique_lock": "<mutex>",
    "std::condition_variable": "<condition_variable>",
    "std::atomic": "<atomic>",
    "std::chrono": "<chrono>",
    "std::printf": "<cstdio>",
    "std::snprintf": "<cstdio>",
    "std::fopen": "<cstdio>",
    "std::memcpy": "<cstring>",
    "std::strlen": "<cstring>",
    "std::strerror": "<cstring>",
    "std::strtol": "<cstdlib>",
    "std::strtof": "<cstdlib>",
    "std::system": "<cstdlib>",
    "std::ifstream": "<fstream>",
    "std::ofstream": "<fstream>",
    "std::signal": "<csignal>",
    "std::sin": "<cmath>",
    "std::floor": "<cmath>",
}


def strip_code(text):
    """去掉注释与字符串，用于括号配对。"""
    out = []
    i, n = 0, len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block"
                i += 2
                continue
            if c == '"':
                state = "str"
                i += 1
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            out.append(c)
            i += 1
        elif state == "line":
            if c == "\n":
                state = "code"
                out.append(c)
            i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
            else:
                i += 1
        elif state == "str":
            if c == "\\":
                i += 2
            elif c == '"':
                state = "code"
                i += 1
            else:
                i += 1
        elif state == "char":
            if c == "\\":
                i += 2
            elif c == "'":
                state = "code"
                i += 1
            else:
                i += 1
    return "".join(out)


def check_file(path):
    errors = []
    warnings = []
    name = os.path.basename(path)
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()

    for inc in re.findall(r'#include\s+"([^"]+)"', text):
        if not os.path.exists(os.path.join(SRC, inc)):
            errors.append(f"{name}: 找不到 include \"{inc}\"")

    if path.endswith(".h"):
        if "#pragma once" not in text and "#ifndef" not in text:
            errors.append(f"{name}: 缺少 #pragma once / include guard")

    code = strip_code(text)
    for op, cl, label in (("{", "}", "大括号"), ("(", ")", "圆括号"), ("[", "]", "方括号")):
        if code.count(op) != code.count(cl):
            errors.append(f"{name}: {label}不配对 {op}={code.count(op)} {cl}={code.count(cl)}")

    for sym, hdr in STD_HINTS.items():
        if sym in code and hdr not in text:
            # 头文件可能间接带入；只提示
            warnings.append(f"{name}: 用了 {sym} 但未直接包含 {hdr}")

    return errors, warnings


def main():
    files = sorted(
        os.path.join(SRC, f) for f in os.listdir(SRC) if f.endswith((".cpp", ".h"))
    )
    all_errors, all_warnings = [], []
    for p in files:
        e, w = check_file(p)
        all_errors.extend(e)
        all_warnings.extend(w)

    for w in all_warnings:
        print("WARN ", w)
    for e in all_errors:
        print("ERROR", e)
    print(f"\n检查 {len(files)} 个文件：{len(all_errors)} 错误，{len(all_warnings)} 警告")
    return 1 if all_errors else 0


if __name__ == "__main__":
    sys.exit(main())
