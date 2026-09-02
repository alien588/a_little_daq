/*
 * Discovering a running USB sniffer.
 *
 * The sniffer holds the real serial port on purpose and offers the host a
 * proxy endpoint instead. That left the openDAQ Add Device dialog advertising
 * a port that could not be opened: discovery lists ports by USB id and cannot
 * test availability without opening them, and opening a free port asserts DTR
 * and so resets the board -- unacceptable on every refresh of a dialog.
 *
 * So the sniffer announces itself. While it runs it writes a small session
 * file naming the port it holds and the endpoint it offers; discovery reads
 * that and advertises the device with the proxy's connection string, so the
 * discovered entry works normally and the traffic is captured on the way past.
 *
 * A file alone would be a liability -- a sniffer killed with SIGKILL leaves a
 * stale one behind, and following it would send every future connection to a
 * dead endpoint. So a session is only believed if something actually answers
 * on the endpoint. That check is a TCP connect with a short timeout: cheap,
 * conclusive, and with no side effect on the board.
 */

#pragma once

#include <string>

namespace daqjam
{

struct SnifferSession
{
    std::string port;      ///< the serial port the sniffer is holding, e.g. "COM6"
    std::string endpoint;  ///< transport the host should use, e.g. "tcp://127.0.0.1:9001"
    std::string pid;       ///< informational only; liveness comes from the probe
};

/// Directory the sniffer writes session files into. Per-user, and independent
/// of the repository, because a loaded module has no idea where the repo is.
std::string snifferSessionDir();

/**
 * Find a *live* sniffer holding the given port.
 *
 * Returns false when there is no session file, when it is malformed, or when
 * nothing answers on the endpoint it names -- a stale file is indistinguishable
 * from no sniffer at all, which is the safe reading.
 */
bool findLiveSnifferSession(const std::string& port, SnifferSession& out);

/// Parse a session file's contents. Pure, so it is unit-testable.
bool parseSnifferSession(const std::string& contents, SnifferSession& out);

/// True if something accepts a connection on "tcp://host:port" within the
/// timeout. Used to tell a live session from a stale file.
bool endpointAnswers(const std::string& endpoint, unsigned timeoutMs);

}  // namespace daqjam
