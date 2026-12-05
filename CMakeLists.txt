cmake_minimum_required(VERSION 3.25)
project(SunnyBoy VERSION 1.2.0)

set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
set(SMTG_ADD_VST3_HOSTING_SAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_ADD_VST3_PLUGINS_SAMPLES OFF CACHE BOOL "" FORCE)

add_subdirectory(vst3sdk)
smtg_enable_vst3_sdk()

smtg_add_vst3plugin(SunnyBoy Synth.cpp)
target_link_libraries(SunnyBoy PRIVATE sdk comctl32)
