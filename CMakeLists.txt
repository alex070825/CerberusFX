cmake_minimum_required(VERSION 3.22)
project(CerberusFX VERSION 0.1.0)

include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.4)
FetchContent_MakeAvailable(JUCE)

juce_add_gui_app(CerberusFX PRODUCT_NAME "CerberusFX")

target_sources(CerberusFX PRIVATE Main.cpp)

target_compile_definitions(CerberusFX PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:CerberusFX,JUCE_PRODUCT_NAME>"
    JUCE_APPLICATION_VERSION_STRING="${CMAKE_PROJECT_VERSION}")

# For ASIO (lowest latency): download the Steinberg ASIO SDK, then
#   cmake -B build -DJUCE_ASIO=ON -DASIOSDK_DIR=C:/path/to/asiosdk
if(JUCE_ASIO)
    target_compile_definitions(CerberusFX PRIVATE JUCE_ASIO=1)
    target_include_directories(CerberusFX PRIVATE ${ASIOSDK_DIR}/common)
endif()

target_link_libraries(CerberusFX PRIVATE
    juce::juce_audio_utils
    juce::juce_dsp
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
