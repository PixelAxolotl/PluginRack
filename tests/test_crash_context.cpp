#include <catch2/catch_test_macros.hpp>

#include "CrashContext.h"

#include <string>
#include <thread>

TEST_CASE("crash label for the same insert text is stable and stored once") {
    const auto before = crash_context::labelCount();
    const char* first = crash_context::registerLabel("Vox insert 3 \"Scope.vst3\"");
    const char* second = crash_context::registerLabel("Vox insert 3 \"Scope.vst3\"");
    CHECK(first == second); // the audio thread keeps a raw pointer, so no realloc
    CHECK(crash_context::labelCount() == before + 1);

    const char* other = crash_context::registerLabel("Vox insert 4 \"Scope.vst3\"");
    CHECK(other != first);
    CHECK(std::string(other) == "Vox insert 4 \"Scope.vst3\"");
}

TEST_CASE("current render label round-trips and clears") {
    CHECK(crash_context::currentRender().empty());

    const char* label = crash_context::registerLabel("Bus insert 1 \"Scope.vst3\"");
    crash_context::setCurrentRender(label);
    CHECK(crash_context::currentRender() == "Bus insert 1 \"Scope.vst3\"");

    crash_context::clearCurrentRender();
    CHECK(crash_context::currentRender().empty());
}

TEST_CASE("the render label is per thread") {
    crash_context::clearCurrentRender();
    const char* label = crash_context::registerLabel("Vox insert 9 \"Scope.vst3\"");

    // Another thread must not see the audio thread's insert: a crash there
    // would otherwise report a plugin that was rendered somewhere else.
    bool workerSawEmpty = false;
    bool workerRoundTripped = false;
    std::thread worker([label, &workerSawEmpty, &workerRoundTripped] {
        workerSawEmpty = crash_context::currentRender().empty();
        crash_context::setCurrentRender(label);
        workerRoundTripped = crash_context::currentRender() == "Vox insert 9 \"Scope.vst3\"";
    });
    worker.join();

    CHECK(workerSawEmpty);
    CHECK(workerRoundTripped);
    CHECK(crash_context::currentRender().empty());
}
