#include <daqjam_usb_module/usb_wire.h>

#include <algorithm>
#include <cstring>

namespace daqjam
{

namespace
{

/// Read a little-endian scalar out of a byte buffer without aliasing games.
template <typename T>
T readLE(const std::uint8_t* p)
{
    T value{};
    std::memcpy(&value, p, sizeof(T));
    return value;
}

template <typename T>
void appendLE(std::vector<std::uint8_t>& out, T value)
{
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

constexpr std::uint32_t PAYLOAD_TYPE_SHIFT = 28;
constexpr std::uint32_t PAYLOAD_SIZE_MASK = 0x0FFFFFFFu;

}  // namespace

std::size_t sampleWidth(WireSampleType type)
{
    switch (type)
    {
        case WireSampleType::UInt8:
        case WireSampleType::Int8:
            return 1;
        case WireSampleType::UInt16:
        case WireSampleType::Int16:
            return 2;
        case WireSampleType::Float32:
        case WireSampleType::UInt32:
        case WireSampleType::Int32:
            return 4;
        case WireSampleType::Float64:
            return 8;
    }
    return 0;
}

bool isSupportedSampleType(std::uint8_t rawType)
{
    return sampleWidth(static_cast<WireSampleType>(rawType)) != 0;
}

const char* payloadTypeName(PayloadType type)
{
    switch (type)
    {
        case PayloadType::StreamingPacket: return "STREAMING_PACKET";
        case PayloadType::SignalAvailable: return "SIGNAL_AVAILABLE";
        case PayloadType::SignalUnavailable: return "SIGNAL_UNAVAILABLE";
        case PayloadType::SubscribeCommand: return "SUBSCRIBE_COMMAND";
        case PayloadType::UnsubscribeCommand: return "UNSUBSCRIBE_COMMAND";
        case PayloadType::InitDone: return "INIT_DONE";
        case PayloadType::SubscribeAck: return "SUBSCRIBE_ACK";
        case PayloadType::UnsubscribeAck: return "UNSUBSCRIBE_ACK";
        case PayloadType::ConfigurationPacket: return "CONFIGURATION_PACKET";
        case PayloadType::TransportLayerProperties: return "TRANSPORT_LAYER_PROPERTIES";
        case PayloadType::InitRequest: return "INIT_REQUEST";
        case PayloadType::DaqJamDeviceInfo: return "DAQJAM_DEVICE_INFO";
        case PayloadType::DaqJamData: return "DAQJAM_DATA";
        case PayloadType::DaqJamSignalConfig: return "DAQJAM_SIGNAL_CONFIG";
    }
    return "UNKNOWN";
}

const char* sampleTypeName(WireSampleType type)
{
    switch (type)
    {
        case WireSampleType::Float32: return "Float32";
        case WireSampleType::Float64: return "Float64";
        case WireSampleType::UInt8: return "UInt8";
        case WireSampleType::Int8: return "Int8";
        case WireSampleType::UInt16: return "UInt16";
        case WireSampleType::Int16: return "Int16";
        case WireSampleType::UInt32: return "UInt32";
        case WireSampleType::Int32: return "Int32";
    }
    return "UNKNOWN";
}

const char* unitSymbol(UnitCode code)
{
    switch (code)
    {
        case UnitCode::Volt: return "V";
        case UnitCode::Millivolt: return "mV";
        case UnitCode::Ampere: return "A";
        case UnitCode::Milliampere: return "mA";
        case UnitCode::Counts: return "counts";
        case UnitCode::DegreeCelsius: return "degC";
        case UnitCode::Hertz: return "Hz";
        case UnitCode::None: return "";
    }
    return "";
}

const char* unitName(UnitCode code)
{
    switch (code)
    {
        case UnitCode::Volt: return "volts";
        case UnitCode::Millivolt: return "millivolts";
        case UnitCode::Ampere: return "amperes";
        case UnitCode::Milliampere: return "milliamperes";
        case UnitCode::Counts: return "ADC counts";
        case UnitCode::DegreeCelsius: return "degrees Celsius";
        case UnitCode::Hertz: return "hertz";
        case UnitCode::None: return "";
    }
    return "";
}

std::uint16_t crc16(const std::uint8_t* data, std::size_t size, std::uint16_t crc)
{
    for (std::size_t i = 0; i < size; ++i)
    {
        crc ^= static_cast<std::uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
        {
            if (crc & 0x8000)
                crc = static_cast<std::uint16_t>((crc << 1) ^ 0x1021);
            else
                crc = static_cast<std::uint16_t>(crc << 1);
        }
    }
    return crc;
}

std::vector<std::uint8_t> cobsEncode(const std::uint8_t* data, std::size_t size)
{
    std::vector<std::uint8_t> out;
    out.reserve(size + size / 254 + 2);

    std::size_t codeIndex = 0;
    out.push_back(0);  // placeholder for the code byte of the first group
    std::uint8_t code = 1;

    for (std::size_t i = 0; i < size; ++i)
    {
        if (data[i] != 0)
        {
            out.push_back(data[i]);
            ++code;
            if (code == 0xFF)
            {
                out[codeIndex] = code;
                codeIndex = out.size();
                out.push_back(0);
                code = 1;
            }
        }
        else
        {
            out[codeIndex] = code;
            codeIndex = out.size();
            out.push_back(0);
            code = 1;
        }
    }
    out[codeIndex] = code;
    return out;
}

bool cobsDecode(const std::uint8_t* data, std::size_t size, std::vector<std::uint8_t>& out)
{
    out.clear();
    out.reserve(size);

    std::size_t index = 0;
    while (index < size)
    {
        const std::uint8_t code = data[index];
        if (code == 0)
            return false;  // 0x00 cannot appear inside a frame body
        ++index;

        const std::size_t end = index + code - 1;
        if (end > size)
            return false;  // truncated group

        out.insert(out.end(), data + index, data + end);
        index = end;

        if (code != 0xFF && index < size)
            out.push_back(0);
    }
    return true;
}

std::vector<std::uint8_t> makeNativeMessage(PayloadType type,
                                            const std::uint8_t* payload,
                                            std::size_t payloadSize)
{
    std::vector<std::uint8_t> out;
    out.reserve(TRANSPORT_HEADER_SIZE + payloadSize);

    const std::uint32_t packed =
        (static_cast<std::uint32_t>(type) << PAYLOAD_TYPE_SHIFT) |
        (static_cast<std::uint32_t>(payloadSize) & PAYLOAD_SIZE_MASK);
    appendLE(out, packed);

    if (payload != nullptr && payloadSize != 0)
        out.insert(out.end(), payload, payload + payloadSize);

    return out;
}

std::vector<std::uint8_t> encodeFrame(const std::vector<std::uint8_t>& nativeMessage)
{
    std::vector<std::uint8_t> body = nativeMessage;
    const std::uint16_t crc = crc16(nativeMessage.data(), nativeMessage.size());
    appendLE(body, crc);

    const auto encoded = cobsEncode(body.data(), body.size());

    std::vector<std::uint8_t> frame;
    frame.reserve(encoded.size() + 2);
    frame.push_back(FRAME_DELIMITER);
    frame.insert(frame.end(), encoded.begin(), encoded.end());
    frame.push_back(FRAME_DELIMITER);
    return frame;
}

bool parseNativeMessage(const std::uint8_t* data, std::size_t size, NativeMessage& out)
{
    if (size < TRANSPORT_HEADER_SIZE)
        return false;

    const std::uint32_t packed = readLE<std::uint32_t>(data);
    const auto declaredSize = static_cast<std::size_t>(packed & PAYLOAD_SIZE_MASK);
    const auto actualSize = size - TRANSPORT_HEADER_SIZE;
    if (declaredSize != actualSize)
        return false;

    out.type = static_cast<PayloadType>((packed >> PAYLOAD_TYPE_SHIFT) & 0xF);
    out.payload.assign(data + TRANSPORT_HEADER_SIZE, data + size);
    return true;
}

bool parseDeviceInfo(const std::uint8_t* payload,
                     std::size_t size,
                     DeviceInfo& out,
                     std::string& error)
{
    if (size < DEVICE_INFO_FIXED_SIZE)
    {
        error = "DEVICE_INFO payload shorter than its fixed block";
        return false;
    }

    const std::uint8_t version = payload[0];
    const std::uint8_t major = payload[1];
    const std::uint8_t minor = payload[2];
    const std::uint8_t patch = payload[3];
    const std::size_t modelLen = payload[4];
    const std::size_t serialLen = payload[5];

    if (size < DEVICE_INFO_FIXED_SIZE + modelLen + serialLen)
    {
        error = "DEVICE_INFO payload truncated";
        return false;
    }
    if (!isSupportedRevision(version))
    {
        error = "unsupported transport revision " + std::to_string(version);
        return false;
    }

    out.protocolVersion = version;
    out.firmwareMajor = major;
    out.firmwareMinor = minor;
    out.firmwarePatch = patch;
    out.model.assign(reinterpret_cast<const char*>(payload + DEVICE_INFO_FIXED_SIZE), modelLen);
    out.serial.assign(
        reinterpret_cast<const char*>(payload + DEVICE_INFO_FIXED_SIZE + modelLen), serialLen);
    return true;
}

std::vector<std::uint8_t> buildDeviceInfoPayload(const DeviceInfo& info)
{
    std::vector<std::uint8_t> out;
    out.push_back(info.protocolVersion);
    out.push_back(info.firmwareMajor);
    out.push_back(info.firmwareMinor);
    out.push_back(info.firmwarePatch);
    out.push_back(static_cast<std::uint8_t>(info.model.size()));
    out.push_back(static_cast<std::uint8_t>(info.serial.size()));
    out.insert(out.end(), info.model.begin(), info.model.end());
    out.insert(out.end(), info.serial.begin(), info.serial.end());
    return out;
}

bool parseSignalConfig(const std::uint8_t* payload,
                       std::size_t size,
                       SignalConfig& out,
                       std::string& error)
{
    if (size < 5)
    {
        error = "SIGNAL_CONFIG payload shorter than its id and name length";
        return false;
    }

    const auto numericId = readLE<std::uint32_t>(payload);
    const std::size_t nameLen = payload[4];
    const std::size_t nameStart = 5;

    if (size < nameStart + nameLen + SIGNAL_CONFIG_FIXED_SIZE)
    {
        error = "SIGNAL_CONFIG payload truncated";
        return false;
    }

    const std::uint8_t* fixed = payload + nameStart + nameLen;

    const std::uint8_t version = fixed[0];
    const std::uint8_t rawSampleType = fixed[1];
    const std::uint8_t rawUnit = fixed[2];
    const std::uint8_t flags = fixed[3];
    const auto rateNum = readLE<std::uint32_t>(fixed + 4);
    const auto rateDen = readLE<std::uint32_t>(fixed + 8);
    const auto rangeLow = readLE<float>(fixed + 12);
    const auto rangeHigh = readLE<float>(fixed + 16);
    const auto samplesPerPacket = readLE<std::uint16_t>(fixed + 20);

    if (!isSupportedRevision(version))
    {
        error = "unsupported transport revision " + std::to_string(version);
        return false;
    }
    if (!isSupportedSampleType(rawSampleType))
    {
        error = "unsupported sample type " + std::to_string(rawSampleType);
        return false;
    }
    if (rateDen == 0)
    {
        error = "sample rate denominator is zero";
        return false;
    }
    if (rateNum == 0)
    {
        error = "sample rate numerator is zero";
        return false;
    }

    out.numericId = numericId;
    out.name.assign(reinterpret_cast<const char*>(payload + nameStart), nameLen);
    out.protocolVersion = version;
    out.sampleType = static_cast<WireSampleType>(rawSampleType);
    out.unitCode = static_cast<UnitCode>(rawUnit);
    out.flags = flags;
    out.sampleRateNum = rateNum;
    out.sampleRateDen = rateDen;
    out.rangeLow = rangeLow;
    out.rangeHigh = rangeHigh;
    out.samplesPerPacket = samplesPerPacket;
    return true;
}

std::vector<std::uint8_t> buildSignalConfigPayload(const SignalConfig& config)
{
    std::vector<std::uint8_t> out;
    appendLE(out, config.numericId);
    out.push_back(static_cast<std::uint8_t>(config.name.size()));
    out.insert(out.end(), config.name.begin(), config.name.end());

    out.push_back(config.protocolVersion);
    out.push_back(static_cast<std::uint8_t>(config.sampleType));
    out.push_back(static_cast<std::uint8_t>(config.unitCode));
    out.push_back(config.flags);
    appendLE(out, config.sampleRateNum);
    appendLE(out, config.sampleRateDen);
    appendLE(out, config.rangeLow);
    appendLE(out, config.rangeHigh);
    appendLE(out, config.samplesPerPacket);
    appendLE(out, static_cast<std::uint16_t>(0));  // reserved
    return out;
}

bool parseDataPacket(const std::uint8_t* payload,
                     std::size_t size,
                     WireSampleType sampleType,
                     DataPacketInfo& out,
                     std::string& error)
{
    if (size < DATA_HEADER_SIZE)
    {
        error = "DAQJAM_DATA payload shorter than its 10-byte header";
        return false;
    }

    const std::size_t width = sampleWidth(sampleType);
    if (width == 0)
    {
        error = "DAQJAM_DATA with an unsupported sample type";
        return false;
    }

    const auto signalId = readLE<std::uint32_t>(payload);
    const auto packetId = readLE<std::uint32_t>(payload + 4);
    const auto sampleCount = readLE<std::uint16_t>(payload + 8);

    const std::size_t expected = static_cast<std::size_t>(sampleCount) * width;
    const std::size_t actual = size - DATA_HEADER_SIZE;
    if (expected != actual)
    {
        error = "DAQJAM_DATA sample block mismatch: header says " +
                std::to_string(sampleCount) + " samples (" + std::to_string(expected) +
                " B), got " + std::to_string(actual) + " B";
        return false;
    }

    out.signalId = signalId;
    out.packetId = packetId;
    out.sampleCount = sampleCount;
    out.samples = payload + DATA_HEADER_SIZE;
    out.sampleBytes = actual;
    return true;
}

std::vector<std::uint8_t> buildDataMessage(std::uint32_t signalId,
                                           std::uint32_t packetId,
                                           const std::uint8_t* samples,
                                           std::size_t sampleBytes,
                                           std::uint16_t sampleCount)
{
    std::vector<std::uint8_t> payload;
    payload.reserve(DATA_HEADER_SIZE + sampleBytes);
    appendLE(payload, signalId);
    appendLE(payload, packetId);
    appendLE(payload, sampleCount);
    if (samples != nullptr && sampleBytes != 0)
        payload.insert(payload.end(), samples, samples + sampleBytes);

    return makeNativeMessage(PayloadType::DaqJamData, payload.data(), payload.size());
}

// --- FrameReader ---------------------------------------------------------

FrameReader::FrameReader(MessageHandler onMessage, ErrorHandler onError, std::size_t maxFrameBytes)
    : onMessage(std::move(onMessage))
    , onError(std::move(onError))
    , maxFrameBytes(maxFrameBytes == 0 ? 4096 : maxFrameBytes)
{
}

void FrameReader::reset()
{
    buffer.clear();
}

void FrameReader::report(const std::string& message)
{
    ++rejected;
    if (onError)
        onError(message);
}

void FrameReader::feed(const std::uint8_t* data, std::size_t size)
{
    if (data != nullptr && size != 0)
        buffer.insert(buffer.end(), data, data + size);

    std::size_t searchFrom = 0;
    std::vector<std::uint8_t> body;

    while (true)
    {
        const auto it =
            std::find(buffer.begin() + static_cast<std::ptrdiff_t>(searchFrom), buffer.end(), FRAME_DELIMITER);
        if (it == buffer.end())
            break;

        const auto delimiterAt = static_cast<std::size_t>(it - buffer.begin());
        const std::size_t encodedSize = delimiterAt - searchFrom;

        if (encodedSize == 0)
        {
            // Back-to-back delimiters: the leading delimiter of a frame, or
            // padding. Nothing to decode.
            searchFrom = delimiterAt + 1;
            continue;
        }

        const std::uint8_t* encoded = buffer.data() + searchFrom;

        if (!cobsDecode(encoded, encodedSize, body))
        {
            report("malformed COBS frame");
        }
        else if (body.size() < TRANSPORT_HEADER_SIZE + CRC_SIZE)
        {
            report("frame shorter than a 4-byte header plus CRC");
        }
        else
        {
            const std::size_t messageSize = body.size() - CRC_SIZE;
            const std::uint16_t framed = readLE<std::uint16_t>(body.data() + messageSize);
            const std::uint16_t computed = crc16(body.data(), messageSize);
            if (framed != computed)
            {
                report("CRC mismatch");
            }
            else
            {
                NativeMessage message;
                if (!parseNativeMessage(body.data(), messageSize, message))
                {
                    report("native payload length mismatch");
                }
                else
                {
                    ++accepted;
                    if (onMessage)
                        onMessage(message);
                }
            }
        }

        searchFrom = delimiterAt + 1;
    }

    // Drop everything consumed so far.
    if (searchFrom != 0)
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(searchFrom));

    // A partial frame is normal, an unbounded one is not: without a delimiter
    // in sight the line is either desynchronised or not speaking this
    // protocol, and the buffer must not grow forever.
    if (buffer.size() > maxFrameBytes)
    {
        report("no delimiter within " + std::to_string(maxFrameBytes) + " bytes, discarding");
        buffer.erase(buffer.begin(),
                     buffer.begin() + static_cast<std::ptrdiff_t>(buffer.size() - maxFrameBytes));
    }
}

}  // namespace daqjam
