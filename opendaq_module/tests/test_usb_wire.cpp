/*
 * Tests for the host-side USB wire decoder.
 *
 * Deliberately dependency-free: a handful of macros instead of a test
 * framework, so the module's test target builds anywhere the module does and
 * needs nothing that the installed openDAQ SDK does not already provide.
 *
 * The golden vectors are generated from usb_framing.py. Asserting against
 * those exact bytes is what stops the C++ and Python implementations of the
 * same wire format from drifting apart.
 */

#include <daqjam_usb_module/serial_enumerator.h>
#include <daqjam_usb_module/usb_wire.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "golden_vectors.inc"

using namespace daqjam;

namespace
{

int failures = 0;
int checks = 0;
const char* currentTest = "";

void reportFailure(const char* file, int line, const std::string& what)
{
    ++failures;
    std::printf("  FAIL [%s] %s:%d\n        %s\n", currentTest, file, line, what.c_str());
}

std::string hex(const std::vector<std::uint8_t>& data, std::size_t limit = 24)
{
    std::string out;
    char buf[8];
    const std::size_t shown = data.size() < limit ? data.size() : limit;
    for (std::size_t i = 0; i < shown; ++i)
    {
        std::snprintf(buf, sizeof buf, "%02x ", data[i]);
        out += buf;
    }
    if (data.size() > shown)
        out += "... (" + std::to_string(data.size()) + " bytes)";
    return out;
}

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        ++checks;                                                              \
        if (!(cond))                                                           \
            reportFailure(__FILE__, __LINE__, "expected: " #cond);             \
    } while (false)

#define CHECK_EQ(actual, expected)                                             \
    do                                                                         \
    {                                                                          \
        ++checks;                                                              \
        const auto _a = (actual);                                              \
        const auto _e = (expected);                                            \
        if (!(_a == _e))                                                       \
            reportFailure(__FILE__,                                            \
                          __LINE__,                                            \
                          std::string(#actual) + " == " + std::to_string(_a) + \
                              ", expected " + std::to_string(_e));             \
    } while (false)

#define CHECK_BYTES(actual, expected)                                          \
    do                                                                         \
    {                                                                          \
        ++checks;                                                              \
        if ((actual) != (expected))                                            \
            reportFailure(__FILE__,                                            \
                          __LINE__,                                            \
                          std::string(#actual) + "\n          got: " +         \
                              hex(actual) + "\n     expected: " +              \
                              hex(expected));                                  \
    } while (false)

#define TEST(name)                                                             \
    currentTest = name;                                                        \
    std::printf("  %s\n", name);

std::vector<std::uint8_t> encodeCobs(const std::vector<std::uint8_t>& in)
{
    return cobsEncode(in.data(), in.size());
}

// --- CRC ----------------------------------------------------------------

void testCrcMatchesPython()
{
    TEST("crc16 matches the Python reference and the catalogue check value");
    const char* check = "123456789";
    CHECK_EQ(crc16(reinterpret_cast<const std::uint8_t*>(check), 9), GOLDEN_CRC_CHECK);
    CHECK_EQ(GOLDEN_CRC_CHECK, static_cast<std::uint16_t>(0x29B1));
    CHECK_EQ(crc16(nullptr, 0), GOLDEN_CRC_EMPTY);

    std::vector<std::uint8_t> ramp(64);
    for (std::size_t i = 0; i < ramp.size(); ++i)
        ramp[i] = static_cast<std::uint8_t>(i);
    CHECK_EQ(crc16(ramp.data(), ramp.size()), GOLDEN_CRC_RAMP64);
}

// --- COBS ---------------------------------------------------------------

void testCobsMatchesPython()
{
    TEST("cobsEncode is byte-identical to the Python reference");
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_EMPTY_IN), GOLDEN_COBS_EMPTY_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_ZERO_IN), GOLDEN_COBS_ZERO_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_TWO_ZEROS_IN), GOLDEN_COBS_TWO_ZEROS_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_ONE_IN), GOLDEN_COBS_ONE_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_RAMP256_IN), GOLDEN_COBS_RAMP256_OUT);
    // 253/254/255 bracket the 0xFF group-split boundary, where COBS
    // implementations traditionally go wrong.
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_FF253_IN), GOLDEN_COBS_FF253_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_FF254_IN), GOLDEN_COBS_FF254_OUT);
    CHECK_BYTES(encodeCobs(GOLDEN_COBS_FF255_IN), GOLDEN_COBS_FF255_OUT);
}

