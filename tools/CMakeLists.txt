add_executable(pluginrack-render render_cli/main.cpp)
target_link_libraries(pluginrack-render PRIVATE pluginrack::core)

# The fixtures keep their original schema versions on purpose (unity-440 is
# schema 1, the rest 19): they double as legacy-load coverage for the current
# schema-20 reader. Regenerate them only if a migration test needs it.
foreach(soak_scene unity-440 soak-bus soak-chain)
    add_test(NAME pluginrack_render_soak_${soak_scene}
             COMMAND $<TARGET_FILE:pluginrack-render>
                     "${CMAKE_SOURCE_DIR}/tests/fixtures/${soak_scene}.json"
                     "${CMAKE_BINARY_DIR}/soak/${soak_scene}"
                     --seconds 10
                     --tone 440
                     --require-signal)
    set_tests_properties(pluginrack_render_soak_${soak_scene}
                         PROPERTIES TIMEOUT 120)
endforeach()

# Negative gate: a muted channel renders silence, so --require-signal must
# exit 1. WILL_FAIL inverts the result: the test passes only when the
# renderer correctly rejects the silent output.
add_test(NAME pluginrack_render_silence_rejected
         COMMAND $<TARGET_FILE:pluginrack-render>
                 "${CMAKE_SOURCE_DIR}/tests/fixtures/soak-silence.json"
                 "${CMAKE_BINARY_DIR}/soak/soak-silence"
                 --seconds 2
                 --tone 440
                 --require-signal)
set_tests_properties(pluginrack_render_silence_rejected
                     PROPERTIES TIMEOUT 120 WILL_FAIL TRUE)

# The only route taps the Insert row, so these pin the CLI wiring itself:
# --ignore-inserts must render the tapped dry signal (a stub factory builds
# the chains), and without the switch the active insert must refuse. Either
# test fails if main() stops passing the stub or starts rendering dry.
add_test(NAME pluginrack_render_insert_tap_bypassed
         COMMAND $<TARGET_FILE:pluginrack-render>
                 "${CMAKE_SOURCE_DIR}/tests/fixtures/insert-tap.json"
                 "${CMAKE_BINARY_DIR}/soak/insert-tap"
                 --seconds 2
                 --tone 440
                 --ignore-inserts
                 --require-signal)
set_tests_properties(pluginrack_render_insert_tap_bypassed
                     PROPERTIES TIMEOUT 120)
add_test(NAME pluginrack_render_insert_refused
         COMMAND $<TARGET_FILE:pluginrack-render>
                 "${CMAKE_SOURCE_DIR}/tests/fixtures/insert-tap.json"
                 "${CMAKE_BINARY_DIR}/soak/insert-refused"
                 --seconds 2
                 --tone 440)
set_tests_properties(pluginrack_render_insert_refused
                     PROPERTIES TIMEOUT 120 WILL_FAIL TRUE)
