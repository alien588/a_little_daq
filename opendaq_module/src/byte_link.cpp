#include <daqjam_usb_module/byte_link.h>

#include <algorithm>
#include <cstring>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <netdb.h>
    #include <sys/select.h>
    #include <sys/socket.h>
    #include <termios.h>
    #include <unistd.h>
#endif

namespace daqjam
{

namespace
{

std::string lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(::tolower(c));
    });
    return value;
}

bool startsWith(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

#ifdef _WIN32

std::string lastErrorText()
{
    const DWORD code = ::GetLastError();
    char* buffer = nullptr;
    const DWORD size = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr,
                                        code,
                                        0,
                                        reinterpret_cast<char*>(&buffer),
                                        0,
                                        nullptr);
    std::string text = size && buffer ? std::string(buffer, size) : std::string("unknown error");
    if (buffer)
        ::LocalFree(buffer);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
        text.pop_back();
    return text + " (" + std::to_string(code) + ")";
}

/// Windows serial port. COM10 and above need the \\.\ prefix, which is the
/// classic reason a device works on COM9 and mysteriously fails on COM10.
class WindowsSerialLink final : public ByteLink
{
public:
    WindowsSerialLink(std::string port, unsigned baudRate)
        : port(std::move(port))
        , baudRate(baudRate)
    {
    }

    ~WindowsSerialLink() override
    {
        close();
    }

    bool open(std::string& error) override
    {
        close();

        std::string path = port;
        if (!startsWith(path, "\\\\.\\"))
            path = "\\\\.\\" + path;

        handle = ::CreateFileA(path.c_str(),
                               GENERIC_READ | GENERIC_WRITE,
                               0,        // serial ports are exclusive
                               nullptr,
                               OPEN_EXISTING,
                               0,        // synchronous; timeouts come from COMMTIMEOUTS
                               nullptr);
        if (handle == INVALID_HANDLE_VALUE)
        {
            const DWORD code = ::GetLastError();
            error = "cannot open " + path + ": " + lastErrorText();

            // A bare "Access is denied" sends people hunting for permissions
            // problems, when on a serial port it almost always means something
            // else already has it. Name the usual holders, including this
            // project's own sniffer, which deliberately holds the port and
            // offers a different endpoint instead.
            if (code == ERROR_ACCESS_DENIED)
            {
                error += "\n\nA serial port is exclusive, so this normally means "
                         "another process already holds it:"
                         "\n  - this openDAQ instance, or another one, with the "
                         "device already added"
                         "\n  - USB_sniffer/usb_sniffer.py, which holds the port on "
                         "purpose: connect to the endpoint it prints instead, e.g. "
                         "daqjam://tcp:127.0.0.1:9001"
                         "\n  - a serial monitor, the Arduino IDE, or a plotter"
                         "\nDiscovery lists the port whether or not it is free, so "
                         "the Add Device entry appears even while it is busy.";
            }
            else if (code == ERROR_FILE_NOT_FOUND)
            {
                error += "\n\nNo such port. Unplug and replug the board, then check "
                         "the port name in Device Manager; it can change between "
                         "USB sockets.";
            }

            handle = nullptr;
            return false;
        }

        DCB dcb{};
        dcb.DCBlength = sizeof dcb;
        if (!::GetCommState(handle, &dcb))
        {
            error = "GetCommState failed on " + path + ": " + lastErrorText();
            close();
            return false;
        }

        dcb.BaudRate = baudRate;
        dcb.ByteSize = 8;
        dcb.Parity = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        // No flow control of any kind. The Uno's CDC bridge does not implement
        // it, and leaving DTR/RTS handshaking on is a classic cause of a link
        // that opens but never delivers a byte.
        dcb.fOutxCtsFlow = FALSE;
        dcb.fOutxDsrFlow = FALSE;
        dcb.fDtrControl = DTR_CONTROL_ENABLE;  // Uno resets on DTR assert
        dcb.fRtsControl = RTS_CONTROL_ENABLE;
        dcb.fOutX = FALSE;
        dcb.fInX = FALSE;
        dcb.fBinary = TRUE;
        dcb.fAbortOnError = FALSE;

        if (!::SetCommState(handle, &dcb))
        {
            error = "SetCommState failed on " + path + " at " + std::to_string(baudRate) +
                    " baud: " + lastErrorText();
            close();
            return false;
        }

        // Return as soon as any bytes are available, but never block forever.
        COMMTIMEOUTS timeouts{};
        timeouts.ReadIntervalTimeout = MAXDWORD;
        timeouts.ReadTotalTimeoutMultiplier = 0;
        timeouts.ReadTotalTimeoutConstant = 0;  // set per read() call
        timeouts.WriteTotalTimeoutMultiplier = 0;
        timeouts.WriteTotalTimeoutConstant = 1000;
        ::SetCommTimeouts(handle, &timeouts);

        ::SetupComm(handle, 8192, 8192);
        ::PurgeComm(handle, PURGE_RXCLEAR | PURGE_TXCLEAR);
        return true;
    }

