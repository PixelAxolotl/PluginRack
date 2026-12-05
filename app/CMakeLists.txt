add_subdirectory("${JUCE_DIR}" "${CMAKE_BINARY_DIR}/juce")
juce_set_vst3_sdk_path("${VST3_SDK_DIR}")

juce_add_gui_app(pluginrack_app
    PRODUCT_NAME "PluginRack"
    BUNDLE_ID com.pluginrack.app
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo_dark_256.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo_dark_32.png"
    MICROPHONE_PERMISSION_ENABLED TRUE
    NEEDS_WEB_BROWSER FALSE
    NEEDS_CURL FALSE)

juce_add_binary_data(pluginrack_logo
    NAMESPACE AppLogos
    HEADER_NAME AppLogos.h
    SOURCES
        assets/logo_dark.png
        assets/logo_light.png)

juce_generate_juce_header(pluginrack_app)

target_sources(pluginrack_app PRIVATE
    src/AudioEngine.cpp
    src/AudioEngine.h
    src/AudioEngineInternal.cpp
    src/AudioEngineInternal.h
    src/AudioEngineScene.cpp
    src/AudioEngineDevices.cpp
    src/AudioEngineLatency.cpp
    src/ChannelStrip.cpp
    src/ChannelStrip.h
    src/ConsoleLookAndFeel.cpp
    src/ConsoleLookAndFeel.h
    src/CrashContext.h
    src/DeviceBackend.h
    src/DeviceControl.cpp
    src/DeviceControl.h
    src/DeviceMenu.cpp
    src/DeviceOpenGate.h
    src/EffectEdits.h
    src/InsertHost.h
    src/InsertMiniView.cpp
    src/InsertMiniView.h
    src/IoView.cpp
    src/IoView.h
    src/LatencyBudgetView.h
    src/PageHeader.h
    src/RealtimeThread.h
    src/DeviceMenu.h
    src/DynamicsWindow.cpp
    src/DynamicsWindow.h
    src/DynamicsCurveComponent.cpp
    src/DynamicsCurveComponent.h
    src/DeviceStream.cpp
    src/DeviceStream.h
    src/EQCurveComponent.cpp
    src/EQCurveComponent.h
    src/EQWindow.cpp
    src/EQWindow.h
    src/LevelMeter.cpp
    src/LevelMeter.h
    src/MeterTicker.cpp
    src/MeterTicker.h
    src/Main.cpp
    src/MainComponent.cpp
    src/MainComponent.h
    src/MixerComponent.cpp
    src/MixerComponent.h
    src/NativeThumbnail.cpp
    src/NativeThumbnail.h
    src/PluginHost.cpp
    src/PluginHost.h
    src/PluginHostIpc.h
    src/PluginIpcLayout.h
    src/PluginProcessHost.cpp
    src/PluginProcessHost.h
    src/RestrictedHost.cpp
    src/RestrictedHost.h
    src/PluginLibrary.cpp
    src/PluginLibrary.h
    src/PluginMenu.cpp
    src/PluginMenu.h
    src/PluginKnobWatcher.cpp
    src/PluginKnobWatcher.h
    src/RackView.cpp
    src/RackView.h
    src/PatchesView.cpp
    src/PatchesView.h
    src/StripDialog.cpp
    src/StripDialog.h
    src/SavesView.cpp
    src/SavesView.h
    src/SceneBridge.cpp
    src/SceneBridge.h
    src/SideChainBar.cpp
    src/SideChainBar.h
    src/SettingsView.cpp
    src/SettingsView.h
    src/SliderTouch.cpp
    src/SliderTouch.h
    src/TouchSlideBar.cpp
    src/TouchSlideBar.h
    src/MultibandWindow.cpp
    src/MultibandWindow.h
    src/MultibandCurveComponent.cpp
    src/MultibandCurveComponent.h
    src/TraceGraphComponent.cpp
    src/TraceGraphComponent.h
    src/DeEsserWindow.cpp
    src/DeEsserWindow.h
    src/LimiterWindow.cpp
    src/FeedbackSuppressorWindow.cpp
    src/LimiterWindow.h
    src/SpectralDenoiserWindow.cpp
    src/SpectralDenoiserWindow.h
    src/ValueEditSlider.cpp
    src/ValueEditSlider.h
    src/WasapiLoopbackCapture.cpp
    src/WasapiLoopbackCapture.h
    src/WindowsEndpointFormat.cpp
    src/WindowsEndpointFormat.h
    src/WrappedLabel.h)

