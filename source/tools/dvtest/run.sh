#!/bin/sh
# PC round-trip test of the P25 / NXDN / M17 code: sh tools/dvtest/run.sh
set -e
cd "$(dirname "$0")"
g++ -std=gnu++17 -O1 -w -Istub -I../../include -I../../src -o test_dv.exe test_dv.cpp ../../src/dv/*.cpp ../../src/vendor/*.cpp
./test_dv.exe
