#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "ParameterMetadata.h"

namespace {

bool rejects(const juce::String& json) {
    std::vector<pluginrack::ParameterMetadata> out;
    juce::String error;
    const auto parsed = pluginrack::parseParameterMetadataJson(json, out, error);
    return !parsed && out.empty() && error.isNotEmpty();
}

} // namespace

TEST_CASE("parameter metadata parses a complete child reply") {
    const auto json = juce::String(R"([
        {"index":3,"name":"Gain","min":"0.0","max":"1.0",
         "default":0.25,"steps":100,"unit":"dB"},
        {"index":7,"name":"Mix","min":"Dry","max":"Wet",
         "default":1.0,"steps":2147483647,"unit":""}
    ])");

    std::vector<pluginrack::ParameterMetadata> out;
    juce::String error;
    REQUIRE(pluginrack::parseParameterMetadataJson(json, out, error));
    CHECK(error.isEmpty());
    REQUIRE(out.size() == 2);

    CHECK(out[0].index == 3);
    CHECK(out[0].name == "Gain");
    CHECK(out[0].minText == "0.0");
    CHECK(out[0].maxText == "1.0");
    CHECK(out[0].defaultValue == 0.25f);
    CHECK(out[0].numSteps == 100);
    CHECK(out[0].unit == "dB");

    CHECK(out[1].index == 7);
    CHECK(out[1].defaultValue == 1.0f);
    CHECK(out[1].numSteps == 2147483647);
}

TEST_CASE("parameter metadata rejects malformed child replies") {
    SECTION("not an array") {
        CHECK(rejects(R"({"index":0})"));
    }
    SECTION("entry is not an object") {
        CHECK(rejects(R"([42])"));
    }
    SECTION("index is a string") {
        CHECK(rejects(R"([{"index":"0","name":"Gain","min":"0","max":"1",
            "default":0.5,"steps":10,"unit":""}])"));
    }
    SECTION("index is negative") {
        CHECK(rejects(R"([{"index":-1,"name":"Gain","min":"0","max":"1",
            "default":0.5,"steps":10,"unit":""}])"));
    }
    SECTION("missing name") {
        CHECK(rejects(R"([{"index":0,"min":"0","max":"1",
            "default":0.5,"steps":10,"unit":""}])"));
    }
    SECTION("default is a string") {
        CHECK(rejects(R"([{"index":0,"name":"Gain","min":"0","max":"1",
            "default":"half","steps":10,"unit":""}])"));
    }
    SECTION("default is outside 0..1") {
        CHECK(rejects(R"([{"index":0,"name":"Gain","min":"0","max":"1",
            "default":1.5,"steps":10,"unit":""}])"));
    }
    SECTION("steps is negative") {
        CHECK(rejects(R"([{"index":0,"name":"Gain","min":"0","max":"1",
            "default":0.5,"steps":-1,"unit":""}])"));
    }
    SECTION("duplicate index") {
        CHECK(rejects(R"([
            {"index":0,"name":"A","min":"0","max":"1","default":0.5,"steps":10,"unit":""},
            {"index":0,"name":"B","min":"0","max":"1","default":0.5,"steps":10,"unit":""}
        ])"));
    }
    SECTION("index at the cap is rejected") {
        CHECK(rejects(R"([{"index":2048,"name":"Gain","min":"0","max":"1",
            "default":0.5,"steps":10,"unit":""}])"));
    }
    SECTION("more entries than the cap") {
        juce::Array<juce::var> list;
        for (int i = 0; i <= pluginrack::kMaxParameterMetadataEntries; ++i) {
            auto* item = new juce::DynamicObject();
            item->setProperty("index", i);
            item->setProperty("name", "Gain");
            item->setProperty("min", "0");
            item->setProperty("max", "1");
            item->setProperty("default", 0.5);
            item->setProperty("steps", 10);
            item->setProperty("unit", "");
            list.add(juce::var(item));
        }
        CHECK(rejects(juce::JSON::toString(juce::var(list), false)));
    }
    SECTION("failure leaves a populated result untouched") {
        std::vector<pluginrack::ParameterMetadata> out;
        pluginrack::ParameterMetadata existing;
        existing.index = 99;
        existing.name = "existing";
        out.push_back(existing);
        juce::String error;
        CHECK_FALSE(pluginrack::parseParameterMetadataJson(R"([{"index":0}])", out, error));
        REQUIRE(out.size() == 1);
        CHECK(out[0].index == 99);
        CHECK(out[0].name == "existing");
        CHECK(error.isNotEmpty());
    }
}

TEST_CASE("parameter metadata accepts the last valid index") {
    std::vector<pluginrack::ParameterMetadata> out;
    juce::String error;
    const auto json = juce::String("[{\"index\":")
        + juce::String(pluginrack::kMaxParameterMetadataEntries - 1)
        + R"(,"name":"Gain","min":"0","max":"1","default":0.5,"steps":10,"unit":""}])";
    REQUIRE(pluginrack::parseParameterMetadataJson(json, out, error));
    REQUIRE(out.size() == 1);
    CHECK(out[0].index == pluginrack::kMaxParameterMetadataEntries - 1);
}

TEST_CASE("parameter metadata survives non-ASCII and escaped strings") {
    auto* item = new juce::DynamicObject();
    const juce::String name = juce::CharPointer_UTF8("\xF0\x9F\x8E\x9B Gain \"A\"\n");
    item->setProperty("index", 1);
    item->setProperty("name", name);
    item->setProperty("min", juce::String::fromUTF8("\xC3\xA9"));
    item->setProperty("max", "1\\2");
    item->setProperty("default", 0.5);
    item->setProperty("steps", 10);
    item->setProperty("unit", juce::String::fromUTF8("\xC2\xB0"));
    const auto json = juce::JSON::toString(juce::var(juce::Array<juce::var>{juce::var(item)}), false);

    std::vector<pluginrack::ParameterMetadata> out;
    juce::String error;
    REQUIRE(pluginrack::parseParameterMetadataJson(json, out, error));
    REQUIRE(out.size() == 1);
    CHECK(out[0].name == name);
    CHECK(out[0].minText == juce::String::fromUTF8("\xC3\xA9"));
    CHECK(out[0].maxText == "1\\2");
    CHECK(out[0].unit == juce::String::fromUTF8("\xC2\xB0"));
}