void testCobsRoundTrip()
{
    TEST("cobsDecode inverts cobsEncode, and output is always 0x00-free");
    const std::vector<std::vector<std::uint8_t>> cases = {
        GOLDEN_COBS_EMPTY_IN,
        GOLDEN_COBS_ZERO_IN,
        GOLDEN_COBS_TWO_ZEROS_IN,
        GOLDEN_COBS_RAMP256_IN,
        GOLDEN_COBS_FF254_IN,
        GOLDEN_COBS_FF255_IN,
    };
    for (const auto& raw : cases)
    {
        const auto encoded = encodeCobs(raw);
        for (const auto byte : encoded)
            CHECK(byte != 0x00);

        std::vector<std::uint8_t> decoded;
        CHECK(cobsDecode(encoded.data(), encoded.size(), decoded));
        CHECK_BYTES(decoded, raw);
    }
}

void testCobsRejectsMalformed()
{
    TEST("cobsDecode rejects an embedded zero and a truncated group");
    std::vector<std::uint8_t> out;
    const std::uint8_t embeddedZero[] = {0x03, 'a', 0x00, 'b'};
    CHECK(!cobsDecode(embeddedZero, sizeof embeddedZero, out));

    const std::uint8_t truncated[] = {0x09, 'a', 'b'};
    CHECK(!cobsDecode(truncated, sizeof truncated, out));
}

// --- Frames -------------------------------------------------------------

void testFrameEncodingMatchesPython()
{
    TEST("encodeFrame is byte-identical to the Python reference");
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_INIT_REQUEST), GOLDEN_FRAME_INIT_REQUEST);
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_SUBSCRIBE_ACK), GOLDEN_FRAME_SUBSCRIBE_ACK);
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_CONFIG_UNO), GOLDEN_FRAME_CONFIG_UNO);
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_CONFIG_FREERUN), GOLDEN_FRAME_CONFIG_FREERUN);
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_DATA_RAMP16), GOLDEN_FRAME_DATA_RAMP16);
    CHECK_BYTES(encodeFrame(GOLDEN_MSG_DATA_EDGE), GOLDEN_FRAME_DATA_EDGE);
}

void testNativeMessageConstruction()
{
    TEST("makeNativeMessage reproduces openDAQ's packed transport header");
    const auto init = makeNativeMessage(PayloadType::InitRequest);
    CHECK_BYTES(init, GOLDEN_MSG_INIT_REQUEST);
    // INIT_REQUEST is 11, so the packed word is 0xB0000000, little-endian.
    CHECK_EQ(init.size(), static_cast<std::size_t>(4));
    CHECK_EQ(init[0], static_cast<std::uint8_t>(0x00));
    CHECK_EQ(init[3], static_cast<std::uint8_t>(0xB0));

    NativeMessage parsed;
    CHECK(parseNativeMessage(init.data(), init.size(), parsed));
    CHECK(parsed.type == PayloadType::InitRequest);
    CHECK_EQ(parsed.payload.size(), static_cast<std::size_t>(0));
}

void testNativeMessageRejectsLengthMismatch()
{
    TEST("parseNativeMessage rejects a header whose length disagrees");
    auto message = GOLDEN_MSG_DATA_RAMP16;
    message.pop_back();  // payload now one byte shorter than the header claims
    NativeMessage parsed;
    CHECK(!parseNativeMessage(message.data(), message.size(), parsed));

    const std::uint8_t tooShort[] = {0x00, 0x00, 0x00};
    CHECK(!parseNativeMessage(tooShort, sizeof tooShort, parsed));
}

// --- Device info --------------------------------------------------------

void testDeviceInfoMatchesPython()
{
    TEST("parseDeviceInfo reads the identity Python produced");
    NativeMessage message;
    CHECK(parseNativeMessage(
        GOLDEN_MSG_DEVICE_INFO.data(), GOLDEN_MSG_DEVICE_INFO.size(), message));
    CHECK(message.type == PayloadType::DaqJamDeviceInfo);

    DeviceInfo info;
    std::string error;
    CHECK(parseDeviceInfo(message.payload.data(), message.payload.size(), info, error));
    CHECK_EQ(info.protocolVersion, static_cast<std::uint8_t>(2));
    CHECK(info.model == "Arduino Uno R3");
    CHECK(info.serial == "DAQJAM-0001");
    CHECK(info.firmwareVersion() == "1.2.3");
}

