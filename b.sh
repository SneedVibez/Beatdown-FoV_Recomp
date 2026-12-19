#!/bin/bash
cd "$(dirname "$0")"; export PATH=/c/msys64/ucrt64/bin:$PATH
[ -f build/build.ninja ] || cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release > build_configure.log 2>&1 || { tail -20 build_configure.log; exit 1; }
cmake --build build --target beatdown 2>&1 | grep -E "error|FAILED|undefined|warning: unused" | head -${1:-20}
