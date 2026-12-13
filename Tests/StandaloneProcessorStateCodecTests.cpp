// StandaloneProcessorStateCodec (OTSS) tests.
// Covers v3 roundtrip, released v2 decoding, and transactional rejection.

#include "../Source/Plugin/StandaloneProcessorStateCodec.h"

#include <cstdio>
#include <cstring>

#include "TestAssert.h"

using namespace OpenTune;

namespace {

juce::MemoryBlock makeV2Payload(int numerator = 7, int denominator = 8)
{
    juce::MemoryBlock payload;
    juce::MemoryOutputStream output(payload, false);
    output.writeInt(static_cast<int>(StandaloneProcessorStateCodec::kMagic));
    output.writeInt(StandaloneProcessorStateCodec::kLegacyVersion2);
    output.writeDouble(123.5);
    output.writeInt(numerator);
    output.writeInt(denominator);
    output.writeDouble(2.5); // released timeline zoom, intentionally discarded
    output.writeInt(144);
    output.flush();
    return payload;
}

void testV3RoundTrip()
{
    StandaloneProcessorSettings settings;
    settings.bpm = 123.5;
    settings.timeSigNumerator = 7;
    settings.timeSigDenominator = 8;
    settings.uiZoomPercent = 125;
    settings.trackHeight = 144;

    const auto encoded = StandaloneProcessorStateCodec::encode(settings);
    StandaloneProcessorSettings decoded;
    juce::String error;
    check(StandaloneProcessorStateCodec::decode(
              encoded.getData(), static_cast<int>(encoded.getSize()), decoded, error),
          "v3 payload decodes");
    check(error.isEmpty(), "v3 decode has no error");
    check(decoded.bpm == settings.bpm
              && decoded.timeSigNumerator == settings.timeSigNumerator
              && decoded.timeSigDenominator == settings.timeSigDenominator
              && decoded.uiZoomPercent == settings.uiZoomPercent
              && decoded.trackHeight == settings.trackHeight,
          "v3 settings roundtrip");
}

void testV2Decode()
{
    const auto payload = makeV2Payload();
    StandaloneProcessorSettings decoded;
    juce::String error;
    check(StandaloneProcessorStateCodec::decode(
              payload.getData(), static_cast<int>(payload.getSize()), decoded, error),
          "v2 payload decodes");
    check(decoded.bpm == 123.5
              && decoded.timeSigNumerator == 7
              && decoded.timeSigDenominator == 8
              && decoded.uiZoomPercent == 100
              && decoded.trackHeight == 144,
          "v2 settings preserve fields and discard legacy zoom");
}

void checkRejected(const juce::MemoryBlock& payload, const char* message)
{
    StandaloneProcessorSettings preserved{88.0, 3, 4, 90, 99};
    juce::String error;
    check(!StandaloneProcessorStateCodec::decode(
              payload.getData(), static_cast<int>(payload.getSize()), preserved, error), message);
    check(error.isNotEmpty(), "rejection reports a decode error");
    check(preserved.bpm == 88.0
              && preserved.timeSigNumerator == 3
              && preserved.timeSigDenominator == 4
              && preserved.uiZoomPercent == 90
              && preserved.trackHeight == 99,
          "rejection leaves output untouched");
}

void testInvalidLengthsAreTransactional()
{
    for (auto payload : {makeV2Payload(), StandaloneProcessorStateCodec::encode({})}) {
        checkRejected(juce::MemoryBlock(payload.getData(), 8), "header alone is rejected");
        checkRejected(juce::MemoryBlock(payload.getData(), payload.getSize() - 1),
                      "one missing byte is rejected");
        payload.append("x", 1);
        checkRejected(payload, "one trailing byte is rejected");
    }
}

void testInvalidSignaturesAreTransactional()
{
    const int signatures[][2] = {{65, 4}, {4, 3}, {0, 4}, {4, 0}, {4, 128}};
    for (const auto& [numerator, denominator] : signatures) {
        checkRejected(makeV2Payload(numerator, denominator), "v2 invalid signature is rejected");
        checkRejected(StandaloneProcessorStateCodec::encode({123.5, numerator, denominator}),
                      "v3 invalid signature is rejected");
    }
}

void testUnknownVersionIsTransactional()
{
    auto unknownVersion = StandaloneProcessorStateCodec::encode({});
    const int version = 99;
    std::memcpy(static_cast<char*>(unknownVersion.getData()) + 4, &version, sizeof(version));
    checkRejected(unknownVersion, "unknown version is rejected");
}

} // namespace

int main()
{
    testV3RoundTrip();
    testV2Decode();
    testInvalidLengthsAreTransactional();
    testInvalidSignaturesAreTransactional();
    testUnknownVersionIsTransactional();

    if (failures == 0) {
        std::puts("All StandaloneProcessorStateCodec tests passed.");
        return 0;
    }

    std::fprintf(stderr, "%d test(s) FAILED.\n", failures);
    return 1;
}
