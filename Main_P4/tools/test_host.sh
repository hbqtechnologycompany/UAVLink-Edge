#!/usr/bin/env bash
# Run the portable tests on Linux or WSL without ESP-IDF or a connected board.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(mktemp -d)
trap 'rm -rf -- "$build"' EXIT

run_test() {
    local name=$1
    shift
    printf '\n[%s]\n' "$name"
    "${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Werror -I main -I components/mavlink/include \
        "tools/test_$name.cpp" "$@" -o "$build/$name"
    "$build/$name"
}

run_test edge_control main/edge_control.cpp main/edge_safety.cpp main/edge_replay.cpp \
    main/rover_controller.cpp main/drone_controller.cpp
run_test mission_planner main/mission_planner.cpp
px4=components/px4_ekf2
run_test imu_integral -isystem "$px4/shim" -isystem "$px4/px4" -isystem "$px4/px4/lib" \
    -isystem "$px4/px4/lib/matrix" -include px4_platform_common/defines.h
run_test ekf_lite main/ekf_lite.cpp
run_test nav_arch main/gnss_nav.cpp main/cloud_fsm.cpp
run_test wifi_qos main/wifi_qos.cpp
run_test video_adapt main/video_adapt.cpp
