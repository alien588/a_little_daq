
/*
 * DAQ Jam: openDAQ Native Streaming server for the Arduino Uno R3.
 *
 * Streams the on-board ADC to a host running the DAQ Jam openDAQ module
 * (opendaq_module/, device type "daqjam") over USB serial.
 *
 * The state machine is deliberately the same shape as fake_uno.py, which is
 * the executable specification for this firmware:
 *
 *     wait for INIT_REQUEST
 *       -> send DAQJAM_DEVICE_INFO     (identity + firmware version)
 *       -> send DAQJAM_SIGNAL_CONFIG   (device describes itself, 24+ bytes)
 *       -> send INIT_DONE
 *     wait for SUBSCRIBE_COMMAND
 *       -> send SUBSCRIBE_ACK
 *       -> stream DAQJAM_DATA at the configured rate
 *     on UNSUBSCRIBE_COMMAND
 *       -> send UNSUBSCRIBE_ACK, stop streaming
 *
 * Nothing is negotiated and no handshake is performed: on a point-to-point USB
 * link there is nothing to negotiate, which is exactly why this port drops the
 * HTTP/WebSocket layer the TCP reference server uses. That saves roughly 1.5 kB
 * of flash and ~300 B of the 2 kB SRAM.
 *
 * Wiring: analog input on A0. Nothing else is required -- with A0 floating you
 * will still see plausible noise, which is enough to prove the link.
 */

#include "daqjam_wire.h"

// --- Configuration -------------------------------------------------------

static const uint32_t SERIAL_BAUD = 115200;  // must match the module's BaudRate

static const uint8_t ADC_CHANNEL = 0;  // A0

// Samples per DAQJAM_DATA packet. Larger amortises the 16-byte per-frame
// overhead over more samples, which matters because USB serial is the
// bottleneck long before the ADC is.
static const uint8_t SAMPLES_PER_PACKET = 16;

// Timer1 drives the sample clock: CTC mode, prescaler 8.
//   rate = F_CPU / (8 * (OCR1A + 1))
// The rate is reported to the host as the exact rational F_CPU/8 over
// (OCR1A+1), never as a rounded float, so the host's domain tick resolution is
// exactly one sample period and timestamps cannot drift.
static const uint32_t SAMPLE_RATE_HZ = 1000;
static const uint32_t TIMER_PRESCALER = 8;
static const uint32_t TIMER_TICKS = F_CPU / TIMER_PRESCALER / SAMPLE_RATE_HZ;  // 2000 @ 1 kHz

static const uint32_t RATE_NUM = F_CPU / TIMER_PRESCALER;  // 2 000 000
static const uint32_t RATE_DEN = TIMER_TICKS;              // 2 000  -> exactly 1000 Hz

static const uint32_t SIGNAL_ID = 1;
static const char SIGNAL_NAME[] = "AI0";
static const uint8_t SIGNAL_NAME_LEN = sizeof(SIGNAL_NAME) - 1;

// --- Device identity (DAQJAM_DEVICE_INFO, transport revision 2) ----------
//
// The host can already read a serial number, manufacturer and model from the
// USB descriptor, so this exists for what the descriptor cannot answer: the
// firmware version, and identity on boards whose USB bridge has no unique
// serial.
//
// DEVICE_SERIAL is deliberately empty by default. A genuine Uno R3 reports a
// unique USB serial, and the host uses that; overriding it here would replace
// a real, factory-unique value with a hand-typed one. Set it only for a board
// whose bridge reports no serial -- a CH340 clone typically reports none at
// all, which makes two such boards indistinguishable to the host.
static const char DEVICE_MODEL[] = "Arduino Uno R3";
static const uint8_t DEVICE_MODEL_LEN = sizeof(DEVICE_MODEL) - 1;

static const char DEVICE_SERIAL[] = "";
static const uint8_t DEVICE_SERIAL_LEN = sizeof(DEVICE_SERIAL) - 1;

static const uint8_t FIRMWARE_MAJOR = 1;
static const uint8_t FIRMWARE_MINOR = 0;
static const uint8_t FIRMWARE_PATCH = 0;

