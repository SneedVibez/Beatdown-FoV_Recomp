#!/bin/bash
# Regenerates gen/ from game/SLUS_211.50.split after a change to the maps or recomp/overrides.txt.
cd "$(dirname "$0")"; export PATH=/c/msys64/ucrt64/bin:$PATH
T=../beatdown_recomp/build/engine/tools/externals/bozo-externals.exe; R=../beatdown_recomp/build/engine/recompiler/bozo-recomp.exe
grep -vE "^(_?malloc(_r)?|_?free(_r)?|_?calloc(_r)?|_?realloc(_r)?|_?memalign(_r)?|_malloc_trim_r|mallinfo) " recomp/beatdown.map | cat - recomp/manual.map > recomp/all.map
"$T" game/SLUS_211.50.split gen/externals.txt --symbols recomp/all.map --overrides recomp/overrides.txt || exit 1
"$R" game/SLUS_211.50.split gen --prefix bd --files 32 --no-comments --externals gen/externals.txt --symbols recomp/all.map --overrides-take-jumps --report recomp/analysis.txt 2>&1 | tail -3