target_compile_features(pluginrack_app PRIVATE cxx_std_20)
target_compile_definitions(pluginrack_app PRIVATE
    JUCE_PLUGINHOST_VST=0
    JUCE_PLUGINHOST_VST3=1
    JUCE_STANDALONE_APPLICATION=1
    JUCE_USE_CURL=0
    JUCE_VST3_HOST_CROSS_PLATFORM_UID=1
    JUCE_WEB_BROWSER=0)

# ASIO support: JUCE 9 bundles the Steinberg host headers (asio.h, asiosys.h,
# iasiodrv.h) next to juce_audio_devices. When they are present enable ASIO so
# DeviceStream can try the "ASIO" type last in its fallback chain. Never vendor
# SDK binaries here; without the headers the flag stays off and the UI labels
# ASIO as unavailable.
if(EXISTS "${JUCE_DIR}/modules/juce_audio_devices/native/asio/iasiodrv.h")
    target_compile_definitions(pluginrack_app PRIVATE JUCE_ASIO=1)
endif()

target_link_libraries(pluginrack_app PRIVATE
    pluginrack_logo
    pluginrack_core
    juce::juce_audio_basics
    juce::juce_audio_devices
    juce::juce_audio_formats
    juce::juce_audio_processors
    juce::juce_audio_utils
    juce::juce_core
    juce::juce_data_structures
    juce::juce_dsp
    juce::juce_events
    juce::juce_graphics
    juce::juce_gui_basics
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)

# AppContainer profile API (RestrictedHost.cpp) lives in userenv.lib.
if(MSVC)
    target_link_libraries(pluginrack_app PRIVATE userenv)
    # --recall-probe reports PeakWorkingSetSize via GetProcessMemoryInfo.
    target_link_libraries(pluginrack_app PRIVATE psapi)
endif()

if(MSVC)
    target_compile_options(pluginrack_app PRIVATE /W4 /WX)
    target_compile_options(pluginrack_app PRIVATE /utf-8)
    # Keep symbols in every configuration: a crash report only names the module
    # and a code offset, and resolving it needs the matching PDB. The build
    # script copies PluginRack.pdb next to the exe.
    target_compile_options(pluginrack_app PRIVATE /Zi)
    target_link_options(pluginrack_app PRIVATE /DEBUG)
endif()

# The core suite never runs app code: it reads app sources as text. This target
# links JUCE and Catch2 so at least one app behaviour is executed. Off by
# default because it adds a second JUCE application to configure.
option(PLUGINRACK_BUILD_APP_TESTS "Build the JUCE-linked app test binary" OFF)
if(PLUGINRACK_BUILD_APP_TESTS AND TARGET Catch2::Catch2WithMain)
    juce_add_console_app(pluginrack_app_tests
        PRODUCT_NAME "PluginRackAppTests"
        NEEDS_WEB_BROWSER FALSE
        NEEDS_CURL FALSE)
    juce_generate_juce_header(pluginrack_app_tests)

    target_sources(pluginrack_app_tests PRIVATE
        tests/test_level_meter.cpp
        src/LevelMeter.cpp
        src/MeterTicker.cpp)

    target_compile_features(pluginrack_app_tests PRIVATE cxx_std_20)
    target_include_directories(pluginrack_app_tests PRIVATE src)
    target_compile_definitions(pluginrack_app_tests PRIVATE
        JUCE_STANDALONE_APPLICATION=1
        JUCE_USE_CURL=0
        JUCE_WEB_BROWSER=0)
    target_link_libraries(pluginrack_app_tests PRIVATE
        juce::juce_core
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
        Catch2::Catch2WithMain)

    if(MSVC)
        target_compile_options(pluginrack_app_tests PRIVATE /W4 /WX /utf-8)
    endif()

    # A single ctest entry: one command that runs every app behaviour test, so
    # CI does not depend on how the console-app artefact path is spelled.
    add_test(NAME pluginrack_app_tests COMMAND pluginrack_app_tests)
elseif(PLUGINRACK_BUILD_APP_TESTS)
    message(WARNING "PLUGINRACK_BUILD_APP_TESTS ignored: Catch2 is not available")
endif()
