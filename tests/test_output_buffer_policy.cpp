#include <catch2/catch_test_macros.hpp>

#include <iterator>

#include <pluginrack/OutputBufferPolicy.h>

namespace {

const int kSharedSizes[] = {480, 960, 1440};

} // namespace

TEST_CASE("Auto picks the smallest size the endpoint advertises", "[latency][output]") {
    // The bug: Auto kept whatever the driver defaulted to, which was 960 on one
    // launch and 480 on the next for the same device.
    CHECK(pluginrack::smallestSupportedBufferSize(kSharedSizes, 960, 0) == 480);
    CHECK(pluginrack::smallestSupportedBufferSize(kSharedSizes, 480, 0) == 480);

    const int onlyBig[] = {960};
    CHECK(pluginrack::smallestSupportedBufferSize(onlyBig, 960, 0) == 960);
}

TEST_CASE("an explicit request is never overridden", "[latency][output]") {
    CHECK(pluginrack::smallestSupportedBufferSize(kSharedSizes, 960, 256) == 256);
    CHECK(pluginrack::smallestSupportedBufferSize(kSharedSizes, 960, 1024) == 1024);
}

TEST_CASE("a device that publishes nothing keeps its current size", "[latency][output]") {
    CHECK(pluginrack::smallestSupportedBufferSize({}, 600, 0) == 600);
    const int invalid[] = {0, -1};
    CHECK(pluginrack::smallestSupportedBufferSize(invalid, 600, 0) == 600);
}

TEST_CASE("Auto never picks below 32 or above 4096", "[latency][output]") {
    // An ASIO driver advertising 16 must leave Auto at 32.
    const int withTiny[] = {16, 32, 64, 256};
    CHECK(pluginrack::smallestSupportedBufferSize(withTiny, 16, 0) == 32);
    CHECK(pluginrack::smallestSupportedBufferSize(withTiny, 256, 0) == 32);

    const int edges[] = {31, 32, 4096, 4097};
    CHECK(pluginrack::smallestSupportedBufferSize(edges, 4097, 0) == 32);
    const int topEdge[] = {4096, 4097};
    CHECK(pluginrack::smallestSupportedBufferSize(topEdge, 4097, 0) == 4096);
}

TEST_CASE("Auto keeps the current size when no advertised size is in range", "[latency][output]") {
    // JACK pins its server period: Auto must not ask for a size it does not offer.
    const int onlyTiny[] = {16};
    CHECK(pluginrack::smallestSupportedBufferSize(onlyTiny, 16, 0) == 16);
    const int onlyHuge[] = {8192};
    CHECK(pluginrack::smallestSupportedBufferSize(onlyHuge, 8192, 0) == 8192);
    const int outsideOnly[] = {16, 8192};
    CHECK(pluginrack::smallestSupportedBufferSize(outsideOnly, 8192, 0) == 8192);
    CHECK(pluginrack::smallestSupportedBufferSize(outsideOnly, 16, 0) == 16);
    CHECK(pluginrack::smallestSupportedBufferSize(outsideOnly, 0, 0) == 0);
}

TEST_CASE("an explicit 16 is honoured", "[latency][output]") {
    const int withTiny[] = {16, 32, 256};
    CHECK(pluginrack::smallestSupportedBufferSize(withTiny, 32, 16) == 16);
    CHECK(pluginrack::smallestSupportedBufferSize(withTiny, 32, 8192) == 8192);
    CHECK(pluginrack::kMinManualBufferSize == 16);
    CHECK(pluginrack::kAutoMinBufferSize == 32);
}

TEST_CASE("remembered sizes outside the Auto range are not reused", "[latency][output]") {
    CHECK(pluginrack::reusableRememberedBufferSize(16) == 0);
    CHECK(pluginrack::reusableRememberedBufferSize(0) == 0);
    CHECK(pluginrack::reusableRememberedBufferSize(32) == 32);
    CHECK(pluginrack::reusableRememberedBufferSize(480) == 480);
    CHECK(pluginrack::reusableRememberedBufferSize(4096) == 4096);
    CHECK(pluginrack::reusableRememberedBufferSize(4097) == 0);
    CHECK_FALSE(pluginrack::isAutoBufferSize(16));
    CHECK(pluginrack::isAutoBufferSize(32));
}

TEST_CASE("the UI list offers the manual sizes and shares the limits", "[latency][output]") {
    REQUIRE(std::size(pluginrack::kUiBufferSizes) > 0);
    CHECK(pluginrack::kUiBufferSizes[0] == pluginrack::kMinManualBufferSize);
    CHECK(pluginrack::kUiBufferSizes[std::size(pluginrack::kUiBufferSizes) - 1] ==
          pluginrack::kMaxBufferSize);
}
