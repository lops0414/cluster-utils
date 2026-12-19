#!/usr/bin/env python3
"""tools/build.py —— 本机（Windows 物理机）构建入口。

用法：
    python tools/build.py [--config Release|RelWithDebInfo|Debug] [-v]
    python tools/build.py --run bench_core        # 先构建再运行某个程序

为什么不直接写 build.sh / build.cmd：
  * 原 build.sh 是 g++ 容器里的东西（-std=c++23 -O2 -DNDEBUG 五个 g++ 命令）；
  * 本机要的是 MSVC + CMake 4.5 + 真正的 C++23 模块（import std），
    而 vcvars64.bat 在注册表被安全策略挡住时会静默失败，
    导致 rc.exe / ninja.exe 不在 PATH 上 —— 这些都在这里兜住。
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

DEFAULT_VS = Path(r"D:\Apps\Microsoft Visual Studio\18\Community")
DEFAULT_SDK = Path(r"D:\Windows Kits\10")
DEFAULT_SDK_VER = "10.0.26100.0"


def die(message: str) -> None:
    print(f"[build] {message}", file=sys.stderr)
    raise SystemExit(1)


def msvc_environment(build_dir: Path) -> dict[str, str]:
    """跑一遍 vcvars64.bat，把它导出的环境变量搬进当前进程。"""
    vs = Path(os.environ.get("LAB_VS", DEFAULT_VS))
    vcvars = vs / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.exists():
        die(f"找不到 {vcvars}；用 LAB_VS=<VS 安装目录> 指定。")

    # 不直接把带引号的命令行塞给 cmd /c：subprocess 的 list->cmdline 转换会把
    # 引号转义成 \"，cmd 认不出来（报 '\"...\"' 不是内部或外部命令）。
    # 落一个临时 bat，让引号只出现在文件里。
    build_dir.mkdir(parents=True, exist_ok=True)
    probe = build_dir / "_msvc_env.bat"
    probe.write_bytes(
        "@echo off\r\n"
        f'call "{vcvars}" >nul 2>&1\r\n'
        "set\r\n".encode("mbcs")
    )
    completed = subprocess.run(
        ["cmd", "/c", str(probe)],
        capture_output=True,
        text=True,
        encoding="mbcs",
        errors="replace",
    )

    # 注意：vcvars 在探 SDK 时会调 reg.exe，它被安全策略挡掉时整个 bat 的
    # 退出码非 0，但 INCLUDE/LIB/PATH 其实已经设好了。所以不看退出码，看环境。
    env = dict(os.environ)
    for line in completed.stdout.splitlines():
        key, _, value = line.partition("=")
        if key and value:
            env[key.upper()] = value
    if "INCLUDE" not in env or "LIB" not in env:
        die("vcvars64.bat 没设上 INCLUDE/LIB —— 编译器环境不可用。")

    sdk = Path(os.environ.get("LAB_SDK", DEFAULT_SDK))
    sdk_ver = os.environ.get("LAB_SDK_VER", DEFAULT_SDK_VER)
    include_dirs = [sdk / "Include" / sdk_ver / part for part in ("ucrt", "shared", "um", "winrt", "cppwinrt")]
    lib_dirs = [sdk / "Lib" / sdk_ver / "ucrt" / "x64", sdk / "Lib" / sdk_ver / "um" / "x64"]
    for path in include_dirs:
        if not path.exists():
            die(f"缺 SDK 头文件目录 {path}；用 LAB_SDK / LAB_SDK_VER 指定。")
    for path in lib_dirs:
        if not path.exists():
            die(f"缺 SDK 库目录 {path}；用 LAB_SDK / LAB_SDK_VER 指定。")

    # vcvars 探不到 SDK 时，INCLUDE/LIB 里只有 MSVC 自己的那份；把 SDK 的补上。
    env["INCLUDE"] = ";".join([str(p) for p in include_dirs] + [env["INCLUDE"]])
    env["LIB"] = ";".join([str(p) for p in lib_dirs] + [env["LIB"]])

    ninja_dir = vs / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "Ninja"
    env["PATH"] = ";".join([str(sdk / "bin" / sdk_ver / "x64"), str(ninja_dir), env.get("PATH", "")])
    env["NINJA_EXE"] = str(ninja_dir / "ninja.exe")
    return env


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", default="Release")
    parser.add_argument("--build-dir", default=str(ROOT / "build"))
    parser.add_argument("--run", default=None, help="构建后运行 build/bin 下的某个程序")
    parser.add_argument("--asan", action="store_true", help="带 AddressSanitizer 构建（定位越界/重复释放）")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    build_dir = Path(args.build_dir)
    env = msvc_environment(build_dir)

    configure = [
        "cmake", "-S", str(ROOT), "-B", str(build_dir), "-G", "Ninja",
        f"-DCMAKE_MAKE_PROGRAM={env['NINJA_EXE']}",
        f"-DCMAKE_BUILD_TYPE={args.config}",
    ]
    if args.asan:
        # 只用来定位"哪里越界/重复释放"：ASan 下所有数字都不是性能数据。
        # 保留 MSVC 默认的 /EHsc：否则异常路径不展开局部对象析构，测试会假死。
        configure += [
            "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /fsanitize=address",
            "-DCMAKE_EXE_LINKER_FLAGS=/fsanitize=address",
        ]
    build = ["cmake", "--build", str(build_dir), "--parallel"]

    for command in (configure, build):
        if args.verbose:
            print("[build]", " ".join(command))
        result = subprocess.run(command, env=env)
        if result.returncode != 0:
            return result.returncode

    print(f"[build] OK -> {build_dir / 'bin'}")
    if args.run:
        target = build_dir / "bin" / f"{args.run}.exe"
        if not target.exists():
            die(f"{target} 不存在")
        return subprocess.run([str(target)], env=env).returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