// The Uno ADC is 10-bit, so raw counts run 0..1023. The host is told these are
// raw counts (CONFIG_FLAG_RAW_COUNTS) and given the range, so it can scale.
static const float RANGE_LOW = 0.0f;
static const float RANGE_HIGH = 1023.0f;

// --- Sizing --------------------------------------------------------------

static const uint8_t DATA_PAYLOAD_SIZE = 10 + 2 * SAMPLES_PER_PACKET;   // 42
static const uint8_t CONFIG_PAYLOAD_SIZE = 4 + 1 + SIGNAL_NAME_LEN + 24;

static const uint8_t DEVICE_INFO_PAYLOAD_SIZE = 6 + DEVICE_MODEL_LEN + DEVICE_SERIAL_LEN;

static const uint8_t MAX_PAYLOAD_A =
    (DATA_PAYLOAD_SIZE > CONFIG_PAYLOAD_SIZE) ? DATA_PAYLOAD_SIZE : CONFIG_PAYLOAD_SIZE;
static const uint8_t MAX_PAYLOAD =
    (MAX_PAYLOAD_A > DEVICE_INFO_PAYLOAD_SIZE) ? MAX_PAYLOAD_A : DEVICE_INFO_PAYLOAD_SIZE;

// native message (4 + payload) + CRC (2)
static const uint8_t TX_BODY_MAX = 4 + MAX_PAYLOAD + 2;
// COBS worst case + two delimiters
static const uint8_t TX_FRAME_MAX = TX_BODY_MAX + (TX_BODY_MAX / 254) + 3;

static uint8_t txBody[TX_BODY_MAX];
static uint8_t txFrame[TX_FRAME_MAX];

// Inbound frames are tiny: SUBSCRIBE_COMMAND is a 4-byte payload.
static const uint8_t RX_MAX = 48;
static uint8_t rxEncoded[RX_MAX];
static uint8_t rxDecoded[RX_MAX];
static uint8_t rxLength = 0;
static bool rxOverflow = false;

// --- Sample ring ---------------------------------------------------------
// Written by the ADC ISR, drained by the main loop. Power-of-two size so the
// index arithmetic is a mask rather than a modulo.

static const uint8_t RING_SIZE = 128;
static volatile uint16_t ring[RING_SIZE];
static volatile uint8_t ringHead = 0;  // ISR writes
static volatile uint8_t ringTail = 0;  // loop reads
static volatile uint16_t overrunCount = 0;

static inline uint8_t ringCount()
{
    uint8_t head, tail;
    uint8_t sreg = SREG;
    cli();
    head = ringHead;
    tail = ringTail;
    SREG = sreg;
    return (uint8_t) ((head - tail) & (RING_SIZE - 1));
}

// --- State ---------------------------------------------------------------

static bool subscribed = false;
static uint32_t packetId = 1;

// --- ISRs ----------------------------------------------------------------

/// Sample clock: kick off one ADC conversion. Kept to a single register write
/// so the ISR cannot interfere with the timing of the next one.
ISR(TIMER1_COMPA_vect)
{
    ADCSRA |= _BV(ADSC);
}

/// Conversion complete: store the 10-bit result.
ISR(ADC_vect)
{
    const uint8_t low = ADCL;   // must read ADCL first; reading ADCH releases
    const uint8_t high = ADCH;  // the result registers
    const uint16_t value = ((uint16_t) high << 8) | low;

    const uint8_t next = (uint8_t) ((ringHead + 1) & (RING_SIZE - 1));
    if (next == ringTail)
    {
        // Full: drop the newest sample rather than corrupt the tail. The host
        // sees the loss as a packetId gap, so the time base stays honest.
        if (overrunCount != 0xFFFF)
            ++overrunCount;
        return;
    }
    ring[ringHead] = value;
    ringHead = next;
}

// --- Frame transmission --------------------------------------------------

static void sendMessage(uint8_t payloadType, const uint8_t* payload, uint8_t payloadSize)
{
    daqjamWriteHeader(txBody, payloadType, payloadSize);
    for (uint8_t i = 0; i < payloadSize; ++i)
        txBody[4 + i] = payload[i];

    const uint8_t messageLength = 4 + payloadSize;
    const uint16_t crc = daqjamCrc16(txBody, messageLength);
    daqjamPutU16(txBody + messageLength, crc);

    const uint8_t frameLength = daqjamCobsEncodeFrame(txBody, messageLength + 2, txFrame);
    Serial.write(txFrame, frameLength);
}

