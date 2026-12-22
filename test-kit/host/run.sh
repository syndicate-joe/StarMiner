#!/bin/sh
# Compiles and runs the cases for main/request_guard.h on this computer.
# Needs GCC or Clang with the address and undefined-behaviour sanitizers.
#
# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I "$here/../../main" "$here/test_request_guard.c" -o "$out/test_request_guard"
"$out/test_request_guard"