    void close() override
    {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(handle);
        handle = nullptr;
    }

    bool isOpen() const override
    {
        return handle != nullptr && handle != INVALID_HANDLE_VALUE;
    }

    std::ptrdiff_t read(std::uint8_t* buffer, std::size_t size, unsigned timeoutMs) override
    {
        if (!isOpen())
            return -1;

        // ReadIntervalTimeout = MAXDWORD with a total timeout means "return
        // whatever has arrived, waiting up to the total".
        COMMTIMEOUTS timeouts{};
        timeouts.ReadIntervalTimeout = MAXDWORD;
        timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
        timeouts.ReadTotalTimeoutConstant = timeoutMs;
        timeouts.WriteTotalTimeoutConstant = 1000;
        ::SetCommTimeouts(handle, &timeouts);

        DWORD read = 0;
        if (!::ReadFile(handle, buffer, static_cast<DWORD>(size), &read, nullptr))
            return -1;
        return static_cast<std::ptrdiff_t>(read);
    }

    bool write(const std::uint8_t* data, std::size_t size) override
    {
        if (!isOpen())
            return false;

        std::size_t written = 0;
        while (written < size)
        {
            DWORD chunk = 0;
            if (!::WriteFile(handle,
                             data + written,
                             static_cast<DWORD>(size - written),
                             &chunk,
                             nullptr))
                return false;
            if (chunk == 0)
                return false;
            written += chunk;
        }
        return true;
    }

    std::string describe() const override
    {
        return "serial " + port + " @ " + std::to_string(baudRate) + " baud";
    }

private:
    std::string port;
    unsigned baudRate;
    HANDLE handle{nullptr};
};

/// Winsock needs process-wide init; do it once, lazily.
struct WinsockGuard
{
    WinsockGuard()
    {
        WSADATA data{};
        ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockGuard()
    {
        if (ok)
            ::WSACleanup();
    }
    bool ok{false};
};

void ensureWinsock()
{
    static WinsockGuard guard;
    (void) guard;
}

/// Socket errors do not go through GetLastError on Windows. Using the wrong
/// one produced "The operation completed successfully" as the reason a connect
/// had failed, which is worse than no message at all.
std::string lastSocketErrorText()
{
    const int code = ::WSAGetLastError();
    char* buffer = nullptr;
    const DWORD size = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr,
                                        static_cast<DWORD>(code),
                                        0,
                                        reinterpret_cast<char*>(&buffer),
                                        0,
                                        nullptr);
    std::string text = size && buffer ? std::string(buffer, size) : std::string("socket error");
    if (buffer)
        ::LocalFree(buffer);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
        text.pop_back();
    return text + " (" + std::to_string(code) + ")";
}

using socket_t = SOCKET;
constexpr socket_t INVALID_SOCK = INVALID_SOCKET;

void closeSocket(socket_t s)
{
    ::closesocket(s);
}

#else  // POSIX

std::string lastErrorText()
{
    return std::string(std::strerror(errno)) + " (" + std::to_string(errno) + ")";
}

class PosixSerialLink final : public ByteLink
{
public:
    PosixSerialLink(std::string port, unsigned baudRate)
        : port(std::move(port))
        , baudRate(baudRate)
    {
    }

    ~PosixSerialLink() override { close(); }

