#!/bin/bash
# Builds the Mac app of the checkout this file is in, on a Mac with or without Xcode.
set -euo pipefail
cd "$(dirname "$0")/.."
# The command line tools may have left an empty folder where clang looks for the C++ headers first.
headers=$(xcrun --show-sdk-path)/usr/include/c++/v1
export CPLUS_INCLUDE_PATH=$headers OBJCPLUS_INCLUDE_PATH=$headers
./tailrtc/scripts/build_mbedtls_min.sh
./macos/build.sh --release