void testDeviceInfoWithoutSerial()
{
    TEST("a board with no unique USB serial may send an empty one");
    NativeMessage message;
    CHECK(parseNativeMessage(GOLDEN_MSG_DEVICE_INFO_NO_SERIAL.data(),
                             GOLDEN_MSG_DEVICE_INFO_NO_SERIAL.size(),
                             message));
    DeviceInfo info;
    std::string error;
    CHECK(parseDeviceInfo(message.payload.data(), message.payload.size(), info, error));
    CHECK(info.model == "Clone");
    CHECK(info.serial.empty());
    CHECK(info.firmwareVersion() == "0.9.0");
}

void testDeviceInfoRoundTrip()
{
    TEST("buildDeviceInfoPayload and parseDeviceInfo round-trip");
    DeviceInfo original;
    original.model = "Custom Board";
    original.serial = "SN-123456";
    original.firmwareMajor = 2;
    original.firmwareMinor = 0;
    original.firmwarePatch = 7;

    const auto payload = buildDeviceInfoPayload(original);
    CHECK_EQ(payload.size(),
             DEVICE_INFO_FIXED_SIZE + original.model.size() + original.serial.size());

    DeviceInfo restored;
    std::string error;
    CHECK(parseDeviceInfo(payload.data(), payload.size(), restored, error));
    CHECK(restored.model == original.model);
    CHECK(restored.serial == original.serial);
    CHECK(restored.firmwareVersion() == "2.0.7");
}

void testDeviceInfoRejectsBadInput()
{
    TEST("parseDeviceInfo rejects truncation and an unknown revision");
    DeviceInfo info;
    std::string error;

    DeviceInfo good;
    good.model = "Uno";
    good.serial = "ABC";
    auto payload = buildDeviceInfoPayload(good);

    CHECK(!parseDeviceInfo(payload.data(), 3, info, error));
    CHECK(!error.empty());

    auto truncated = payload;
    truncated.pop_back();
    CHECK(!parseDeviceInfo(truncated.data(), truncated.size(), info, error));

    auto badRevision = payload;
    badRevision[0] = 99;
    CHECK(!parseDeviceInfo(badRevision.data(), badRevision.size(), info, error));
}

void testRevisionAcceptance()
{
    TEST("revision 1 and 2 are accepted, 0 and 3 are not");
    // A revision 1 device sends no DEVICE_INFO but must still be able to
    // stream, so its SignalConfig has to remain acceptable.
    CHECK(isSupportedRevision(1));
    CHECK(isSupportedRevision(2));
    CHECK(!isSupportedRevision(0));
    CHECK(!isSupportedRevision(3));
    CHECK_EQ(TRANSPORT_REVISION, static_cast<std::uint8_t>(2));

    NativeMessage message;
    parseNativeMessage(GOLDEN_MSG_CONFIG_UNO.data(), GOLDEN_MSG_CONFIG_UNO.size(), message);
    auto payload = message.payload;

    SignalConfig config;
    std::string error;
    const std::size_t versionOffset = 4 + 1 + 3;  // id, nameLen, "AI0"
    payload[versionOffset] = 1;
    CHECK(parseSignalConfig(payload.data(), payload.size(), config, error));
    CHECK_EQ(config.protocolVersion, static_cast<std::uint8_t>(1));
}

// --- Signal config ------------------------------------------------------

void testSignalConfigUnoDefaults()
{
    TEST("parseSignalConfig reads the Uno defaults produced by Python");
    NativeMessage message;
    CHECK(parseNativeMessage(GOLDEN_MSG_CONFIG_UNO.data(), GOLDEN_MSG_CONFIG_UNO.size(), message));
    CHECK(message.type == PayloadType::DaqJamSignalConfig);

    SignalConfig config;
    std::string error;
    CHECK(parseSignalConfig(message.payload.data(), message.payload.size(), config, error));
    CHECK_EQ(config.numericId, static_cast<std::uint32_t>(1));
    CHECK(config.name == "AI0");
    CHECK(config.sampleType == WireSampleType::UInt16);
    CHECK(config.unitCode == UnitCode::Counts);
    CHECK(config.rawCounts());
    CHECK_EQ(config.sampleRateNum, static_cast<std::uint32_t>(1000));
    CHECK_EQ(config.sampleRateDen, static_cast<std::uint32_t>(1));
    CHECK(config.rangeLow == 0.0f);
    CHECK(config.rangeHigh == 1023.0f);
    CHECK_EQ(config.samplesPerPacket, static_cast<std::uint16_t>(16));
}

