cmake_minimum_required(VERSION 3.22)
project(ShadowCabinetLoopEngine VERSION 0.2.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(ReelLooper
  PLUGIN_MANUFACTURER_CODE Rllp PLUGIN_CODE Rl50
  FORMATS VST3 Standalone PRODUCT_NAME "Shadow Cabinet Loop Engine"
  NEEDS_MIDI_INPUT TRUE IS_SYNTH FALSE)
target_sources(ReelLooper PRIVATE Source/Plugin.cpp)
target_compile_definitions(ReelLooper PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(ReelLooper PRIVATE juce::juce_audio_utils PUBLIC juce::juce_recommended_config_flags)
