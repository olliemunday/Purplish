# UNBUILT: written without an Android NDK.
cmake_minimum_required(VERSION 3.22.1)
project(rulecheck C)

# The same source file the Linux command-line build uses.
add_library(rulecheck SHARED jni.c ${CMAKE_CURRENT_SOURCE_DIR}/../../../../rulecheck.c)
set_target_properties(rulecheck PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(rulecheck PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../..)
target_compile_definitions(rulecheck PRIVATE RULECHECK_NO_MAIN)
target_compile_options(rulecheck PRIVATE -Wall -Wextra -fsigned-char)
target_link_options(rulecheck PRIVATE -Wl,-z,max-page-size=16384)
