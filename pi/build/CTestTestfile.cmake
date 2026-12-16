# CMake generated Testfile for 
# Source directory: /home/ai-baegyounggeun/bom_builder_refactor/pi
# Build directory: /home/ai-baegyounggeun/bom_builder_refactor/pi/build
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_bus-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_common-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_interpret-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_state-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_decide-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_adapters-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_ui-b12d07c_include.cmake")
include("/home/ai-baegyounggeun/bom_builder_refactor/pi/build/test_app-b12d07c_include.cmake")
add_test([=[architecture_layers]=] "/usr/bin/cmake" "-DSOURCE_DIR=/home/ai-baegyounggeun/bom_builder_refactor/pi" "-P" "/home/ai-baegyounggeun/bom_builder_refactor/pi/tools/check_layers.cmake")
set_tests_properties([=[architecture_layers]=] PROPERTIES  _BACKTRACE_TRIPLES "/home/ai-baegyounggeun/bom_builder_refactor/pi/CMakeLists.txt;228;add_test;/home/ai-baegyounggeun/bom_builder_refactor/pi/CMakeLists.txt;0;")