    bool open(std::string& error) override
    {
        close();
        fd = ::open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd < 0)
        {
            const int saved = errno;
            error = "cannot open " + port + ": " + lastErrorText();
            if (saved == EACCES || saved == EBUSY)
            {
                error += "\n\nA serial port is exclusive: another process holds it "
                         "(another openDAQ instance, USB_sniffer/usb_sniffer.py, or a "
                         "serial monitor). If the sniffer is running, connect to the "
                         "endpoint it prints instead.";
            }
            return false;
        }

        termios tty{};
        if (::tcgetattr(fd, &tty) != 0)
        {
            error = "tcgetattr failed on " + port + ": " + lastErrorText();
            close();
            return false;
        }

        ::cfmakeraw(&tty);
        tty.c_cflag |= CLOCAL | CREAD;
        tty.c_cflag &= ~CRTSCTS;
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;

        speed_t speed = B115200;
        switch (baudRate)
        {
            case 9600: speed = B9600; break;
            case 19200: speed = B19200; break;
            case 38400: speed = B38400; break;
            case 57600: speed = B57600; break;
            case 115200: speed = B115200; break;
            case 230400: speed = B230400; break;
            default: speed = B115200; break;
        }
        ::cfsetispeed(&tty, speed);
        ::cfsetospeed(&tty, speed);

        if (::tcsetattr(fd, TCSANOW, &tty) != 0)
        {
            error = "tcsetattr failed on " + port + ": " + lastErrorText();
            close();
            return false;
        }
        ::tcflush(fd, TCIOFLUSH);
        return true;
    }

    void close() override
    {
        if (fd >= 0)
            ::close(fd);
        fd = -1;
    }

    bool isOpen() const override { return fd >= 0; }

    std::ptrdiff_t read(std::uint8_t* buffer, std::size_t size, unsigned timeoutMs) override
    {
        if (fd < 0)
            return -1;

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        timeval tv{};
        tv.tv_sec = static_cast<long>(timeoutMs / 1000);
        tv.tv_usec = static_cast<long>((timeoutMs % 1000) * 1000);

        const int ready = ::select(fd + 1, &readable, nullptr, nullptr, &tv);
        if (ready < 0)
            return -1;
        if (ready == 0)
            return 0;

        const auto got = ::read(fd, buffer, size);
        if (got < 0)
            return -1;
        return got;
    }

    bool write(const std::uint8_t* data, std::size_t size) override
    {
        if (fd < 0)
            return false;
        std::size_t written = 0;
        while (written < size)
        {
            const auto chunk = ::write(fd, data + written, size - written);
            if (chunk <= 0)
                return false;
            written += static_cast<std::size_t>(chunk);
        }
        return true;
    }

    std::string describe() const override
    {
        return "serial " + port + " @ " + std::to_string(baudRate) + " baud";
    }

private:
    std::string port;
    unsigned baudRate;
    int fd{-1};
};

void ensureWinsock() {}

std::string lastSocketErrorText()
{
    return lastErrorText();
}

using socket_t = int;
constexpr socket_t INVALID_SOCK = -1;

void closeSocket(socket_t s)
{
    ::close(s);
}

#endif

/// TCP client speaking the same framing. Exists so the module can be driven by
/// the Python device simulator with no Arduino and no virtual COM port.
class TcpLink final : public ByteLink
{
public:
    TcpLink(std::string host, std::uint16_t port)
        : host(std::move(host))
        , port(port)
    {
    }

    ~TcpLink() override
    {
        close();
    }

