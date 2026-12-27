# Builds the deliberately faulty VST3 on its own, against an external JUCE tree,
# so the child-process and editor-host self-tests can run without the Windows
# app-test target (see app/CMakeLists.txt). Used by the Linux CI job:
#   cmake -S tests/fault_plugin/standalone -B build/fault -DJUCE_DIR=<JUCE>
#   cmake --build build/fault --target pluginrack_fault_plugin_VST3
cmake_minimum_required(VERSION 3.28)
project(PluginRackFaultPlugin VERSION 1.0.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(JUCE_DIR "$ENV{JUCE_DIR}" CACHE PATH "Path to the JUCE source tree")
add_subdirectory("${JUCE_DIR}" JUCE)

juce_add_plugin(pluginrack_fault_plugin
    PRODUCT_NAME "PluginRackFault"
    COMPANY_NAME "PluginRack"
    BUNDLE_ID com.pluginrack.faultplugin
    PLUGIN_MANUFACTURER_CODE Prkt
    PLUGIN_CODE Prft
    FORMATS VST3
    IS_SYNTH FALSE
    COPY_PLUGIN_AFTER_BUILD FALSE
    VST3_CATEGORIES "Fx")
juce_generate_juce_header(pluginrack_fault_plugin)
target_sources(pluginrack_fault_plugin PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../FaultPlugin.cpp)
target_compile_definitions(pluginrack_fault_plugin PRIVATE
    JUCE_VST3_CAN_REPLACE_VST2=0 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(pluginrack_fault_plugin PRIVATE
    juce::juce_audio_utils juce::juce_audio_processors juce::juce_recommended_config_flags)