void testSignalConfigFreeRunningRateIsExact()
{
    TEST("a 125000/13 Hz free-running ADC rate survives as an exact rational");
    NativeMessage message;
    CHECK(parseNativeMessage(
        GOLDEN_MSG_CONFIG_FREERUN.data(), GOLDEN_MSG_CONFIG_FREERUN.size(), message));

    SignalConfig config;
    std::string error;
    CHECK(parseSignalConfig(message.payload.data(), message.payload.size(), config, error));
    CHECK_EQ(config.numericId, static_cast<std::uint32_t>(42));
    CHECK(config.name == "Analog In 0");
    CHECK(config.sampleType == WireSampleType::Int16);
    CHECK(config.unitCode == UnitCode::Volt);
    CHECK(!config.rawCounts());
    CHECK_EQ(config.sampleRateNum, static_cast<std::uint32_t>(125000));
    CHECK_EQ(config.sampleRateDen, static_cast<std::uint32_t>(13));
    CHECK(config.rangeLow == -5.0f);
    CHECK(config.rangeHigh == 5.0f);
    CHECK_EQ(config.samplesPerPacket, static_cast<std::uint16_t>(32));
}

void testSignalConfigRoundTrip()
{
    TEST("buildSignalConfigPayload and parseSignalConfig round-trip");
    SignalConfig original;
    original.numericId = 77;
    original.name = "Thermocouple";
    original.sampleType = WireSampleType::Float32;
    original.unitCode = UnitCode::DegreeCelsius;
    original.flags = 0;
    original.sampleRateNum = 30;
    original.sampleRateDen = 7;
    original.rangeLow = -40.0f;
    original.rangeHigh = 125.0f;
    original.samplesPerPacket = 4;

    const auto payload = buildSignalConfigPayload(original);
    CHECK_EQ(payload.size(), 4 + 1 + original.name.size() + SIGNAL_CONFIG_FIXED_SIZE);

    SignalConfig restored;
    std::string error;
    CHECK(parseSignalConfig(payload.data(), payload.size(), restored, error));
    CHECK_EQ(restored.numericId, original.numericId);
    CHECK(restored.name == original.name);
    CHECK(restored.sampleType == original.sampleType);
    CHECK(restored.unitCode == original.unitCode);
    CHECK_EQ(restored.sampleRateNum, original.sampleRateNum);
    CHECK_EQ(restored.sampleRateDen, original.sampleRateDen);
    CHECK(restored.rangeLow == original.rangeLow);
    CHECK(restored.rangeHigh == original.rangeHigh);
    CHECK_EQ(restored.samplesPerPacket, original.samplesPerPacket);
}

void testSignalConfigRejectsBadInput()
{
    TEST("parseSignalConfig rejects truncation, bad types and a zero rate");
    NativeMessage message;
    parseNativeMessage(GOLDEN_MSG_CONFIG_UNO.data(), GOLDEN_MSG_CONFIG_UNO.size(), message);
    const auto good = message.payload;

    SignalConfig config;
    std::string error;

    auto truncated = good;
    truncated.pop_back();
    CHECK(!parseSignalConfig(truncated.data(), truncated.size(), config, error));
    CHECK(!error.empty());

    CHECK(!parseSignalConfig(good.data(), 3, config, error));

    // sample type lives immediately after id(4) + nameLen(1) + name + version(1)
    const std::size_t sampleTypeOffset = 4 + 1 + 3 + 1;
    auto badType = good;
    badType[sampleTypeOffset] = 99;
    CHECK(!parseSignalConfig(badType.data(), badType.size(), config, error));

    auto badVersion = good;
    badVersion[4 + 1 + 3] = 99;
    CHECK(!parseSignalConfig(badVersion.data(), badVersion.size(), config, error));

    auto zeroDen = good;
    const std::size_t denOffset = 4 + 1 + 3 + 4 + 4;  // after version..flags, rateNum
    std::memset(zeroDen.data() + denOffset, 0, 4);
    CHECK(!parseSignalConfig(zeroDen.data(), zeroDen.size(), config, error));
}

// --- Data packets -------------------------------------------------------

