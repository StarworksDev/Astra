#!/bin/bash
# Usage: wsl_tests.sh <lane: rel|tsan> <env assignments...>
# Mirrors the checkout this script is in into ~/pardist-<lane>, builds AstraTest, runs the parallel suites.
set -e
repo=$(cd "$(dirname "$0")/../.." && pwd)
lane=$1; shift
dest=$HOME/pardist-$lane
mkdir -p "$dest"
rsync -a --delete --exclude .git --exclude bin --exclude bin-int --exclude ide --exclude bench-compare --exclude graphify-out --exclude "*.sln" --exclude "*.slnx" --exclude "*.vcxproj*" --exclude Makefile --exclude "*.make" --exclude premake5 --exclude "*.log" --exclude .tools "$repo"/ "$dest"/
cd "$dest"
[ -x ./premake5 ] || cp ~/astra-ci/premake5 .
jobs=${PARDIST_JOBS:-8}
if [ "$lane" = tsan ]; then
  ./premake5 gmake2 --sanitize=thread > /dev/null
  make config=debug AstraTest -j$jobs CC=clang CXX=clang++ > build.log 2>&1 || { tail -30 build.log; exit 1; }
  bin=bin/Debug-linux-x86_64/AstraTest/AstraTest
  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:suppressions=ci/tsan-suppressions.txt"
else
  ./premake5 gmake2 > /dev/null
  make config=release AstraTest -j$jobs CC=${PARDIST_CC:-clang} CXX=${PARDIST_CXX:-clang++} > build.log 2>&1 || { tail -30 build.log; exit 1; }
  bin=bin/Release-linux-x86_64/AstraTest/AstraTest
fi
for combo in "$@"; do
  filter='ParallelRange*:ParallelPlan*:ParallelIteration*:*Parallel*'
  case "$combo" in FULL:*) filter='*'; combo=${combo#FULL:};; esac
  echo "=== $lane [$filter] $combo"
  rc=0; env $combo $bin --gtest_brief=1 --gtest_filter="$filter" > run.log 2>&1 || rc=$?
  sed "s/\x1b\[[0-9;]*[mK]//g" run.log | grep -E "^\[  (PASSED|FAILED) |FAILED  \]|ThreadSanitizer|tests ran" | head -40
  echo "exit=$rc"
done
