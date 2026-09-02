/*
 * Serial port discovery for the DAQ Jam device module.
 *
 * A Device, unlike a function block, is expected to be discoverable: openDAQ
 * asks the module for available devices and the GUI lists them in its Add
 * Device dialog. For a USB device that means enumerating serial ports and
 * deciding which ones are ours.
 *
 * The decision is made on the USB vendor/product id rather than by probing.
 * Probing would mean opening each port and sending an INIT_REQUEST, which on a
 * serial port is intrusive -- it asserts DTR and so resets any Arduino on the
 * other end, and opening a Bluetooth virtual port can block for a long time.
 * A VID/PID allowlist is cheap, side-effect free, and on a typical machine
 * excludes exactly the things you want excluded: legacy ACPI ports and
 * Bluetooth serial links.
 *
 * Nothing is ever unreachable because of the allowlist: addDevice() with an
 * explicit daqjam://COMn always works, discovered or not.
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace daqjam
{

struct SerialPortInfo
{
    std::string port;          ///< "COM6", or "/dev/ttyACM0" on POSIX
    std::string description;   ///< friendly name, e.g. "Arduino Uno (COM6)"
    std::string manufacturer;  ///< e.g. "Arduino LLC (www.arduino.cc)"
    std::uint16_t vid{0};
    std::uint16_t pid{0};
    /// Serial from the USB descriptor. Empty when the bridge reports none,
    /// which is normal for CH340 clones and is why the device can also report
    /// its own serial over the wire.
    std::string usbSerial;

    bool hasUsbId() const
    {
        return vid != 0 || pid != 0;
    }
};

using UsbId = std::pair<std::uint16_t, std::uint16_t>;

/**
 * Default allowlist: boards known to carry DAQ Jam firmware.
 *
 * Genuine Arduino USB ids plus the two bridge chips almost every clone uses.
 * A clone's bridge identifies the *bridge*, not the board, so these entries
 * are necessarily broad -- a CH340 could be any of a hundred devices. That is
 * the accepted cost of discovering clones at all; the handshake still decides
 * whether anything DAQ Jam is actually there.
 */
const std::vector<UsbId>& defaultUsbAllowlist();

/// True if the id is on the given allowlist.
bool isAllowedUsbId(const std::vector<UsbId>& allowlist, std::uint16_t vid, std::uint16_t pid);

/**
 * Parse "USB\VID_2341&PID_0043&REV_0001" into vid/pid.
 *
 * Pure and case-insensitive, so it is unit-testable without any hardware.
 * Returns false if the string carries no VID_/PID_ pair.
 */
bool parseUsbIds(const std::string& hardwareId, std::uint16_t& vid, std::uint16_t& pid);

/**
 * Extract the serial from a device instance id such as
 * "USB\VID_2341&PID_0043\342333034393512030A1".
 *
 * Windows substitutes a generated instance id when the device reports no
 * serial, and those contain an '&'. Returns false for such ids rather than
 * passing a fake serial off as a real one.
 */
bool parseUsbSerial(const std::string& instanceId, std::string& serial);

/// Every serial port currently present, whether or not it looks like ours.
std::vector<SerialPortInfo> enumerateSerialPorts();

/// Only the ports whose USB id is on the allowlist.
std::vector<SerialPortInfo> discoverDaqJamPorts(const std::vector<UsbId>& allowlist);

}  // namespace daqjam
