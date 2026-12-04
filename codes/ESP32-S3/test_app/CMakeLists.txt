cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "../components")
set(TEST_COMPONENTS "abuf" "adec" "ai2s" "pipeline" "asrc")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(symphony_test_app)