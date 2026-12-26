// Technic Direct relay connector: registers this machine with the relay so
// it shows up as "online" and viewers can connect by ID. Bridges relay data
// tunnels to the local host server (127.0.0.1:<direct port>).
//
// Wire protocol (mirrors technic-direct/connector.mjs):
//   control socket  -> "REG <id> <token>\n" on connect; answers "PONG\n" to
//                      the relay's "PING", and spawns a tunnel for "OPEN <id>"
//   tunnel socket   -> "DATA <connId> <id>\n", first bytes received belong to
//                      the viewer's HTTP stream, then both directions pipe
#pragma once

#include <cstdint>
#include <functional>

namespace tv::directrelay {

// Starts the background connector thread. `localPort` is polled for each
// tunnel so the connector always targets the direct server actually bound by
// the host (falls back to the configured default when nothing is bound).
// Safe to call once per process; a no-op when the config has no id/relay.
void start(std::function<uint16_t()> localPort);

// Stops the connector and its tunnels (used at host shutdown).
void stop();

} // namespace tv::directrelay