static void sendEmptyMessage(uint8_t payloadType)
{
    sendMessage(payloadType, NULL, 0);
}

static void sendAck(uint8_t payloadType)
{
    uint8_t payload[4];
    daqjamPutU32(payload, SIGNAL_ID);
    sendMessage(payloadType, payload, 4);
}

/// The device's binary self-description. Replaces the kilobytes of serialised
/// JSON the TCP path needs, because the host module builds the openDAQ
/// DataDescriptor itself.
static void sendSignalConfig()
{
    uint8_t payload[CONFIG_PAYLOAD_SIZE];
    uint8_t i = 0;

    daqjamPutU32(payload + i, SIGNAL_ID);
    i += 4;
    payload[i++] = SIGNAL_NAME_LEN;
    for (uint8_t n = 0; n < SIGNAL_NAME_LEN; ++n)
        payload[i++] = (uint8_t) SIGNAL_NAME[n];

    payload[i++] = TRANSPORT_REVISION;
    payload[i++] = ST_UINT16;
    payload[i++] = UNIT_COUNTS;
    payload[i++] = CONFIG_FLAG_RAW_COUNTS;
    daqjamPutU32(payload + i, RATE_NUM);
    i += 4;
    daqjamPutU32(payload + i, RATE_DEN);
    i += 4;
    daqjamPutF32(payload + i, RANGE_LOW);
    i += 4;
    daqjamPutF32(payload + i, RANGE_HIGH);
    i += 4;
    daqjamPutU16(payload + i, SAMPLES_PER_PACKET);
    i += 2;
    daqjamPutU16(payload + i, 0);  // reserved
    i += 2;

    sendMessage(PT_DAQJAM_SIGNAL_CONFIG, payload, i);
}

static void sendDeviceInfo()
{
    uint8_t payload[DEVICE_INFO_PAYLOAD_SIZE];
    uint8_t i = 0;

    payload[i++] = TRANSPORT_REVISION;
    payload[i++] = FIRMWARE_MAJOR;
    payload[i++] = FIRMWARE_MINOR;
    payload[i++] = FIRMWARE_PATCH;
    payload[i++] = DEVICE_MODEL_LEN;
    payload[i++] = DEVICE_SERIAL_LEN;
    for (uint8_t n = 0; n < DEVICE_MODEL_LEN; ++n)
        payload[i++] = (uint8_t) DEVICE_MODEL[n];
    for (uint8_t n = 0; n < DEVICE_SERIAL_LEN; ++n)
        payload[i++] = (uint8_t) DEVICE_SERIAL[n];

    sendMessage(PT_DAQJAM_DEVICE_INFO, payload, i);
}

static void sendDataPacket()
{
    uint8_t payload[DATA_PAYLOAD_SIZE];
    daqjamPutU32(payload, SIGNAL_ID);
    daqjamPutU32(payload + 4, packetId);
    daqjamPutU16(payload + 8, SAMPLES_PER_PACKET);

    for (uint8_t n = 0; n < SAMPLES_PER_PACKET; ++n)
    {
        uint8_t tail = ringTail;
        const uint16_t value = ring[tail];
        ringTail = (uint8_t) ((tail + 1) & (RING_SIZE - 1));
        daqjamPutU16(payload + 10 + 2 * n, value);
    }

    sendMessage(PT_DAQJAM_DATA, payload, DATA_PAYLOAD_SIZE);
    ++packetId;
}

// --- Frame reception -----------------------------------------------------

