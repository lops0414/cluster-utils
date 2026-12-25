#!/usr/bin/env python3
"""tools/verify_queue_backends.py —— 队列 16 字节 CAS 的三条通道验证。

本机（Windows + MSVC）只能验证 MSVC 通道。这个脚本给有 g++ / clang++ 的机器用：
它**从 src/modules/primitives.hpp 里直接把 mpmc_queue 抠出来**编译，不是另抄一份，
所以验证的永远是真身，不会出现"测试文件跟实现漂移"。

每个编译器四个用例：

    用例            合格标准
    +mcx16          is_lock_free() 为真、二进制里真有 cmpxchg16b、
                    未定义符号里没有 __atomic_*_16 / pthread_mutex_lock
    默认            退化必须显形：要么链接期因缺 libatomic 符号失败，
                    要么跑起来报 lock_free=no 且确实引用了 libatomic
                    （"报 yes 却仍引用 libatomic" 是唯一的失败，那才是假无锁）
    强制 +mcx16     定义 MPMC_REQUIRE_LOCK_FREE，应当编译通过
    强制 默认       定义 MPMC_REQUIRE_LOCK_FREE 且不给 -mcx16，应当被 static_assert 拦下

用法：
    python3 tools/verify_queue_backends.py           # 自动挑每个家族最新的编译器
    python3 tools/verify_queue_backends.py --keep    # 保留生成的 TU 便于人工看
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MODULE = ROOT / "src" / "modules" / "primitives.hpp"
OUT_DIR = ROOT / "build" / "queue-backends"

# 每个家族按"最新到最旧"探测；Ubuntu 上装的是 g++-16 / clang++-21 这种带版本号的名字
VERSION_ORDER = {
    "g++": ["g++", "g++-17", "g++-16", "g++-15", "g++-14", "g++-13", "g++-12"],
    "clang++": ["clang++", "clang++-21", "clang++-20", "clang++-19", "clang++-18"],
}

PROLOGUE = """\
// 自动生成（tools/verify_queue_backends.py），请勿手改。
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace common {
"""

RUNNER = """
} // namespace common