void testDataPacketParsing()
{
    TEST("parseDataPacket reads the compact 10-byte header");
    NativeMessage message;
    CHECK(parseNativeMessage(
        GOLDEN_MSG_DATA_RAMP16.data(), GOLDEN_MSG_DATA_RAMP16.size(), message));
    CHECK(message.type == PayloadType::DaqJamData);
    // 4 native header + 10 compact header + 32 bytes of samples
    CHECK_EQ(GOLDEN_MSG_DATA_RAMP16.size(), static_cast<std::size_t>(4 + 10 + 32));

    DataPacketInfo info;
    std::string error;
    CHECK(parseDataPacket(
        message.payload.data(), message.payload.size(), WireSampleType::UInt16, info, error));
    CHECK_EQ(info.signalId, static_cast<std::uint32_t>(1));
    CHECK_EQ(info.packetId, static_cast<std::uint32_t>(1));
    CHECK_EQ(info.sampleCount, static_cast<std::uint16_t>(16));
    CHECK_EQ(info.sampleBytes, static_cast<std::size_t>(32));

    for (std::uint16_t i = 0; i < info.sampleCount; ++i)
    {
        std::uint16_t sample;
        std::memcpy(&sample, info.samples + i * 2, 2);
        CHECK_EQ(sample, i);
    }
}

void testDataPacketEdgeValues()
{
    TEST("a 0xFFFFFFFF packet id and full-scale samples survive");
    NativeMessage message;
    CHECK(parseNativeMessage(GOLDEN_MSG_DATA_EDGE.data(), GOLDEN_MSG_DATA_EDGE.size(), message));

    DataPacketInfo info;
    std::string error;
    CHECK(parseDataPacket(
        message.payload.data(), message.payload.size(), WireSampleType::UInt16, info, error));
    CHECK_EQ(info.signalId, static_cast<std::uint32_t>(9));
    CHECK(info.packetId == 0xFFFFFFFFu);
    CHECK_EQ(info.sampleCount, static_cast<std::uint16_t>(5));

    const std::uint16_t expected[] = {0, 1, 512, 1023, 65535};
    for (std::size_t i = 0; i < 5; ++i)
    {
        std::uint16_t sample;
        std::memcpy(&sample, info.samples + i * 2, 2);
        CHECK_EQ(sample, expected[i]);
    }
}

void testSignedSamples()
{
    TEST("Int16 samples keep their sign");
    NativeMessage message;
    CHECK(parseNativeMessage(
        GOLDEN_MSG_DATA_SIGNED.data(), GOLDEN_MSG_DATA_SIGNED.size(), message));

    DataPacketInfo info;
    std::string error;
    CHECK(parseDataPacket(
        message.payload.data(), message.payload.size(), WireSampleType::Int16, info, error));
    CHECK_EQ(info.sampleCount, static_cast<std::uint16_t>(5));

    const std::int16_t expected[] = {-32768, -1, 0, 1, 32767};
    for (std::size_t i = 0; i < 5; ++i)
    {
        std::int16_t sample;
        std::memcpy(&sample, info.samples + i * 2, 2);
        CHECK(sample == expected[i]);
    }
}

void testDataPacketRejectsMismatch()
{
    TEST("parseDataPacket rejects a sample block that contradicts its count");
    NativeMessage message;
    parseNativeMessage(GOLDEN_MSG_DATA_RAMP16.data(), GOLDEN_MSG_DATA_RAMP16.size(), message);

    DataPacketInfo info;
    std::string error;
    CHECK(!parseDataPacket(
        message.payload.data(), message.payload.size() - 2, WireSampleType::UInt16, info, error));
    CHECK(!error.empty());

    // A UInt16 block read as Float64 cannot divide evenly.
    CHECK(!parseDataPacket(
        message.payload.data(), message.payload.size(), WireSampleType::Float64, info, error));

    CHECK(!parseDataPacket(message.payload.data(), 4, WireSampleType::UInt16, info, error));
}

// --- FrameReader --------------------------------------------------------

struct Collector
{
    std::vector<NativeMessage> messages;
    std::vector<std::string> errors;

    FrameReader make(std::size_t maxFrame = 4096)
    {
        return FrameReader([this](const NativeMessage& m) { messages.push_back(m); },
                           [this](const std::string& e) { errors.push_back(e); },
                           maxFrame);
    }
};

