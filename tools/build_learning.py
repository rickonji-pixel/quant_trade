#!/usr/bin/env python3
"""在独立目录构建学习副本；不修改你手写的CMake或核心函数。"""
import argparse
from pathlib import Path
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--output", type=Path, required=True, help="必须是不存在的新目录"
    )
    parser.add_argument(
        "--reference",
        action="store_true",
        help="只在副本中填入主循环和恢复判断参考实现",
    )
    parser.add_argument("--build-type", choices=("Debug", "Release"), default="Debug")
    parser.add_argument(
        "--sanitizer", choices=("address-undefined", "thread"), default=""
    )
    parser.add_argument("--skip-tests", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    output = args.output.resolve()
    if output.exists():
        parser.error("输出目录已存在；换一个新目录，避免覆盖以前的实验")
    if output == root or root in output.parents:
        parser.error("输出应放在项目目录之外，避免递归复制")
    source = output / "source"
    build = output / "build"
    shutil.copytree(
        root,
        source,
        ignore=shutil.ignore_patterns(
            ".git",
            "build",
            "__pycache__",
            ".venv",
            "*.db",
            "*.db-wal",
            "*.db-shm",
            "*.lock",
        ),
    )
    shutil.copy2(root / "reference/CMakeLists.txt", source / "CMakeLists.txt")
    if args.reference:
        for name in ("trading_runtime.cpp", "recovery_decision.cpp"):
            shutil.copy2(root / "reference" / name, source / "src" / name)
    subprocess.run(
        [
            "cmake",
            "-S",
            str(source),
            "-B",
            str(build),
            "-G",
            "Ninja",
            "-DCMAKE_BUILD_TYPE=" + args.build_type,
            "-DQUANT_SANITIZER=" + args.sanitizer,
        ],
        check=True,
    )
    subprocess.run(["cmake", "--build", str(build), "-j", "6"], check=True)
    if not args.skip_tests:
        subprocess.run(
            ["ctest", "--test-dir", str(build), "--output-on-failure"], check=True
        )
    print(
        ("参考核心" if args.reference else "你当前的核心") + "构建完成：" + str(build)
    )


if __name__ == "__main__":
    main()
