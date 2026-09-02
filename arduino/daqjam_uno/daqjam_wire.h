/*
 * DAQ Jam USB transport, device side (ATmega328P / Arduino Uno R3).
 *
 * The counterpart of usb_framing.py (reference implementation) and
 * opendaq_module/include/daqjam_usb_module/usb_wire.h (host decoder). All
 * three must agree byte for byte; the Python one is the source of truth.
 *
 * Written for 2 kB of SRAM: every buffer is a fixed-size static, nothing is
 * allocated, and COBS encoding happens into one scratch buffer sized from
 * SAMPLES_PER_PACKET at compile time.
 */

#ifndef DAQJAM_WIRE_H
#define DAQJAM_WIRE_H

#include <Arduino.h>
#include <stdint.h>

// --- Native Streaming payload types -------------------------------------
// openDAQ uses 1..11 of the 4-bit space; 14 and 15 are DAQ Jam extensions
// taken from the top of the range so upstream additions do not collide.

enum : uint8_t
{
    PT_STREAMING_PACKET = 1,
    PT_SIGNAL_AVAILABLE = 2,
    PT_SIGNAL_UNAVAILABLE = 3,
    PT_SUBSCRIBE_COMMAND = 4,
    PT_UNSUBSCRIBE_COMMAND = 5,
    PT_INIT_DONE = 6,
    PT_SUBSCRIBE_ACK = 7,
    PT_UNSUBSCRIBE_ACK = 8,
    PT_INIT_REQUEST = 11,
    PT_DAQJAM_DEVICE_INFO = 13,
    PT_DAQJAM_DATA = 14,
    PT_DAQJAM_SIGNAL_CONFIG = 15,
};

// openDAQ SampleType values carried on this wire
enum : uint8_t
{
    ST_UINT16 = 5,
    ST_INT16 = 6,
};

// Unit codes (see usb_framing.py)
enum : uint8_t
{
    UNIT_NONE = 0,
    UNIT_VOLT = 1,
    UNIT_COUNTS = 5,
};

static const uint8_t CONFIG_FLAG_RAW_COUNTS = 0x01;
// Revision 2 added DAQJAM_DEVICE_INFO.
static const uint8_t TRANSPORT_REVISION = 2;
static const uint8_t FRAME_DELIMITER = 0x00;

// --- CRC-16/CCITT-FALSE -------------------------------------------------
// poly 0x1021, init 0xFFFF, no reflection, no final xor. Bitwise rather than
// table-driven: ~40 bytes of flash instead of a 512-byte table, and at these
// frame sizes the cost is irrelevant.

uint16_t daqjamCrc16(const uint8_t* data, uint8_t length, uint16_t crc = 0xFFFF);

// --- Framing ------------------------------------------------------------

/**
 * COBS-encode body into out, writing a delimiter before and after.
 *
 * Returns the number of bytes written to out. out must have room for
 * bodyLength + bodyLength/254 + 3.
 *
 * The leading delimiter costs one byte and means that a host attaching
 * mid-transmission, or a dropped byte, costs only the partial frame rather
 * than also taking down the frame that follows it.
 */
uint8_t daqjamCobsEncodeFrame(const uint8_t* body, uint8_t bodyLength, uint8_t* out);

/// COBS-decode in place. Returns the decoded length, or 0 if malformed.
uint8_t daqjamCobsDecode(const uint8_t* data, uint8_t length, uint8_t* out, uint8_t outCapacity);

/**
 * Write the 4-byte Native Streaming transport header into out.
 *
 * Bit-identical to openDAQ's TransportHeader, which writes a host-order
 * uint32_t with the payload type in the top 4 bits and the size in the low 28.
 * AVR is little-endian, like x86-64, so no byte swapping is needed.
 */
void daqjamWriteHeader(uint8_t* out, uint8_t payloadType, uint16_t payloadSize);

// --- Little-endian scalar writers ---------------------------------------

inline void daqjamPutU16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t) (v & 0xFF);
    p[1] = (uint8_t) (v >> 8);
}

inline void daqjamPutU32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t) (v & 0xFF);
    p[1] = (uint8_t) ((v >> 8) & 0xFF);
    p[2] = (uint8_t) ((v >> 16) & 0xFF);
    p[3] = (uint8_t) ((v >> 24) & 0xFF);
}

inline void daqjamPutF32(uint8_t* p, float v)
{
    memcpy(p, &v, 4);  // AVR float is IEEE-754 little-endian, same as the host
}

inline uint32_t daqjamGetU32(const uint8_t* p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) |
           ((uint32_t) p[3] << 24);
}

#endif  // DAQJAM_WIRE_H