void testReaderHandlesEveryChunkBoundary()
{
    TEST("FrameReader reassembles a session split at every chunk size");
    const std::size_t sizes[] = {1, 2, 3, 7, 13, 64, 1000};
    for (const auto chunk : sizes)
    {
        Collector collector;
        auto reader = collector.make();
        for (std::size_t offset = 0; offset < GOLDEN_SESSION_STREAM.size(); offset += chunk)
        {
            const std::size_t remaining = GOLDEN_SESSION_STREAM.size() - offset;
            const std::size_t take = remaining < chunk ? remaining : chunk;
            reader.feed(GOLDEN_SESSION_STREAM.data() + offset, take);
        }
        CHECK_EQ(collector.messages.size(), GOLDEN_SESSION_MESSAGE_COUNT);
        CHECK_EQ(collector.errors.size(), static_cast<std::size_t>(0));
        CHECK_EQ(reader.framesAccepted(), GOLDEN_SESSION_MESSAGE_COUNT);

        if (collector.messages.size() == GOLDEN_SESSION_MESSAGE_COUNT)
        {
            CHECK(collector.messages[0].type == PayloadType::DaqJamDeviceInfo);
            CHECK(collector.messages[1].type == PayloadType::DaqJamSignalConfig);
            CHECK(collector.messages[2].type == PayloadType::InitDone);
            CHECK(collector.messages[3].type == PayloadType::SubscribeAck);
            CHECK(collector.messages[4].type == PayloadType::DaqJamData);
            CHECK(collector.messages[6].type == PayloadType::DaqJamData);
        }
    }
}

void testReaderResynchronisesAfterCorruption()
{
    TEST("FrameReader recovers at the next delimiter after a damaged frame");
    Collector collector;
    auto reader = collector.make();

    auto damaged = encodeFrame(GOLDEN_MSG_DATA_RAMP16);
    damaged[4] = static_cast<std::uint8_t>(damaged[4] ^ 0xFF);

    const auto good = encodeFrame(GOLDEN_MSG_DATA_EDGE);

    reader.feed(damaged.data(), damaged.size());
    reader.feed(good.data(), good.size());

    CHECK_EQ(collector.messages.size(), static_cast<std::size_t>(1));
    CHECK_EQ(collector.errors.size(), static_cast<std::size_t>(1));
    if (!collector.messages.empty())
        CHECK(collector.messages[0].type == PayloadType::DaqJamData);
}

void testReaderSurvivesMidStreamAttach()
{
    TEST("garbage from attaching mid-stream costs no complete frame");
    Collector collector;
    auto reader = collector.make();

    const std::uint8_t garbage[] = {0x11, 0x22, 0x33, 0x44};
    reader.feed(garbage, sizeof garbage);

    const auto good = encodeFrame(GOLDEN_MSG_CONFIG_UNO);
    reader.feed(good.data(), good.size());

    CHECK_EQ(collector.messages.size(), static_cast<std::size_t>(1));
    if (!collector.messages.empty())
        CHECK(collector.messages[0].type == PayloadType::DaqJamSignalConfig);
}

void testReaderIgnoresPadding()
{
    TEST("runs of delimiters are not mistaken for frames");
    Collector collector;
    auto reader = collector.make();

    const std::uint8_t padding[] = {0x00, 0x00, 0x00, 0x00};
    reader.feed(padding, sizeof padding);
    const auto good = encodeFrame(GOLDEN_MSG_INIT_REQUEST);
    reader.feed(good.data(), good.size());
    reader.feed(padding, sizeof padding);

    CHECK_EQ(collector.messages.size(), static_cast<std::size_t>(1));
    CHECK_EQ(collector.errors.size(), static_cast<std::size_t>(0));
}

void testReaderBoundsItsBuffer()
{
    TEST("a line that never delimits does not grow the buffer without bound");
    Collector collector;
    auto reader = collector.make(128);

    std::vector<std::uint8_t> noise(64, 0xAA);
    for (int i = 0; i < 40; ++i)
        reader.feed(noise.data(), noise.size());

    CHECK(!collector.errors.empty());
    CHECK_EQ(collector.messages.size(), static_cast<std::size_t>(0));

    // ...and it still recovers once real framing appears.
    const auto good = encodeFrame(GOLDEN_MSG_INIT_REQUEST);
    reader.feed(good.data(), good.size());
    CHECK_EQ(collector.messages.size(), static_cast<std::size_t>(1));
}

void testReaderCountsRejections()
{
    TEST("accepted and rejected frame counters track reality");
    Collector collector;
    auto reader = collector.make();

    const auto good = encodeFrame(GOLDEN_MSG_INIT_REQUEST);
    reader.feed(good.data(), good.size());
    reader.feed(good.data(), good.size());

    auto bad = encodeFrame(GOLDEN_MSG_DATA_RAMP16);
    bad[6] = static_cast<std::uint8_t>(bad[6] ^ 0x55);
    reader.feed(bad.data(), bad.size());

    CHECK_EQ(reader.framesAccepted(), static_cast<std::size_t>(2));
    CHECK_EQ(reader.framesRejected(), static_cast<std::size_t>(1));
}

