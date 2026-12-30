include(FetchContent)
FetchContent_Declare(Catch2 GIT_REPOSITORY https://github.com/catchorg/Catch2.git GIT_TAG 9827c148c397289df17d3967692619a198032a24)
FetchContent_MakeAvailable(Catch2)
add_executable(pluginrack_tests test_scene_codec.cpp test_auto_reload.cpp test_scene_document.cpp test_scene_diff.cpp test_scene_validator.cpp test_mixer_engine.cpp test_insert_chain.cpp test_scene_availability.cpp test_meters.cpp test_offline_render.cpp test_input_mapping.cpp test_device_open_gate.cpp test_tap_delay.cpp test_capture_cursor.cpp test_eq_engine.cpp test_fft.cpp test_dsp_math.cpp test_broken_samples.cpp test_knob_noise.cpp test_dynamics_effect.cpp test_delay_target.cpp test_latency_profile.cpp test_device_type_policy.cpp test_telemetry.cpp test_asio_match.cpp test_input_delay_plan.cpp test_input_buffer_policy.cpp test_output_buffer_policy.cpp test_input_follow.cpp test_chain_order.cpp test_multiband.cpp test_deesser.cpp test_limiter.cpp test_feedback_suppressor.cpp test_spectral_denoiser.cpp test_trace_data.cpp test_render_limits.cpp test_named_section.cpp test_named_event.cpp test_crash_context.cpp test_plugin_ipc_layout.cpp test_partial_render.cpp test_insert_scrubber.cpp test_clock_failover.cpp test_device_cache.cpp test_stream_health.cpp test_audio_device_probe.cpp test_loudness.cpp test_second_window.cpp test_remote_editor_policy.cpp test_recorder.cpp test_monitor_solo.cpp test_metering_extras.cpp test_generator.cpp test_auto_trim.cpp test_delay.cpp test_reverb.cpp test_saturation.cpp test_saturation_meter.cpp test_effect_visuals.cpp test_recording_scanner.cpp test_file_player.cpp test_playback_scene.cpp test_effect_presets.cpp test_support.cpp test_safety_warnings.cpp test_safe_mode.cpp test_recording_recovery.cpp test_getting_started.cpp test_scene_history.cpp)
target_sources(pluginrack_tests PRIVATE test_autosave_policy.cpp test_backend_log_gate.cpp test_latency_tuning_policy.cpp)
target_include_directories(pluginrack_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/app/src)
# Labelled historical saves from the 1.2-2.3 tags, read by test_scene_history.cpp.
target_compile_definitions(pluginrack_tests PRIVATE
    PLUGINRACK_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/history")
target_link_libraries(pluginrack_tests PRIVATE pluginrack::core Catch2::Catch2WithMain)
include(Catch)
catch_discover_tests(pluginrack_tests)
