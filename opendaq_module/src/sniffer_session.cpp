#include <daqjam_usb_module/sniffer_session.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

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
    #include <unistd.h>
#endif

namespace daqjam
{

namespace
{

std::string trim(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

/// Session files are named after the port, with anything path-unsafe removed.
/// A POSIX port is "/dev/ttyACM0", which cannot appear in a filename.
std::string sanitise(const std::string& port)
{
    std::string out;
    for (const char c : port)
        out += (std::isalnum(static_cast<unsigned char>(c)) != 0) ? c : '_';
    return out;
}

std::string environmentValue(const char* name)
{
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&buffer, &size, name) != 0 || buffer == nullptr)
        return {};
    std::string value(buffer);
    std::free(buffer);
    return value;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

}  // namespace

std::string snifferSessionDir()
{
#ifdef _WIN32
    std::string base = environmentValue("LOCALAPPDATA");
    if (base.empty())
        base = environmentValue("TEMP");
    if (base.empty())
        base = ".";
    return base + "\\DAQJam\\sniffer";
#else
    std::string base = environmentValue("XDG_RUNTIME_DIR");
    if (!base.empty())
        return base + "/daqjam/sniffer";
    return "/tmp/daqjam-sniffer";
#endif
}

bool parseSnifferSession(const std::string& contents, SnifferSession& out)
{
    // Deliberately key=value rather than JSON: the file is written and read
    // only by this project, and a hand-rolled JSON parser would be more code
    // and more ways to be wrong than the format warrants.
    std::istringstream stream(contents);
    std::string line;
    SnifferSession parsed;

    while (std::getline(stream, line))
    {
        const auto equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        const std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));

        if (key == "port")
            parsed.port = value;
        else if (key == "endpoint")
            parsed.endpoint = value;
        else if (key == "pid")
            parsed.pid = value;
    }

    if (parsed.port.empty() || parsed.endpoint.empty())
        return false;

    out = parsed;
    return true;
}

bool endpointAnswers(const std::string& endpoint, unsigned timeoutMs)
{
    const std::string prefix = "tcp://";
    if (endpoint.rfind(prefix, 0) != 0)
        return false;

    const std::string rest = endpoint.substr(prefix.size());
    const auto colon = rest.rfind(':');
    if (colon == std::string::npos || colon + 1 >= rest.size())
        return false;

    const std::string host = rest.substr(0, colon);
    const std::string service = rest.substr(colon + 1);

#ifdef _WIN32
    // Winsock may not have been initialised in this process yet; byte_link
    // does it lazily for its own sockets, and discovery can run first.
    WSADATA wsa{};
    const bool started = ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#endif

    bool answered = false;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &results) == 0 && results != nullptr)
    {
#ifdef _WIN32
        const SOCKET sock = ::socket(results->ai_family, results->ai_socktype, results->ai_protocol);
        const bool valid = sock != INVALID_SOCKET;
#else
        const int sock = ::socket(results->ai_family, results->ai_socktype, results->ai_protocol);
        const bool valid = sock >= 0;
#endif
        if (valid)
        {
            // Non-blocking connect plus select, so a dead endpoint costs the
            // timeout rather than the OS default of many seconds. Discovery
            // runs whenever a GUI opens its Add Device dialog.
#ifdef _WIN32
            u_long nonBlocking = 1;
            ::ioctlsocket(sock, FIONBIO, &nonBlocking);
#else
            const int flags = ::fcntl(sock, F_GETFL, 0);
            ::fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
            ::connect(sock, results->ai_addr, static_cast<int>(results->ai_addrlen));

            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(sock, &writable);

            timeval tv{};
            tv.tv_sec = static_cast<long>(timeoutMs / 1000);
            tv.tv_usec = static_cast<long>((timeoutMs % 1000) * 1000);

#ifdef _WIN32
            answered = ::select(0, nullptr, &writable, nullptr, &tv) > 0;
            ::closesocket(sock);
#else
            answered = ::select(sock + 1, nullptr, &writable, nullptr, &tv) > 0;
            if (answered)
            {
                // select() reports writable for a refused connection too; the
                // pending error is what distinguishes them.
                int soError = 0;
                socklen_t length = sizeof(soError);
                if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &soError, &length) == 0)
                    answered = soError == 0;
            }
            ::close(sock);
#endif
        }
        ::freeaddrinfo(results);
    }

#ifdef _WIN32
    if (started)
        ::WSACleanup();
#endif

    return answered;
}

bool findLiveSnifferSession(const std::string& port, SnifferSession& out)
{
    const std::string path = snifferSessionDir() + "/" + sanitise(port) + ".session";

    std::ifstream file(path);
    if (!file)
        return false;

    std::stringstream buffer;
    buffer << file.rdbuf();

    SnifferSession session;
    if (!parseSnifferSession(buffer.str(), session))
        return false;

    // A sniffer killed outright leaves the file behind. Believing it would
    // point every later connection at a dead endpoint, so liveness is proven
    // rather than assumed.
    if (!endpointAnswers(session.endpoint, 250))
        return false;

    out = session;
    return true;
}

}  // namespace daqjam
