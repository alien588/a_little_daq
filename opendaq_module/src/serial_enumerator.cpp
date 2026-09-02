#include <daqjam_usb_module/serial_enumerator.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <setupapi.h>
    #include <devguid.h>
#else
    #include <dirent.h>
    #include <fstream>
#endif

namespace daqjam
{

namespace
{

std::string upper(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return value;
}

/// Parse exactly four hex digits following a marker such as "VID_".
bool hexAfter(const std::string& text, const std::string& marker, std::uint16_t& out)
{
    const auto at = text.find(marker);
    if (at == std::string::npos || at + marker.size() + 4 > text.size())
        return false;

    std::uint16_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        const char c = text[at + marker.size() + i];
        std::uint16_t digit;
        if (c >= '0' && c <= '9')
            digit = static_cast<std::uint16_t>(c - '0');
        else if (c >= 'A' && c <= 'F')
            digit = static_cast<std::uint16_t>(c - 'A' + 10);
        else
            return false;
        value = static_cast<std::uint16_t>((value << 4) | digit);
    }
    out = value;
    return true;
}

}  // namespace

const std::vector<UsbId>& defaultUsbAllowlist()
{
    static const std::vector<UsbId> allowlist = {
        {0x2341, 0x0043},  // Arduino Uno R3
        {0x2341, 0x0001},  // Arduino Uno (older revision)
        {0x2A03, 0x0043},  // Arduino.org Uno
        {0x2341, 0x0243},  // Arduino Uno WiFi / newer
        {0x1A86, 0x7523},  // CH340 bridge, used by most clones
        {0x1A86, 0x7522},  // CH340 variant
        {0x0403, 0x6001},  // FTDI FT232, older clones
        {0x10C4, 0xEA60},  // Silicon Labs CP210x
    };
    return allowlist;
}

bool isAllowedUsbId(const std::vector<UsbId>& allowlist, std::uint16_t vid, std::uint16_t pid)
{
    return std::find(allowlist.begin(), allowlist.end(), UsbId{vid, pid}) != allowlist.end();
}

bool parseUsbIds(const std::string& hardwareId, std::uint16_t& vid, std::uint16_t& pid)
{
    const std::string text = upper(hardwareId);
    std::uint16_t v = 0;
    std::uint16_t p = 0;
    if (!hexAfter(text, "VID_", v) || !hexAfter(text, "PID_", p))
        return false;
    vid = v;
    pid = p;
    return true;
}

bool parseUsbSerial(const std::string& instanceId, std::string& serial)
{
    const auto lastSep = instanceId.find_last_of("\\/");
    if (lastSep == std::string::npos || lastSep + 1 >= instanceId.size())
        return false;

    const std::string tail = instanceId.substr(lastSep + 1);
    if (tail.empty())
        return false;

    // Windows generates an instance id containing '&' when the device reports
    // no serial of its own. Passing that off as a serial number would be a lie
    // that also changes if the board is moved to another USB port.
    if (tail.find('&') != std::string::npos)
        return false;

    serial = tail;
    return true;
}

#ifdef _WIN32

