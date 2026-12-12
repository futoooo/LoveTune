cmake_minimum_required(VERSION 3.22)
project(LoveTune VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG 8.0.8 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(LoveTune
  PRODUCT_NAME "LoveTune"
  COMPANY_NAME "MyStudio"
  PLUGIN_MANUFACTURER_CODE Mystu
  PLUGIN_CODE Lvtn
  FORMATS VST3
  VST3_CATEGORIES Fx "Pitch Shift")

target_sources(LoveTune PRIVATE src/Plugin.cpp)
target_compile_definitions(LoveTune PUBLIC
  JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(LoveTune PRIVATE juce::juce_audio_utils
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)
