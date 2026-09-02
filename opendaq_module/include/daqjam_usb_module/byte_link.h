/*
 * Byte transports for the DAQ Jam host module.
 *
 * The device connects over USB CDC serial, which on Windows is an ordinary
 * COM port. A second implementation carries the same framing over TCP, which
 * exists for a practical reason: it makes the module testable end to end
 * against the Python device simulator without an Arduino plugged in, and
 * without needing a virtual COM port driver such as com0com.
 *
 * Both are behind one interface so the function block's state machine never
 * knows which it is talking to.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace daqjam
{

class ByteLink
{
public:
    virtual ~ByteLink() = default;

    /// Opens the link. On failure returns false and sets error.
    virtual bool open(std::string& error) = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    /**
     * Reads whatever is available, waiting at most timeoutMs.
     *
     * Returns the number of bytes read, 0 on timeout, and -1 on a link error
     * (at which point the caller should close and reconnect). A short read is
     * normal and expected: the frame reader reassembles across chunks.
     */
    virtual std::ptrdiff_t read(std::uint8_t* buffer, std::size_t size, unsigned timeoutMs) = 0;

    /// Writes all bytes. Returns false if the link failed.
    virtual bool write(const std::uint8_t* data, std::size_t size) = 0;

    /// Human-readable description, for logs and component status messages.
    virtual std::string describe() const = 0;
};

/**
 * Builds a link from a connection string:
 *
 *   "COM3", "COM12"           -> serial port (Windows; COM10+ handled)
 *   "\\\\.\\COM3"             -> serial port, explicit device path
 *   "/dev/ttyACM0"            -> serial port (POSIX)
 *   "tcp://127.0.0.1:9001"    -> TCP client, for the simulator
 *
 * Returns nullptr and sets error if the string is not recognised.
 */
std::unique_ptr<ByteLink> makeByteLink(const std::string& connectionString,
                                       unsigned baudRate,
                                       std::string& error);

}  // namespace daqjam