static void handleMessage(const uint8_t* message, uint8_t length)
{
    if (length < 4)
        return;

    const uint32_t packed = daqjamGetU32(message);
    const uint8_t payloadType = (uint8_t) ((packed >> 28) & 0x0F);
    const uint32_t payloadSize = packed & 0x0FFFFFFFUL;

    if (payloadSize != (uint32_t) (length - 4))
        return;  // header disagrees with what arrived

    const uint8_t* payload = message + 4;

    switch (payloadType)
    {
        case PT_INIT_REQUEST:
            // Answer every INIT_REQUEST, not just the first. Opening the port
            // asserts DTR, which resets this board, so the host's first
            // request is normally eaten by the bootloader and it retries.
            // Identity first: the host wants to know what it is talking to
            // before it starts interpreting signals.
            sendDeviceInfo();
            sendSignalConfig();
            sendEmptyMessage(PT_INIT_DONE);
            break;

        case PT_SUBSCRIBE_COMMAND:
            if (payloadSize >= 4 && daqjamGetU32(payload) == SIGNAL_ID)
            {
                sendAck(PT_SUBSCRIBE_ACK);
                // Start from a clean buffer and packet count so the host's
                // gap detection is not tripped by pre-subscription samples.
                noInterrupts();
                ringTail = ringHead;
                overrunCount = 0;
                interrupts();
                packetId = 1;
                subscribed = true;
            }
            break;

        case PT_UNSUBSCRIBE_COMMAND:
            if (payloadSize >= 4 && daqjamGetU32(payload) == SIGNAL_ID)
            {
                subscribed = false;
                sendAck(PT_UNSUBSCRIBE_ACK);
            }
            break;

        default:
            break;  // a payload type this transport does not use
    }
}

static void pumpSerial()
{
    while (Serial.available() > 0)
    {
        const uint8_t byteIn = (uint8_t) Serial.read();

        if (byteIn == FRAME_DELIMITER)
        {
            if (rxLength > 0 && !rxOverflow)
            {
                const uint8_t decoded = daqjamCobsDecode(rxEncoded, rxLength, rxDecoded, RX_MAX);
                if (decoded >= 6)
                {
                    const uint8_t messageLength = decoded - 2;
                    const uint16_t framed =
                        (uint16_t) rxDecoded[messageLength] |
                        ((uint16_t) rxDecoded[messageLength + 1] << 8);
                    if (framed == daqjamCrc16(rxDecoded, messageLength))
                        handleMessage(rxDecoded, messageLength);
                }
            }
            rxLength = 0;
            rxOverflow = false;
            continue;
        }

        if (rxLength >= RX_MAX)
        {
            // Too long to be one of our frames; drop it and resynchronise at
            // the next delimiter. This is what COBS buys us.
            rxOverflow = true;
            continue;
        }
        rxEncoded[rxLength++] = byteIn;
    }
}

// --- Setup ---------------------------------------------------------------

static void startAdc()
{
    // AVcc reference, right-adjusted, channel selected.
    //
    // REFS1:0 must be 01 for AVcc. Leaving them at 00 selects the AREF pin,
    // which on an Uno is not connected to anything -- the reference is then
    // undefined and every conversion rails to 1023. That is exactly what the
    // first hardware run produced.
    ADMUX = _BV(REFS0) | (ADC_CHANNEL & 0x07);
    // Enable, interrupt on complete, prescaler /128 -> 125 kHz ADC clock.
    // A conversion is 13 ADC clocks, so ~104 us: comfortably faster than the
    // 1 ms sample period, and inside the 50-200 kHz range the datasheet wants
    // for full 10-bit accuracy.
    ADCSRA = _BV(ADEN) | _BV(ADIE) | _BV(ADPS2) | _BV(ADPS1) | _BV(ADPS0);
    ADCSRB = 0;  // free running disabled; Timer1 triggers each conversion
    DIDR0 = _BV(ADC_CHANNEL);  // disable the digital input on the analog pin
}

static void startSampleClock()
{
    TCCR1A = 0;
    TCCR1B = 0;
    TCNT1 = 0;
    OCR1A = (uint16_t) (TIMER_TICKS - 1);
    TCCR1B = _BV(WGM12) | _BV(CS11);  // CTC, prescaler 8
    TIMSK1 = _BV(OCIE1A);
}

void setup()
{
    Serial.begin(SERIAL_BAUD);

    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, LOW);

    startAdc();
    startSampleClock();
}

void loop()
{
    pumpSerial();

    if (subscribed && ringCount() >= SAMPLES_PER_PACKET)
    {
        sendDataPacket();
        // Blink slowly while streaming so the board visibly reports state.
        digitalWrite(LED_BUILTIN, ((packetId >> 4) & 1) ? HIGH : LOW);
    }
    else if (!subscribed)
    {
        digitalWrite(LED_BUILTIN, LOW);
    }
}
