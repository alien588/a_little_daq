/*
 * DAQ Jam USB transport decoding, host side.
 *
 * This header deliberately depends on nothing but the C++ standard library.
 * It is the exact counterpart of usb_framing.py in the repository root, and
 * the two are checked against a shared set of golden vectors so they cannot
 * drift apart. Keeping it free of openDAQ types also means the same code can
 * be compiled for the device or for a bare-metal test harness.
 *
 * Wire format (transport revision 1):
 *
 *     0x00  <COBS-encoded body>  0x00
 *
 * where the decoded body is
 *
 *     [ 4-byte Native Streaming transport header ][ payload ][ CRC-16 ]
 *
 * The 4-byte header is bit-identical to openDAQ's TransportHeader, which
 * writes a host-order uint32_t whose top 4 bits are the payload type and
 * whose low 28 bits are the payload size. Both x86-64 and AVR are
 * little-endian, so the device and the host agree without byte swapping.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace daqjam
{

// --- Native Streaming payload types (mirrors openDAQ's PayloadType) ------

enum class PayloadType : std::uint8_t
{
    StreamingPacket = 1,
    SignalAvailable = 2,
    SignalUnavailable = 3,
    SubscribeCommand = 4,
    UnsubscribeCommand = 5,
    InitDone = 6,
    SubscribeAck = 7,
    UnsubscribeAck = 8,
    ConfigurationPacket = 9,
    TransportLayerProperties = 10,
    InitRequest = 11,

    // DAQ Jam extensions. openDAQ uses 1..11 of the 4-bit space; these take
    // the top of the range so upstream additions do not collide (12 is left
    // free deliberately).
    DaqJamDeviceInfo = 13,
    DaqJamData = 14,
    DaqJamSignalConfig = 15,
};

constexpr std::size_t TRANSPORT_HEADER_SIZE = 4;
constexpr std::size_t CRC_SIZE = 2;
constexpr std::uint8_t FRAME_DELIMITER = 0x00;

/// Revision 2 added DAQJAM_DEVICE_INFO. Revision 1 devices are still accepted:
/// they never send it, and the host falls back to identity derived from the USB
/// descriptor. Rejecting them would turn a cosmetic gap into a dead link.
constexpr std::uint8_t TRANSPORT_REVISION = 2;
constexpr std::uint8_t MIN_TRANSPORT_REVISION = 1;

inline bool isSupportedRevision(std::uint8_t revision)
{
    return revision >= MIN_TRANSPORT_REVISION && revision <= TRANSPORT_REVISION;
}

/// openDAQ SampleType values that this transport can carry.
enum class WireSampleType : std::uint8_t
{
    Float32 = 1,
    Float64 = 2,
    UInt8 = 3,
    Int8 = 4,
    UInt16 = 5,
    Int16 = 6,
    UInt32 = 7,
    Int32 = 8,
};

/// Byte width of a wire sample type, or 0 if the type is not supported.
std::size_t sampleWidth(WireSampleType type);
bool isSupportedSampleType(std::uint8_t rawType);

/// Name of a payload type, for traces and annotated dumps. Never null; an
/// unrecognised value yields "UNKNOWN".
const char* payloadTypeName(PayloadType type);

/// Name of a wire sample type, e.g. "UInt16". Never null.
const char* sampleTypeName(WireSampleType type);

/// Unit codes. A tiny enum rather than unit text, because the device has no
/// room to carry strings; the host owns the mapping to a real openDAQ Unit.
enum class UnitCode : std::uint8_t
{
    None = 0,
    Volt = 1,
    Millivolt = 2,
    Ampere = 3,
    Milliampere = 4,
    Counts = 5,
    DegreeCelsius = 6,
    Hertz = 7,
};

/// UCUM-ish symbol for a unit code; empty string for None or unknown.
const char* unitSymbol(UnitCode code);
/// Human-readable name, used for the openDAQ Unit description.
const char* unitName(UnitCode code);

constexpr std::uint8_t CONFIG_FLAG_RAW_COUNTS = 0x01;

// --- CRC-16/CCITT-FALSE --------------------------------------------------
// poly 0x1021, init 0xFFFF, no reflection, no final xor.

std::uint16_t crc16(const std::uint8_t* data, std::size_t size, std::uint16_t crc = 0xFFFF);

// --- COBS ----------------------------------------------------------------

/// Consistent Overhead Byte Stuffing. Output never contains 0x00.
std::vector<std::uint8_t> cobsEncode(const std::uint8_t* data, std::size_t size);

/// Returns false (leaving out untouched) if the body is malformed.
bool cobsDecode(const std::uint8_t* data, std::size_t size, std::vector<std::uint8_t>& out);

// --- Messages ------------------------------------------------------------

/// A decoded Native Streaming message: a payload type plus its payload.
struct NativeMessage
{
    PayloadType type{};
    std::vector<std::uint8_t> payload;
};

/// Build the 4-byte transport header followed by the payload.
std::vector<std::uint8_t> makeNativeMessage(PayloadType type,
                                            const std::uint8_t* payload = nullptr,
                                            std::size_t payloadSize = 0);

/// Wrap a complete native message into one delimited, CRC-protected frame.
std::vector<std::uint8_t> encodeFrame(const std::vector<std::uint8_t>& nativeMessage);

/// Parse a 4-byte-header message. Returns false on a length mismatch.
bool parseNativeMessage(const std::uint8_t* data, std::size_t size, NativeMessage& out);

/**
 * A device's identity (DAQJAM_DEVICE_INFO), sent once after INIT_REQUEST and
 * before the signal configs. Transport revision 2 and later.
 *
 * The host can already derive a serial number, manufacturer and model from the
 * USB descriptor, so this covers what the descriptor cannot: the firmware
 * version, and identity on boards whose USB bridge carries no unique serial. A
 * CH340 clone typically reports none, making two such boards indistinguishable.
 */