std::vector<SerialPortInfo> enumerateSerialPorts()
{
    std::vector<SerialPortInfo> ports;

    const HDEVINFO set =
        ::SetupDiGetClassDevsA(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE)
        return ports;

    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);

    for (DWORD index = 0; ::SetupDiEnumDeviceInfo(set, index, &data); ++index)
    {
        SerialPortInfo info;

        // The port name lives in the device's own registry key, which is more
        // reliable than parsing "(COMn)" out of the friendly name.
        const HKEY key = ::SetupDiOpenDevRegKey(
            set, &data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (key != INVALID_HANDLE_VALUE)
        {
            char portName[64]{};
            DWORD size = sizeof(portName);
            DWORD type = 0;
            if (::RegQueryValueExA(key,
                                   "PortName",
                                   nullptr,
                                   &type,
                                   reinterpret_cast<LPBYTE>(portName),
                                   &size) == ERROR_SUCCESS)
            {
                info.port = portName;
            }
            ::RegCloseKey(key);
        }

        // GUID_DEVCLASS_PORTS covers parallel ports too, so LPT1 shows up here
        // and would be offered as a candidate DAQ device. Only COMn is a
        // serial port we could ever talk to.
        if (info.port.rfind("COM", 0) != 0)
            continue;

        char buffer[512]{};
        DWORD size = sizeof(buffer);
        if (::SetupDiGetDeviceRegistryPropertyA(set,
                                                &data,
                                                SPDRP_FRIENDLYNAME,
                                                nullptr,
                                                reinterpret_cast<PBYTE>(buffer),
                                                size,
                                                nullptr))
        {
            info.description = buffer;
        }

        std::memset(buffer, 0, sizeof(buffer));
        if (::SetupDiGetDeviceRegistryPropertyA(set,
                                                &data,
                                                SPDRP_MFG,
                                                nullptr,
                                                reinterpret_cast<PBYTE>(buffer),
                                                sizeof(buffer),
                                                nullptr))
        {
            info.manufacturer = buffer;
        }

        std::memset(buffer, 0, sizeof(buffer));
        if (::SetupDiGetDeviceRegistryPropertyA(set,
                                                &data,
                                                SPDRP_HARDWAREID,
                                                nullptr,
                                                reinterpret_cast<PBYTE>(buffer),
                                                sizeof(buffer),
                                                nullptr))
        {
            std::uint16_t vid = 0;
            std::uint16_t pid = 0;
            if (parseUsbIds(buffer, vid, pid))
            {
                info.vid = vid;
                info.pid = pid;
            }
        }

        char instanceId[512]{};
        if (::SetupDiGetDeviceInstanceIdA(set, &data, instanceId, sizeof(instanceId), nullptr))
        {
            // Only a USB device can have a USB serial. A legacy ACPI port's
            // instance id ends in a plain enumeration index ("ACPI\PNP0501\1"),
            // which parseUsbSerial would otherwise happily return as "1".
            const std::string id = upper(instanceId);
            if (id.rfind("USB", 0) == 0)
            {
                std::string serial;
                if (parseUsbSerial(instanceId, serial))
                    info.usbSerial = serial;
            }
        }

        ports.push_back(std::move(info));
    }

    ::SetupDiDestroyDeviceInfoList(set);
    return ports;
}

#else  // POSIX

std::vector<SerialPortInfo> enumerateSerialPorts()
{
    // Enough for Linux: walk /sys/class/tty and read the USB ids of any device
    // that has them. Not exercised on this project's Windows host, but it keeps
    // the module buildable elsewhere.
    std::vector<SerialPortInfo> ports;

    DIR* dir = ::opendir("/sys/class/tty");
    if (dir == nullptr)
        return ports;

    const auto readFile = [](const std::string& path, std::string& out) {
        std::ifstream stream(path);
        if (!stream)
            return false;
        std::getline(stream, out);
        return !out.empty();
    };

    while (const dirent* entry = ::readdir(dir))
    {
        const std::string name = entry->d_name;
        if (name.rfind("ttyACM", 0) != 0 && name.rfind("ttyUSB", 0) != 0)
            continue;

        SerialPortInfo info;
        info.port = "/dev/" + name;

        const std::string base = "/sys/class/tty/" + name + "/device/../";
        std::string text;
        if (readFile(base + "idVendor", text))
        {
            std::uint16_t vid = 0;
            if (hexAfter("VID_" + upper(text), "VID_", vid))
                info.vid = vid;
        }
        if (readFile(base + "idProduct", text))
        {
            std::uint16_t pid = 0;
            if (hexAfter("PID_" + upper(text), "PID_", pid))
                info.pid = pid;
        }
        if (readFile(base + "serial", text))
            info.usbSerial = text;
        if (readFile(base + "product", text))
            info.description = text;
        if (readFile(base + "manufacturer", text))
            info.manufacturer = text;

        ports.push_back(std::move(info));
    }

    ::closedir(dir);
    return ports;
}

#endif

std::vector<SerialPortInfo> discoverDaqJamPorts(const std::vector<UsbId>& allowlist)
{
    std::vector<SerialPortInfo> found;
    for (auto& port : enumerateSerialPorts())
    {
        if (port.hasUsbId() && isAllowedUsbId(allowlist, port.vid, port.pid))
            found.push_back(std::move(port));
    }
    return found;
}

}  // namespace daqjam
