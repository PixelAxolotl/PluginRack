include(FetchContent)
FetchContent_Declare(nlohmann_json GIT_REPOSITORY https://github.com/nlohmann/json.git GIT_TAG 9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03)
FetchContent_MakeAvailable(nlohmann_json)
add_library(pluginrack_core STATIC src/SceneCodec.cpp src/SceneDocument.cpp src/SceneDiff.cpp src/SceneValidator.cpp src/MixerEngine.cpp src/InsertChain.cpp src/SceneAvailability.cpp src/Meters.cpp src/WavWriter.cpp src/StreamingWav.cpp src/Recorder.cpp src/OfflineRenderer.cpp src/EqEngine.cpp src/Fft.cpp src/DynamicsEffect.cpp src/MultibandEffect.cpp src/DeEsserEffect.cpp src/LimiterEffect.cpp src/GeneratorEffect.cpp src/AutoTrim.cpp src/FeedbackSuppressorEffect.cpp src/SpectralDenoiserEffect.cpp src/DelayEffect.cpp src/ReverbEffect.cpp src/SaturationEffect.cpp src/SaturationMeter.cpp src/EffectVisuals.cpp src/TraceData.cpp src/DeviceCache.cpp src/AudioDeviceProbe.cpp src/RecordingScanner.cpp src/WavReader.cpp src/FilePlayer.cpp src/EffectPresets.cpp src/UserPresets.cpp src/Support.cpp src/RecordingRecovery.cpp)
add_library(pluginrack::core ALIAS pluginrack_core)
target_include_directories(pluginrack_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pluginrack_core PUBLIC nlohmann_json::nlohmann_json)
# MSVC gets its native warning set; other compilers need their own flags or
# the "flags" become input files and the core cannot configure at all.
if(MSVC)
    target_compile_options(pluginrack_core PRIVATE /W4 /WX)
else()
    target_compile_options(pluginrack_core PRIVATE -Wall -Wextra)
    # GCC may fuse a product and a sum into one step that rounds once, where the
    # processor allows it, and picks which product differently from one form of a
    # filter to the next. The sound would depend on the compiler then. PUBLIC,
    # because the filters are in headers.
    target_compile_options(pluginrack_core PUBLIC -ffp-contract=off)
endif()
