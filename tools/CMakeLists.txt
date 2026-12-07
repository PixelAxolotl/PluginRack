add_executable(pluginrack-render render_cli/main.cpp)
target_link_libraries(pluginrack-render PRIVATE pluginrack::core)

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
