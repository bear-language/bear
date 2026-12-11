#!/usr/bin/env bash

./scripts/test.sh
TEST_RES=$?
python3 scripts/test-cg.py
CG_RES=$?
python3 scripts/test-std.py
STD_RES=$?
python3 scripts/fuzz.py
python3 scripts/perf-test.py
PERF_RES=$?
echo
echo "(test-all.sh) summary:"
echo "(unit test) results: $TEST_RES failure(s) (scroll up for details)"
echo "(cg test) results: $CG_RES failure(s) (scroll up for details)"
echo "(std test) results: $STD_RES failure(s) (scroll up for details)"
echo "(perf test) results: $PERF_RES failure(s) (scroll up for details)"