struct DeviceInfo
{
    std::uint8_t protocolVersion{TRANSPORT_REVISION};
    std::uint8_t firmwareMajor{0};
    std::uint8_t firmwareMinor{0};
    std::uint8_t firmwarePatch{0};
    std::string model;
    std::string serial;

    std::string firmwareVersion() const
    {
        return std::to_string(firmwareMajor) + "." + std::to_string(firmwareMinor) + "." +
               std::to_string(firmwarePatch);
    }
};

/// Fixed portion of the device info payload, before the two strings.
constexpr std::size_t DEVICE_INFO_FIXED_SIZE = 6;

bool parseDeviceInfo(const std::uint8_t* payload,
                     std::size_t size,
                     DeviceInfo& out,
                     std::string& error);

/// Serialise a device info payload; used by the tests and the simulator.
std::vector<std::uint8_t> buildDeviceInfoPayload(const DeviceInfo& info);

/// A device's binary self-description (DAQJAM_SIGNAL_CONFIG).
struct SignalConfig
{
    std::uint32_t numericId{};
    std::string name;

    std::uint8_t protocolVersion{TRANSPORT_REVISION};
    WireSampleType sampleType{WireSampleType::UInt16};
    UnitCode unitCode{UnitCode::Counts};
    std::uint8_t flags{CONFIG_FLAG_RAW_COUNTS};

    /// Sample rate as an exact rational: num/den samples per second. A
    /// rational rather than a float because Uno timer rates usually are not
    /// integers -- a free-running ADC gives 16 MHz/(128*13) = 125000/13 Hz,
    /// which no float represents exactly and which maps directly onto an
    /// openDAQ Ratio tick resolution.
    std::uint32_t sampleRateNum{1000};
    std::uint32_t sampleRateDen{1};

    float rangeLow{0.0f};
    float rangeHigh{1023.0f};
    std::uint16_t samplesPerPacket{16};

    bool rawCounts() const
    {
        return (flags & CONFIG_FLAG_RAW_COUNTS) != 0;
    }

    double sampleRateHz() const
    {
        return sampleRateDen == 0 ? 0.0
                                  : static_cast<double>(sampleRateNum) / sampleRateDen;
    }
};

/// Fixed portion of the config payload, after the id and the name.
constexpr std::size_t SIGNAL_CONFIG_FIXED_SIZE = 24;

/// Parse a DAQJAM_SIGNAL_CONFIG payload. Returns false with a reason on
/// malformed input rather than throwing, because the bytes come off a wire.
bool parseSignalConfig(const std::uint8_t* payload,
                       std::size_t size,
                       SignalConfig& out,
                       std::string& error);

/// Serialise a config payload. Only the tests and the simulator need this,
/// but keeping it beside the parser is what makes round-trip testing cheap.
std::vector<std::uint8_t> buildSignalConfigPayload(const SignalConfig& config);

/// Header of a compact DAQ Jam data packet: 10 bytes, versus the 48 bytes of
/// openDAQ's x86-64 DataPacketHeader. The host module builds real DataPacket
/// objects through the openDAQ API, so the wire never needs to carry that
/// layout.
struct DataPacketInfo
{
    std::uint32_t signalId{};
    std::uint32_t packetId{};
    std::uint16_t sampleCount{};
    const std::uint8_t* samples{nullptr};  // points into the caller's buffer
    std::size_t sampleBytes{};
};

constexpr std::size_t DATA_HEADER_SIZE = 10;

/// Parse a DAQJAM_DATA payload. The returned samples pointer aliases the
/// payload buffer, so it stays valid only as long as that buffer does.
bool parseDataPacket(const std::uint8_t* payload,
                     std::size_t size,
                     WireSampleType sampleType,
                     DataPacketInfo& out,
                     std::string& error);

/// Build a compact data packet payload, for the tests and the simulator.
std::vector<std::uint8_t> buildDataMessage(std::uint32_t signalId,
                                           std::uint32_t packetId,
                                           const std::uint8_t* samples,
                                           std::size_t sampleBytes,
                                           std::uint16_t sampleCount);

// --- Incremental frame reader -------------------------------------------

/**
 * Resynchronising frame reader.
 *
 * feed() takes arbitrary chunks as they arrive from a serial port and invokes
 * onMessage for each complete, CRC-valid frame. Damaged frames go to onError
 * and are skipped; the reader is back in sync at the next delimiter, which is
 * the entire reason this transport uses COBS. TCP gave that property for free,
 * a raw serial link does not.
 */
class FrameReader
{
public:
    using MessageHandler = std::function<void(const NativeMessage&)>;
    using ErrorHandler = std::function<void(const std::string&)>;

    explicit FrameReader(MessageHandler onMessage,
                         ErrorHandler onError = nullptr,
                         std::size_t maxFrameBytes = 4096);

    void feed(const std::uint8_t* data, std::size_t size);
    void reset();

    std::size_t framesAccepted() const { return accepted; }
    std::size_t framesRejected() const { return rejected; }

private:
    void report(const std::string& message);

    MessageHandler onMessage;
    ErrorHandler onError;
    std::size_t maxFrameBytes;
    std::vector<std::uint8_t> buffer;
    std::size_t accepted{0};
    std::size_t rejected{0};
};

}  // namespace daqjam