// --- Helper tables ------------------------------------------------------

void testSampleWidthTable()
{
    TEST("sampleWidth covers every supported type and rejects the rest");
    CHECK_EQ(sampleWidth(WireSampleType::UInt8), static_cast<std::size_t>(1));
    CHECK_EQ(sampleWidth(WireSampleType::Int8), static_cast<std::size_t>(1));
    CHECK_EQ(sampleWidth(WireSampleType::UInt16), static_cast<std::size_t>(2));
    CHECK_EQ(sampleWidth(WireSampleType::Int16), static_cast<std::size_t>(2));
    CHECK_EQ(sampleWidth(WireSampleType::UInt32), static_cast<std::size_t>(4));
    CHECK_EQ(sampleWidth(WireSampleType::Int32), static_cast<std::size_t>(4));
    CHECK_EQ(sampleWidth(WireSampleType::Float32), static_cast<std::size_t>(4));
    CHECK_EQ(sampleWidth(WireSampleType::Float64), static_cast<std::size_t>(8));

    CHECK(!isSupportedSampleType(0));
    CHECK(!isSupportedSampleType(11));  // RangeInt64: real openDAQ type, not on this wire
    CHECK(isSupportedSampleType(5));    // UInt16
}

void testNameTables()
{
    TEST("payload and sample type names cover every enumerator");
    // These names appear in annotated dumps, so a missing case would silently
    // degrade a trace to "UNKNOWN" rather than fail anywhere visible.
    const PayloadType allPayloads[] = {
        PayloadType::StreamingPacket,      PayloadType::SignalAvailable,
        PayloadType::SignalUnavailable,    PayloadType::SubscribeCommand,
        PayloadType::UnsubscribeCommand,   PayloadType::InitDone,
        PayloadType::SubscribeAck,         PayloadType::UnsubscribeAck,
        PayloadType::ConfigurationPacket,  PayloadType::TransportLayerProperties,
        PayloadType::InitRequest,          PayloadType::DaqJamDeviceInfo,
        PayloadType::DaqJamData,           PayloadType::DaqJamSignalConfig,
    };
    for (const auto type : allPayloads)
    {
        const std::string name = payloadTypeName(type);
        CHECK(!name.empty());
        CHECK(name != "UNKNOWN");
    }
    CHECK(std::string(payloadTypeName(PayloadType::DaqJamData)) == "DAQJAM_DATA");
    CHECK(std::string(payloadTypeName(PayloadType::DaqJamSignalConfig)) ==
          "DAQJAM_SIGNAL_CONFIG");
    CHECK(std::string(payloadTypeName(static_cast<PayloadType>(12))) == "UNKNOWN");

    const WireSampleType allSamples[] = {
        WireSampleType::Float32, WireSampleType::Float64, WireSampleType::UInt8,
        WireSampleType::Int8,    WireSampleType::UInt16,  WireSampleType::Int16,
        WireSampleType::UInt32,  WireSampleType::Int32,
    };
    for (const auto type : allSamples)
    {
        const std::string name = sampleTypeName(type);
        CHECK(!name.empty());
        CHECK(name != "UNKNOWN");
    }
    CHECK(std::string(sampleTypeName(WireSampleType::UInt16)) == "UInt16");
    CHECK(std::string(sampleTypeName(static_cast<WireSampleType>(99))) == "UNKNOWN");
}

void testUsbIdParsing()
{
    TEST("USB hardware ids and instance serials parse correctly");
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;

    // The exact string Windows reports for the Arduino on this machine.
    CHECK(parseUsbIds("USB\\VID_2341&PID_0043&REV_0001", vid, pid));
    CHECK_EQ(vid, static_cast<std::uint16_t>(0x2341));
    CHECK_EQ(pid, static_cast<std::uint16_t>(0x0043));

    CHECK(parseUsbIds("usb\\vid_1a86&pid_7523", vid, pid));  // case-insensitive
    CHECK_EQ(vid, static_cast<std::uint16_t>(0x1A86));
    CHECK_EQ(pid, static_cast<std::uint16_t>(0x7523));

    // Not a USB device: a Bluetooth or legacy ACPI port has no VID/PID.
    CHECK(!parseUsbIds("BTHENUM\\{00001101-0000-1000-8000-00805f9b34fb}", vid, pid));
    CHECK(!parseUsbIds("ACPI\\PNP0501", vid, pid));
    CHECK(!parseUsbIds("USB\\VID_23", vid, pid));      // truncated
    CHECK(!parseUsbIds("USB\\VID_ZZZZ&PID_0043", vid, pid));  // not hex

    std::string serial;
    CHECK(parseUsbSerial("USB\\VID_2341&PID_0043\\342333034393512030A1", serial));
    CHECK(serial == "342333034393512030A1");

    // Windows substitutes a generated instance id when the device reports no
    // serial. Those contain '&' and must not be mistaken for a real serial,
    // because they change when the board moves to a different USB port.
    CHECK(!parseUsbSerial("USB\\VID_1A86&PID_7523\\5&1a2b3c4d&0&2", serial));
    CHECK(!parseUsbSerial("noseparator", serial));
}