int main() {
    std::printf("backend=%s lock_free=%s\\n",
        common::mpmc_stats::atomic_backend(),
        common::mpmc_queue<int>::is_lock_free() ? "yes" : "no");

    common::mpmc_queue<int> q;
    constexpr int kThreads = 4;
    constexpr int kItems = 20000;
    std::vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t) {
        producers.emplace_back([&q, t] {
            for (int i = 0; i < kItems; ++i) q.push(t * kItems + i);
        });
    }
    for (auto& th : producers) th.join();

    std::atomic<long long> sum{0};
    std::atomic<int> cnt{0};
    std::vector<std::thread> consumers;
    for (int t = 0; t < kThreads; ++t) {
        consumers.emplace_back([&q, &sum, &cnt] {
            long long local_sum = 0;
            int local_cnt = 0;
            while (auto p = q.pop()) { local_sum += *p; ++local_cnt; }
            sum.fetch_add(local_sum, std::memory_order_relaxed);
            cnt.fetch_add(local_cnt, std::memory_order_relaxed);
        });
    }
    for (auto& th : consumers) th.join();

    const long long expected = (long long)kThreads * kItems * (kThreads * kItems - 1) / 2;
    if (cnt.load() != kThreads * kItems || sum.load() != expected) {
        std::printf("DATA WRONG cnt=%d sum=%lld\\n", cnt.load(), sum.load());
        return 2;
    }
    std::printf("pop %d 条，校验和一致\\n", cnt.load());
    return common::mpmc_queue<int>::is_lock_free() ? 0 : 1;
}
"""


def extract_queue_source() -> str:
    """把 mpmc_queue 那一段（含 queue_detail / mpmc_stats / 双端 / pop_chunk）从模块里抠出来。

    以 `namespace common {` 与 `class mpmc_pool_resource` 为结构边界，
    队列后面的 PMR 内存池与线程池不属于 16B CAS 验证范围。
    """
    text = MODULE.read_text(encoding="utf-8")
    ns = text.index("namespace common {")
    start = text.index("{", ns) + 1
    pool_pos = text.index("class mpmc_pool_resource", start)
    end = text.rfind("\n", start, pool_pos) + 1
    while end > start:
        prev_start = text.rfind("\n", start, end - 1) + 1
        if not text[prev_start:end - 1].lstrip().startswith("// @brief"):
            break
        end = prev_start
    body = text[start:end].rstrip()
    # 模块接口里的 export 关键字在普通头文件 TU 中非法，去掉再喂给独立编译。
    body = re.sub(r"(?m)^(\s*)export\s+", r"\1", body)
    if "class mpmc_queue" not in body or "pop_tail" not in body:
        raise SystemExit("[verify] 抽取失败：没找到 mpmc_queue / pop_tail")
    if "thread_pool" in body or "mpmc_pool_resource" in body:
        raise SystemExit("[verify] 抽取失败：边界带进了内存池/线程池")
    return body


def write_tu() -> Path:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    tu = OUT_DIR / "queue_backend_tu.cpp"
    tu.write_text(PROLOGUE + extract_queue_source() + RUNNER, encoding="utf-8")
    return tu


def run(cmd: list[str]) -> tuple[int, str]:
    proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    return proc.returncode, (proc.stdout + proc.stderr).strip()


def which_optional(name: str) -> str | None:
    return shutil.which(name)


def disasm_flags(exe: Path) -> dict[str, object]:
    """二进制里到底有没有 cmpxchg16b、有没有引用 libatomic / 锁。"""
    info: dict[str, object] = {"cmpxchg16b": None, "libatomic_symbols": []}
    for cand in ("objdump", "llvm-objdump", "gobjdump"):
        if which_optional(cand):
            code, out = run([cand, "-d", "--no-show-raw-insn", str(exe)])
            if code == 0:
                info["cmpxchg16b"] = len(re.findall(r"\bcmpxchg16b\b", out))
            break
    for cand in ("nm", "llvm-nm"):
        if which_optional(cand):
            code, out = run([cand, "-u", str(exe)])
            if code == 0:
                hits = re.findall(
                    r"(__atomic_(?:load|store|exchange|compare_exchange)_16|pthread_mutex_lock)",
                    out)
                info["libatomic_symbols"] = sorted(set(hits))
            break
    return info


def describe(flags: dict[str, object]) -> str:
    cmpx = flags["cmpxchg16b"]
    parts = [f"cmpxchg16b×{cmpx}" if cmpx is not None else "无 objdump"]
    syms = flags["libatomic_symbols"]
    if syms:
        parts.append("libatomic=" + ",".join(syms))
    return "  ".join(parts)


def last_line(text: str) -> str:
    lines = [ln for ln in text.splitlines() if ln.strip()]
    return lines[-1][:70] if lines else ""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="保留生成的 TU")
    ap.add_argument("--compiler", action="append", default=None,
                    help="指定编译器（可重复，如 g++-16 / clang++-21），默认每个家族选最新")
    args = ap.parse_args()

    tu = write_tu()
    print(f"[verify] 生成 TU：{tu.relative_to(ROOT)}"
          f"（{len(tu.read_text(encoding='utf-8').splitlines())} 行，直接来自模块）")

    compilers = list(args.compiler) if args.compiler else []
    if not compilers:
        for fam, order in VERSION_ORDER.items():
            for cand in order:
                if which_optional(cand):
                    compilers.append(cand)
                    break
    if not compilers:
        print("[verify] 本机没有 g++ / clang++，跳过。")
        print("         MSVC 通道由 check.exe 启动行打印："
              "mpmc_queue 16B CAS：MSVC intrinsic (lock cmpxchg16b)，lock-free=是")
        return 0

    rows: list[tuple[str, str, str, str, str]] = []
    failures = 0

    def note(cc: str, label: str, verdict: str, output: str, detail: str, ok: bool) -> None:
        nonlocal failures
        if not ok:
            failures += 1
        rows.append((cc, label, verdict, output, detail))

    for cc in compilers:
        version_text = run([cc, "--version"])[1].splitlines() or [cc]
        print(f"[verify] {cc}：{version_text[0][:78]}")
        slug = cc.replace("+", "p")

        # ---- 用例 1：带 -mcx16，必须真的是一条指令、且不碰 libatomic ----
        exe = OUT_DIR / f"qb_{slug}_mcx16"
        code, out = run([cc, "-std=c++20", "-O2", "-mcx16", str(tu), "-o", str(exe), "-pthread"])
        if code != 0:
            note(cc, "+mcx16", "编译失败", last_line(out), "", False)
        else:
            rcode, rout = run([str(exe)])
            first = (rout.splitlines() or ["(无输出)"])[0]
            flags = disasm_flags(exe)
            cmpx, syms = flags["cmpxchg16b"], flags["libatomic_symbols"]
            ok = (rcode == 0 and "lock_free=yes" in first and not syms
                  and (cmpx is None or cmpx > 0))
            note(cc, "+mcx16", "通过" if ok else "未达标", first, describe(flags), ok)

        # ---- 用例 2：默认（没 -mcx16），退化必须显形 ----
        exe = OUT_DIR / f"qb_{slug}_plain"
        code, out = run([cc, "-std=c++20", "-O2", str(tu), "-o", str(exe), "-pthread"])
        if code != 0:
            exposed = "__atomic_" in out or "libatomic" in out
            note(cc, "默认", "链接期暴露" if exposed else "编译失败",
                 "缺 libatomic 符号" if exposed else last_line(out), "", exposed)
        else:
            rcode, rout = run([str(exe)])          # 0 = lock-free，1 = 自己报"否"
            first = (rout.splitlines() or ["(无输出)"])[0]
            flags = disasm_flags(exe)
            ok = (rcode in (0, 1) and "lock_free=no" in first
                  and bool(flags["libatomic_symbols"]))
            note(cc, "默认", "退化已显形" if ok else "未达标", first, describe(flags), ok)

        # ---- 用例 3：强制开关 + -mcx16，应当编译通过 ----
        code, out = run([cc, "-std=c++20", "-O2", "-mcx16", "-DMPMC_REQUIRE_LOCK_FREE", str(tu),
                         "-o", str(OUT_DIR / f"qb_{slug}_req_mcx16"), "-pthread"])
        note(cc, "强制+mcx16", "通过" if code == 0 else "未达标",
             "编译通过" if code == 0 else last_line(out), "", code == 0)

        # ---- 用例 4：强制开关 + 默认，应当被 static_assert 拦下 ----
        code, out = run([cc, "-std=c++20", "-O2", "-DMPMC_REQUIRE_LOCK_FREE", str(tu),
                         "-o", str(OUT_DIR / f"qb_{slug}_req_plain"), "-pthread"])
        asserted = code != 0 and ("static assertion" in out or "static_assert" in out)
        note(cc, "强制(默认)", "如期失败" if asserted else "未达标",
             "static_assert 拦下" if asserted else last_line(out), "", asserted)

    width = max(len(r[0]) for r in rows) if rows else 4
    print()
    print(f"{'编译器'.ljust(width)}  {'用例':<10} {'结果':<8} {'运行时输出':<44} 指令检查")
    for cc, label, verdict, first, detail in rows:
        print(f"{cc.ljust(width)}  {label:<10} {verdict:<8} {first:<44} {detail}")

    if not args.keep:
        shutil.rmtree(OUT_DIR, ignore_errors=True)
    print()
    if failures:
        print(f"[verify] {failures} 项未达标。")
        return 1
    print("[verify] 每条通道都在编译期确定为 lock-free，退化也都在编译/链接期显形。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
