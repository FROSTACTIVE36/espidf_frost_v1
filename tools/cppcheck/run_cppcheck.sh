#!/usr/bin/env bash
# Static analysis of the firmware sources with cppcheck (tested with 2.22).
#
#   tools/cppcheck/run_cppcheck.sh            # from the repository root
#
# A clean run prints nothing and exits 0. Any finding exits 1.
#
# --include adds stand-ins for ESP-IDF macros cppcheck cannot see (see
# esp_idf_stubs.h). --inline-suppr honours the "cppcheck-suppress" comments
# in main/, each of which says why that finding is a false positive.
set -euo pipefail
cd "$(dirname "$0")/../.."

exec "${CPPCHECK:-cppcheck}" \
    --enable=warning,style,performance,portability \
    --inconclusive \
    --std=c++17 \
    --language=c++ \
    --inline-suppr \
    --include=tools/cppcheck/esp_idf_stubs.h \
    --error-exitcode=1 \
    --quiet \
    main/*.cpp