    bool open(std::string& error) override
    {
        close();
        ensureWinsock();

        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        addrinfo* results = nullptr;
        const std::string service = std::to_string(port);
        if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &results) != 0 || results == nullptr)
        {
            error = "cannot resolve " + host;
            return false;
        }

        sock = ::socket(results->ai_family, results->ai_socktype, results->ai_protocol);
        if (sock == INVALID_SOCK)
        {
            const std::string reason = lastSocketErrorText();
            ::freeaddrinfo(results);
            error = "socket() failed: " + reason;
            return false;
        }

        if (::connect(sock, results->ai_addr, static_cast<int>(results->ai_addrlen)) != 0)
        {
            // Read the reason FIRST. freeaddrinfo() and closesocket() succeed,
            // and a successful call resets the thread's last error, so doing
            // this after the cleanup reported "The operation completed
            // successfully (0)" as the cause of a connection refusal.
            const std::string reason = lastSocketErrorText();
            ::freeaddrinfo(results);
            closeSocket(sock);
            sock = INVALID_SOCK;
            error = "cannot connect to " + host + ":" + service + ": " + reason;
            return false;
        }
        ::freeaddrinfo(results);
        return true;
    }

    void close() override
    {
        if (sock != INVALID_SOCK)
            closeSocket(sock);
        sock = INVALID_SOCK;
    }

    bool isOpen() const override
    {
        return sock != INVALID_SOCK;
    }

    std::ptrdiff_t read(std::uint8_t* buffer, std::size_t size, unsigned timeoutMs) override
    {
        if (sock == INVALID_SOCK)
            return -1;

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(sock, &readable);

        timeval tv{};
        tv.tv_sec = static_cast<long>(timeoutMs / 1000);
        tv.tv_usec = static_cast<long>((timeoutMs % 1000) * 1000);

#ifdef _WIN32
        const int ready = ::select(0, &readable, nullptr, nullptr, &tv);
#else
        const int ready = ::select(sock + 1, &readable, nullptr, nullptr, &tv);
#endif
        if (ready < 0)
            return -1;
        if (ready == 0)
            return 0;

        const auto got = ::recv(sock, reinterpret_cast<char*>(buffer), static_cast<int>(size), 0);
        if (got <= 0)
            return -1;  // 0 means the peer closed
        return static_cast<std::ptrdiff_t>(got);
    }

    bool write(const std::uint8_t* data, std::size_t size) override
    {
        if (sock == INVALID_SOCK)
            return false;

        std::size_t written = 0;
        while (written < size)
        {
            const auto chunk = ::send(sock,
                                      reinterpret_cast<const char*>(data + written),
                                      static_cast<int>(size - written),
                                      0);
            if (chunk <= 0)
                return false;
            written += static_cast<std::size_t>(chunk);
        }
        return true;
    }

    std::string describe() const override
    {
        return "tcp " + host + ":" + std::to_string(port);
    }

private:
    std::string host;
    std::uint16_t port;
    socket_t sock{INVALID_SOCK};
};

}  // namespace

std::unique_ptr<ByteLink> makeByteLink(const std::string& connectionString,
                                       unsigned baudRate,
                                       std::string& error)
{
    if (connectionString.empty())
    {
        error = "connection string is empty";
        return nullptr;
    }

    const std::string lower = lowercase(connectionString);

    if (startsWith(lower, "tcp://"))
    {
        const std::string rest = connectionString.substr(6);
        const auto colon = rest.rfind(':');
        if (colon == std::string::npos || colon + 1 >= rest.size())
        {
            error = "tcp:// connection string needs host:port, got '" + connectionString + "'";
            return nullptr;
        }
        const std::string host = rest.substr(0, colon);
        unsigned long portValue = 0;
        try
        {
            portValue = std::stoul(rest.substr(colon + 1));
        }
        catch (...)
        {
            error = "tcp:// port is not a number in '" + connectionString + "'";
            return nullptr;
        }
        if (portValue == 0 || portValue > 65535)
        {
            error = "tcp:// port out of range in '" + connectionString + "'";
            return nullptr;
        }
        return std::make_unique<TcpLink>(host, static_cast<std::uint16_t>(portValue));
    }

#ifdef _WIN32
    if (startsWith(lower, "com") || startsWith(connectionString, "\\\\.\\"))
        return std::make_unique<WindowsSerialLink>(connectionString, baudRate);
    error = "unrecognised connection string '" + connectionString +
            "'; expected COMn, \\\\.\\COMn or tcp://host:port";
    return nullptr;
#else
    if (startsWith(connectionString, "/dev/"))
        return std::make_unique<PosixSerialLink>(connectionString, baudRate);
    error = "unrecognised connection string '" + connectionString +
            "'; expected /dev/tty* or tcp://host:port";
    return nullptr;
#endif
}

}  // namespace daqjam
