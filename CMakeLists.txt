cmake_minimum_required(VERSION 3.22)
project(MidiLogger VERSION 0.1.0)

include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(MidiLogger
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    FORMATS VST3
    PRODUCT_NAME "MidiLogger")

target_sources(MidiLogger PRIVATE Logger.cpp)

target_link_libraries(MidiLogger
    PRIVATE juce::juce_audio_utils juce::juce_audio_processors
    PUBLIC juce::juce_recommended_config_flags)

target_compile_definitions(MidiLogger PUBLIC JUCE_WEB_BROWSER=0 JUCE_VST3_CAN_REPLACE_VST2=0)
