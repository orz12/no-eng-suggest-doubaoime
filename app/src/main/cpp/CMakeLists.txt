cmake_minimum_required(VERSION 3.22.1)
project(noensuggest)

add_library(noensuggest SHARED
    noensuggest_hooks.cpp
    noensuggest_jni.cpp
)

find_package(shadowhook REQUIRED CONFIG)

target_compile_features(noensuggest PRIVATE cxx_std_17)
# 保留异常展开表。英文直提会转调 libkeyboard，它的失败路径会抛异常穿过我们的帧。
target_compile_options(noensuggest PRIVATE -Wall -Wextra -fno-rtti)

target_link_libraries(noensuggest
    shadowhook::shadowhook
    log
    dl
)
