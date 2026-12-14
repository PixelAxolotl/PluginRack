#include <catch2/catch_test_macros.hpp>

#include "SecondWindowPolicy.h"

TEST_CASE("second window is not-main and single-open", "[second-window]") {
  CHECK(second_window::isMainWindow(true) == true);
  CHECK(second_window::isMainWindow(false) == false);
  CHECK(second_window::canOpenSecond(/*alreadyOpen=*/false) == true);
  CHECK(second_window::canOpenSecond(/*alreadyOpen=*/true) == false);
}

TEST_CASE("selection stays local, structure fans out", "[second-window-sync]") {
  CHECK(second_window::shouldFanOutStructure() == true);
  CHECK(second_window::shouldMirrorSelection() == false);
}

TEST_CASE("controller cannot overwrite saves", "[second-window-guard]") {
  CHECK(second_window::canWriteFrom(true) == true);
  CHECK(second_window::canWriteFrom(false) == false);
  CHECK(second_window::canAutosaveFrom(true) == true);
  CHECK(second_window::canAutosaveFrom(false) == false);
}

TEST_CASE("controller cannot load saves", "[second-window-guard]") {
  CHECK(second_window::canLoadSaveFrom(true) == true);
  CHECK(second_window::canLoadSaveFrom(false) == false);
}
