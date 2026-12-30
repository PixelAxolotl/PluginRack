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
    src/AudioEngineRecord.cpp
    src/AudioEnginePlayback.cpp
    src/AutosavePolicy.h
    src/ChannelStrip.cpp
    src/ChannelStrip.h
    src/ConsoleLookAndFeel.cpp
    src/ConsoleLookAndFeel.h
    src/CrashContext.h
    src/DeviceBackend.h
    src/DialogOwner.cpp
    src/DialogOwner.h
    src/DeviceControl.cpp
    src/DeviceControl.h
    src/DeviceMenu.cpp
    src/DeviceOpenGate.h
    src/DefaultRig.h
    src/EffectEdits.h
    src/OpenEffectWindows.h
    src/InsertHost.h
    src/EffectGraphs.cpp
    src/EffectGraphs.h
    src/InsertMiniView.cpp
    src/InsertMiniView.h
    src/IoView.cpp
    src/IoView.h
    src/LatencyBudgetView.h
    src/PageHeader.h
    src/PresetSelector.cpp
    src/PresetSelector.h
    src/PatchView.cpp
    src/PatchView.h
    src/DiskScan.h
    src/PlaybackBar.h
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
    src/SpectrumWindow.cpp
    src/SpectrumWindow.h
    src/Main.cpp
    src/MainComponent.cpp
    src/MainComponent.h
    src/MixerComponent.cpp
    src/MixerComponent.h
    src/NativeChrome.cpp
    src/NativeChrome.h
    src/NativeThumbnail.cpp
    src/NativeThumbnail.h
    src/ParameterMetadata.cpp
    src/ParameterMetadata.h
    src/PluginHost.cpp
    src/ParameterEvents.h
    src/PluginHost.h
    src/PluginHostIpc.h
    src/PluginIpcLayout.h
    src/PluginProcessHost.h
    src/RestrictedHost.h
    src/PluginUiHost.h
    src/UiParamListener.h
    src/PluginUiHostClient.h
    src/PluginLibrary.cpp
    src/WasapiLoopbackCapture.cpp
    src/WindowsEndpointFormat.cpp
    src/PluginLibrary.h
    src/PluginMenu.cpp
    src/PluginMenu.h
    src/PluginKnobWatcher.cpp
    src/PluginKnobWatcher.h
    src/RackView.cpp
    src/RackView.h
    src/PatchesView.cpp
    src/PatchesView.h
    src/SafetyStatus.cpp
    src/SafetyStatus.h
    src/StripDialog.cpp
    src/StripDialog.h
    src/SavesView.cpp
    src/SavesView.h
    src/RecordView.cpp
    src/RecordView.h
    src/SceneBridge.cpp
    src/SceneBridge.h
    src/SafeMode.h
    src/SideChainBar.cpp
    src/SideChainBar.h
    src/ShowingWatcher.h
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
    src/AutoTrimButton.cpp
    src/AutoTrimButton.h
    src/GeneratorWindow.cpp
    src/GeneratorWindow.h
    src/SpectralDenoiserWindow.cpp
    src/SpectralDenoiserWindow.h
    src/SaturationWindow.cpp
    src/SaturationWindow.h
    src/ReverbWindow.cpp
    src/ReverbWindow.h
    src/DelayWindow.cpp
    src/DelayWindow.h
    src/Theme.cpp
    src/Theme.h
    src/ValueEditSlider.cpp
    src/ValueEditSlider.h
    src/WasapiLoopbackCapture.h
    src/WasapiLoopbackNames.h
    src/WindowsEndpointFormat.h
    src/WrappedLabel.h)