void testUsbAllowlist()
{
    TEST("the default allowlist admits Arduinos and clone bridges, not Bluetooth");
    const auto& list = defaultUsbAllowlist();
    CHECK(isAllowedUsbId(list, 0x2341, 0x0043));  // genuine Uno R3
    CHECK(isAllowedUsbId(list, 0x1A86, 0x7523));  // CH340 clone
    CHECK(isAllowedUsbId(list, 0x0403, 0x6001));  // FTDI clone
    CHECK(!isAllowedUsbId(list, 0x0000, 0x0000));
    CHECK(!isAllowedUsbId(list, 0x045E, 0x0040));  // some random mouse
}

void testLiveEnumeration()
{
    TEST("enumerateSerialPorts runs and reports this machine's ports");
    const auto ports = enumerateSerialPorts();
    std::printf("        %zu serial port(s) present:\n", ports.size());
    for (const auto& port : ports)
    {
        std::printf("          %-6s vid=%04x pid=%04x serial=%-24s %s\n",
                    port.port.c_str(),
                    port.vid,
                    port.pid,
                    port.usbSerial.empty() ? "(none)" : port.usbSerial.c_str(),
                    port.description.c_str());
    }

    const auto discovered = discoverDaqJamPorts(defaultUsbAllowlist());
    std::printf("        %zu of them are on the allowlist:\n", discovered.size());
    for (const auto& port : discovered)
        std::printf("          %s -> %s\n", port.port.c_str(), port.description.c_str());

    // Enumeration must never report a port with no name, and discovery must be
    // a subset of enumeration.
    for (const auto& port : ports)
        CHECK(!port.port.empty());
    CHECK(discovered.size() <= ports.size());
    for (const auto& port : discovered)
        CHECK(port.hasUsbId());
}

void testUnitTable()
{
    TEST("unit codes map to symbols");
    CHECK(std::string(unitSymbol(UnitCode::Volt)) == "V");
    CHECK(std::string(unitSymbol(UnitCode::Counts)) == "counts");
    CHECK(std::string(unitSymbol(UnitCode::None)).empty());
    CHECK(std::string(unitName(UnitCode::DegreeCelsius)) == "degrees Celsius");
}

}  // namespace

int main()
{
    std::printf("DAQ Jam USB wire tests\n");
    std::printf("(golden vectors generated from usb_framing.py)\n\n");

    testCrcMatchesPython();
    testCobsMatchesPython();
    testCobsRoundTrip();
    testCobsRejectsMalformed();
    testFrameEncodingMatchesPython();
    testNativeMessageConstruction();
    testNativeMessageRejectsLengthMismatch();
    testDeviceInfoMatchesPython();
    testDeviceInfoWithoutSerial();
    testDeviceInfoRoundTrip();
    testDeviceInfoRejectsBadInput();
    testRevisionAcceptance();
    testSignalConfigUnoDefaults();
    testSignalConfigFreeRunningRateIsExact();
    testSignalConfigRoundTrip();
    testSignalConfigRejectsBadInput();
    testDataPacketParsing();
    testDataPacketEdgeValues();
    testSignedSamples();
    testDataPacketRejectsMismatch();
    testReaderHandlesEveryChunkBoundary();
    testReaderResynchronisesAfterCorruption();
    testReaderSurvivesMidStreamAttach();
    testReaderIgnoresPadding();
    testReaderBoundsItsBuffer();
    testReaderCountsRejections();
    testSampleWidthTable();
    testNameTables();
    testUsbIdParsing();
    testUsbAllowlist();
    testLiveEnumeration();
    testUnitTable();

    std::printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
