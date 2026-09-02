#include "daqjam_wire.h"

uint16_t daqjamCrc16(const uint8_t* data, uint8_t length, uint16_t crc)
{
    for (uint8_t i = 0; i < length; ++i)
    {
        crc ^= (uint16_t) data[i] << 8;
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc & 0x8000) ? (uint16_t) ((crc << 1) ^ 0x1021) : (uint16_t) (crc << 1);
    }
    return crc;
}

uint8_t daqjamCobsEncodeFrame(const uint8_t* body, uint8_t bodyLength, uint8_t* out)
{
    uint8_t written = 0;
    out[written++] = FRAME_DELIMITER;  // leading delimiter

    uint8_t codeIndex = written;
    out[written++] = 0;  // placeholder for the first group's code byte
    uint8_t code = 1;

    for (uint8_t i = 0; i < bodyLength; ++i)
    {
        if (body[i] != 0)
        {
            out[written++] = body[i];
            ++code;
            if (code == 0xFF)
            {
                out[codeIndex] = code;
                codeIndex = written;
                out[written++] = 0;
                code = 1;
            }
        }
        else
        {
            out[codeIndex] = code;
            codeIndex = written;
            out[written++] = 0;
            code = 1;
        }
    }
    out[codeIndex] = code;

    out[written++] = FRAME_DELIMITER;  // trailing delimiter ends the frame
    return written;
}

uint8_t daqjamCobsDecode(const uint8_t* data, uint8_t length, uint8_t* out, uint8_t outCapacity)
{
    uint8_t index = 0;
    uint8_t written = 0;

    while (index < length)
    {
        const uint8_t code = data[index];
        if (code == 0)
            return 0;  // 0x00 cannot appear inside a frame body
        ++index;

        const uint8_t end = index + code - 1;
        if (end > length)
            return 0;  // truncated group

        while (index < end)
        {
            if (written >= outCapacity)
                return 0;
            out[written++] = data[index++];
        }

        if (code != 0xFF && index < length)
        {
            if (written >= outCapacity)
                return 0;
            out[written++] = 0;
        }
    }
    return written;
}

void daqjamWriteHeader(uint8_t* out, uint8_t payloadType, uint16_t payloadSize)
{
    const uint32_t packed = ((uint32_t) (payloadType & 0x0F) << 28) | (uint32_t) payloadSize;
    daqjamPutU32(out, packed);
}