target_compile_features(pluginrack_app PRIVATE cxx_std_20)
target_compile_definitions(pluginrack_app PRIVATE
    PLUGINRACK_VERSION="${PROJECT_VERSION}"
    PLUGINRACK_DISPLAY_VERSION="${PLUGINRACK_DISPLAY_VERSION}"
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

# The Linux DSP child pumps JUCE's message queue by hand from RestrictedHost
# (Windows pumps Win32 messages instead), which needs the modal-loop API.
if(NOT WIN32)
    target_compile_definitions(pluginrack_app PRIVATE JUCE_MODAL_LOOPS_PERMITTED=1)
endif()

# Plugin crash isolation: the child-process DSP host (PluginProcessHost,
# RestrictedHost) and the out-of-process editor host (PluginUiHost) build
# everywhere; the editor host embeds windows through Win32 or X11.
target_sources(pluginrack_app PRIVATE
    src/PluginProcessHost.cpp
    src/RestrictedHost.cpp)
target_sources(pluginrack_app PRIVATE
    src/PluginUiHost.cpp
    src/PluginUiHostClient.cpp)
if(NOT WIN32)
    # JACK (and PipeWire's JACK layer) is optional: JUCE needs the client
    # header at compile time and loads the library at run time.
    include(CheckIncludeFile)
    check_include_file("jack/jack.h" PLUGINRACK_HAVE_JACK_HEADER)
    if(PLUGINRACK_HAVE_JACK_HEADER)
        target_compile_definitions(pluginrack_app PRIVATE JUCE_JACK=1)
    endif()
    # Per-app capture talks to PipeWire directly. It is optional: without
    # libpipewire the loopback type stays an empty stub.
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(PLUGINRACK_PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
    endif()
    if(PLUGINRACK_PIPEWIRE_FOUND)
        target_sources(pluginrack_app PRIVATE src/PipewireAppCapture.cpp)
        target_compile_definitions(pluginrack_app PRIVATE PLUGINRACK_HAVE_PIPEWIRE=1)
        target_link_libraries(pluginrack_app PRIVATE PkgConfig::PLUGINRACK_PIPEWIRE)
        message(STATUS "PluginRack: PipeWire found, Linux per-app capture enabled")
    else()
        message(STATUS "PluginRack: libpipewire-0.3 not found, Linux per-app capture disabled")
    endif()
    # The editor host embeds the plugin's window through X11 (UiWindowX11.cpp).
    find_package(X11 REQUIRED)
    target_sources(pluginrack_app PRIVATE src/UiWindowX11.cpp src/UiWindowX11.h)
    target_link_libraries(pluginrack_app PRIVATE X11::X11)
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
    # ActivateAudioInterfaceAsync (per-app loopback capture).
    target_link_libraries(pluginrack_app PRIVATE mmdevapi)
    # DWMWA_USE_IMMERSIVE_DARK_MODE for native Windows titlebar theming.
    target_link_libraries(pluginrack_app PRIVATE dwmapi)
endif()

if(MSVC)
    target_compile_options(pluginrack_app PRIVATE /W4 /WX)
    target_compile_options(pluginrack_app PRIVATE /utf-8)
    # Keep symbols in every configuration: a crash report only names the module
    # and a code offset, and resolving it needs the matching PDB. The build
    # script copies PluginRack.pdb next to the exe. The compiler embeds them in
    # each object (/Z7) and the linker writes the PDB: parallel compiles do not
    # queue for one shared file, and a compiler cache can store the objects.
    # Let the linker drop unreferenced code and fold identical COMDATs so the
    # release binary stays lean.
    set_target_properties(pluginrack_app PROPERTIES MSVC_DEBUG_INFORMATION_FORMAT Embedded)
    target_link_options(pluginrack_app PRIVATE /DEBUG /OPT:REF /OPT:ICF)
endif()

# Source options come after the target's, so these replace JUCE's /Ox or -O3.
if(PLUGINRACK_SMALL_UI)
    foreach(module core cryptography data_structures events graphics gui_basics gui_extra)
        file(GLOB pluginrack_small_sources
            "${JUCE_DIR}/modules/juce_${module}/*.cpp"
            "${JUCE_DIR}/modules/juce_${module}/*.c")
        set_property(SOURCE ${pluginrack_small_sources} APPEND PROPERTY
            COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/O1,-Os>")
    endforeach()
endif()

# JUCE's module sources must not see JuceHeader.h before their own code, so they
# stay out of the precompiled header; only PluginRack's own sources use it. C++
# only: JUCE also adds a few C files, which cannot include it.
if(PLUGINRACK_PCH)
    file(GLOB pluginrack_juce_sources "${JUCE_DIR}/modules/*/*.cpp")
    set_source_files_properties(${pluginrack_juce_sources}
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    target_precompile_headers(pluginrack_app PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:<JuceHeader.h$<ANGLE-R>>")
endif()

# The core suite never runs app code. This target links JUCE and Catch2 so
# app behaviour is executed against the real engine. Off by default because it
# adds a second JUCE application to configure.
option(PLUGINRACK_BUILD_APP_TESTS "Build the JUCE-linked app test binary" OFF)
if(PLUGINRACK_BUILD_APP_TESTS AND TARGET Catch2::Catch2WithMain)
    juce_add_console_app(pluginrack_app_tests
        PRODUCT_NAME "PluginRackAppTests"
        NEEDS_WEB_BROWSER FALSE
        NEEDS_CURL FALSE)
    juce_generate_juce_header(pluginrack_app_tests)
    target_compile_definitions(pluginrack_app_tests PRIVATE PLUGINRACK_ISOLATED_TESTS=1)

    target_sources(pluginrack_app_tests PRIVATE
        tests/test_analyzer_tap.cpp
        tests/test_strip_creation.cpp
        tests/test_engine_harness.cpp
        tests/test_mono_output.cpp
        tests/test_mono_routing.cpp
        tests/test_scene_fade.cpp
        tests/test_buffer_restart.cpp
        tests/test_crash_labels.cpp
        tests/test_stream_sizing.cpp
        tests/test_device_threading.cpp
        tests/test_device_changes.cpp
        tests/test_input_stream.cpp
        tests/test_output_stream.cpp
        tests/test_recording.cpp
        tests/test_message_thread_open.cpp
        tests/test_render_stages.cpp
        tests/test_latency_readouts.cpp
        tests/test_scene_guards.cpp
        tests/test_output_device_binding.cpp
        tests/test_scene_bridge.cpp
        tests/test_scene_chain.cpp
        tests/test_level_meter.cpp
        tests/test_safety_warnings.cpp
        tests/test_parameter_metadata.cpp
        tests/test_ui_param_listener.cpp
        tests/test_staged_commit.cpp
        tests/test_safe_mode.cpp
        tests/test_wasapi_loopback_decode.cpp
        tests/test_wasapi_loopback_names.cpp
        tests/test_theme.cpp
        tests/test_live_controls.cpp
        tests/test_settings_page.cpp
        tests/test_patches_view.cpp
        tests/test_record_page.cpp
        tests/test_default_rig.cpp
        tests/test_page_return.cpp
        src/AudioEngine.cpp
        src/AudioEngineInternal.cpp
        src/AudioEngineScene.cpp
        src/AudioEngineDevices.cpp
        src/AudioEngineLatency.cpp
        src/AudioEngineRecord.cpp
        src/AudioEnginePlayback.cpp
        src/DeviceStream.cpp
        src/SceneBridge.cpp
        src/PluginHost.cpp
        src/PluginProcessHost.cpp
        src/PluginUiHostClient.cpp
        src/RestrictedHost.cpp
        src/PluginLibrary.cpp
        src/PluginMenu.cpp
        src/SafeMode.h
        src/WasapiLoopbackCapture.cpp
        src/WindowsEndpointFormat.cpp
        src/LevelMeter.cpp
        src/MeterTicker.cpp
        src/SafetyStatus.cpp
        src/SettingsView.cpp
        src/PatchesView.cpp
        src/SideChainBar.cpp
        src/TouchSlideBar.cpp
        src/DialogOwner.cpp
        src/SliderTouch.cpp
        src/ValueEditSlider.cpp
        src/ParameterMetadata.cpp
        src/Theme.cpp
        src/PatchView.cpp
        src/RecordView.cpp)

    target_compile_features(pluginrack_app_tests PRIVATE cxx_std_20)
    target_include_directories(pluginrack_app_tests PRIVATE src)
    target_compile_definitions(pluginrack_app_tests PRIVATE
        JUCE_STANDALONE_APPLICATION=1
        JUCE_MODAL_LOOPS_PERMITTED=1
        JUCE_PLUGINHOST_VST3=1
        JUCE_VST3_HOST_CROSS_PLATFORM_UID=1
        JUCE_USE_CURL=0
        JUCE_WEB_BROWSER=0)
    if(EXISTS "${JUCE_DIR}/modules/juce_audio_devices/native/asio/iasiodrv.h")
        target_compile_definitions(pluginrack_app_tests PRIVATE JUCE_ASIO=1)
    endif()
    target_link_libraries(pluginrack_app_tests PRIVATE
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
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
        Catch2::Catch2WithMain)

    if(PLUGINRACK_PCH)
        target_precompile_headers(pluginrack_app_tests PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:<JuceHeader.h$<ANGLE-R>>")
    endif()

    if(MSVC)
        target_compile_options(pluginrack_app_tests PRIVATE /W4 /WX /utf-8)
        target_link_libraries(pluginrack_app_tests PRIVATE userenv psapi mmdevapi)
    endif()

    # A single ctest entry: one command that runs every app behaviour test, so
    # CI does not depend on how the console-app artefact path is spelled.
    add_test(NAME pluginrack_app_tests COMMAND pluginrack_app_tests)

    # Windows only from here: with the external VST3 SDK set above, this plugin
    # does not compile on Linux, where CI builds it from
    # tests/fault_plugin/standalone and runs the same diagnostics itself.
    if(WIN32)
    # Deliberately faulty VST3 for the child-DSP containment diagnostic. It is
    # built only with the app tests: the shipped app never links it, and the
    # test needs a plugin whose audio callback can fault or wedge on demand.
    juce_add_plugin(pluginrack_fault_plugin
        PRODUCT_NAME "PluginRackFault"
        COMPANY_NAME "PluginRack"
        BUNDLE_ID com.pluginrack.faultplugin
        PLUGIN_MANUFACTURER_CODE Prkt
        PLUGIN_CODE Prft
        FORMATS VST3
        IS_SYNTH FALSE
        NEEDS_MIDI_INPUT FALSE
        NEEDS_MIDI_OUTPUT FALSE
        IS_MIDI_EFFECT FALSE
        EDITOR_WANTS_KEYBOARD_FOCUS FALSE
        COPY_PLUGIN_AFTER_BUILD FALSE
        VST3_CATEGORIES "Fx")
    juce_generate_juce_header(pluginrack_fault_plugin)
    target_sources(pluginrack_fault_plugin PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../tests/fault_plugin/FaultPlugin.cpp)
    target_compile_features(pluginrack_fault_plugin PRIVATE cxx_std_20)
    # VST3-only test plugin: no VST2 release to stay parameter-compatible with.
    target_compile_definitions(pluginrack_fault_plugin PRIVATE
        JUCE_VST3_CAN_REPLACE_VST2=0)
    target_link_libraries(pluginrack_fault_plugin PRIVATE
        juce::juce_audio_utils
        juce::juce_audio_processors
        juce::juce_recommended_config_flags)

    # Everything the containment tests below run. The app tests never load the
    # fault plugin, so they do not build it. The plugin stays out of the app.
    add_custom_target(pluginrack_containment_tests
        DEPENDS pluginrack_app pluginrack_fault_plugin_VST3)

    # Executed containment tests: crash and wedge inside the plugin's audio
    # callback. Each must leave the insert dry, the parent alive, and every
    # block inside the IPC deadline. Exit code 1 on regression.
    set(fault_plugin_bundle
        "${CMAKE_BINARY_DIR}/app/pluginrack_fault_plugin_artefacts/$<CONFIG>/VST3/PluginRackFault.vst3")
    foreach(fault_mode crash hang)
        add_test(NAME pluginrack_child_fault_${fault_mode}
                 COMMAND ${CMAKE_COMMAND} -E env
                         PLUGINRACK_ENABLE_DIAGNOSTICS=1
                         "PLUGINRACK_TEST_FAULT=${fault_mode}"
                         $<TARGET_FILE:pluginrack_app>
                         --test-child-fault "${fault_plugin_bundle}")
        set_tests_properties(pluginrack_child_fault_${fault_mode}
                             PROPERTIES TIMEOUT 120 LABELS "fault-containment")
    endforeach()
    # Side-chain key containment test: the fault plugin's "sidechain" mode
    # copies the key bus to its outputs, proving the child renders the key.
    # PLUGINRACK_ENABLE_DIAGNOSTICS=1 is required by the diagnostics gate in
    # Main.cpp; PLUGINRACK_TEST_FAULT=sidechain selects the mode in the child.
    add_test(NAME pluginrack_child_sidechain
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     "PLUGINRACK_TEST_FAULT=sidechain"
                     $<TARGET_FILE:pluginrack_app>
                     --test-child-sidechain "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_child_sidechain
                         PROPERTIES TIMEOUT 120 LABELS "fault-containment")
    # Child live-latency diagnostic: the fault plugin's "latency" mode raises
    # its reported latency at the trigger block, so the parent must notice from
    # the per-block header and expose the new value without a reload.
    add_test(NAME pluginrack_child_latency
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     "PLUGINRACK_TEST_FAULT=latency"
                     $<TARGET_FILE:pluginrack_app>
                     --test-child-latency "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_child_latency
                         PROPERTIES TIMEOUT 120 LABELS "fault-containment")
    # Child parameter-metadata diagnostic: the child reports its parameter
    # list over the control channel; the diagnostic requires a non-empty name
    # and a normalised default on at least one entry.
    # PLUGINRACK_ENABLE_DIAGNOSTICS=1 is required by the diagnostics gate in
    # Main.cpp.
    add_test(NAME pluginrack_child_parameters
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     $<TARGET_FILE:pluginrack_app>
                     --test-child-parameters "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_child_parameters
                         PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    # Chunked metadata: 2,048 long-named parameters cannot fit one 1 MiB
    # payload, so the parent must request and assemble multiple chunks.
    add_test(NAME pluginrack_child_parameters_many
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     PLUGINRACK_TEST_MANY_PARAMS=1
                     $<TARGET_FILE:pluginrack_app>
                     --test-child-parameters-many "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_child_parameters_many
                         PROPERTIES TIMEOUT 120 LABELS "fault-containment")
    # UI host embed diagnostic: the fault plugin gains a generic editor so the
    # out-of-process host has a real window to embed; the app checks
    # GetParent(editorHwnd) against a hidden test window.
    add_test(NAME pluginrack_ui_host_embed
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-embed "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_embed
                         PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    # Isolated editor parameter relay: the UI host applies a pushed edit to
    # its instance and its listener echoes it back over the toApp ring.
    add_test(NAME pluginrack_ui_host_param
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-param "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_param
                         PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    add_test(NAME pluginrack_ui_host_slow_state
             COMMAND ${CMAKE_COMMAND} -E env PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     PLUGINRACK_TEST_FAULT=slow_state $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-param "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_slow_state PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    # UI host fault containment: the fault plugin's editor_crash kills the UI
    # host during startup and editor_hang wedges it there. Each run must leave
    # the app alive with no UI host process remaining. Exit code 1 on
    # regression. PLUGINRACK_TEST_FAULT selects the editor mode in the host.
    foreach(ui_fault editor_crash editor_hang)
        add_test(NAME pluginrack_ui_host_fault_${ui_fault}
                 COMMAND ${CMAKE_COMMAND} -E env
                         PLUGINRACK_ENABLE_DIAGNOSTICS=1
                         "PLUGINRACK_TEST_FAULT=${ui_fault}"
                         $<TARGET_FILE:pluginrack_app>
                         --test-ui-host-fault "${fault_plugin_bundle}")
        set_tests_properties(pluginrack_ui_host_fault_${ui_fault}
                             PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    endforeach()
    # Isolated editor audio visualisation: the app publishes pre-insert stereo
    # blocks through the real UI host client and requires the editor-only
    # instance to process them while shown, and to stay silent while hidden.
    add_test(NAME pluginrack_ui_host_audio
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-audio "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_audio
                         PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    # Isolated editor lifecycle: hiding, polling and closing a slow editor while
    # it loads must neither block the message thread nor lose the editor.
    add_test(NAME pluginrack_ui_host_lifecycle
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_ENABLE_DIAGNOSTICS=1
                     PLUGINRACK_TEST_FAULT=slow_editor
                     $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-lifecycle "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_lifecycle
                         PROPERTIES TIMEOUT 60 LABELS "fault-containment")
    get_property(app_tests DIRECTORY PROPERTY TESTS)
    list(FILTER app_tests INCLUDE REGEX "^pluginrack_(child_|ui_host_)")
    set_tests_properties(${app_tests} PROPERTIES ENVIRONMENT "PLUGINRACK_ISOLATED_TESTS=1")
    endif() # WIN32
elseif(PLUGINRACK_BUILD_APP_TESTS)
    message(WARNING "PLUGINRACK_BUILD_APP_TESTS ignored: Catch2 is not available")
endif()
