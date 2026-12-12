#!/usr/bin/env bash
# 编译全部压测程序（GCC 13 / C++23 / -O2 -DNDEBUG）
set -e
cd "$(dirname "$0")"
CXX=${CXX:-g++}
FLAGS="-std=c++23 -O2 -DNDEBUG -Wall -Wextra -I."
mkdir -p results

$CXX $FLAGS bench_core.cpp   -o results/bench_core
$CXX $FLAGS bench_view.cpp   -o results/bench_view
$CXX $FLAGS -pthread bench_queue.cpp -o results/bench_queue
$CXX $FLAGS -pthread bench_race.cpp  -o results/bench_race
$CXX $FLAGS -pthread bench_seqlock.cpp -o results/bench_seqlock

# verify 冷路径外提对比（同一份源码编两次）
$CXX $FLAGS -DAVER_NAME='"(1) 原版 aver.hpp"'      bench_verify.cpp -o results/bench_verify_slow
$CXX $FLAGS -DAVER_HEADER='"aver_fast.hpp"' \
          -DAVER_NAME='"(2) 冷路径外提 aver_fast.hpp"' bench_verify.cpp -o results/bench_verify_fast

echo "build done -> results/"
