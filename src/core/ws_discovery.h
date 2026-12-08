// Native WS-Discovery (UDP multicast 239.255.255.250:3702) for discovering
// SMB/Windows/NAS hosts on the local network without Avahi or GVfs.
#pragma once

#include "core/event_queue.h"
#include "core/server_scan.h"

#include <string>
#include <vector>

namespace flo {

// Builds a SOAP/WS-Discovery Probe packet with the given urn:uuid message id.
std::string build_ws_discovery_probe(const std::string &message_id);

// Parses a WS-Discovery ProbeMatches XML response received from `sender_ip`.
// Pure parser for unit tests and live multicast discovery.
std::vector<FoundServer> parse_ws_discovery_response(const std::string &xml, const std::string &sender_ip);

// Sends WS-Discovery probes on 239.255.255.250:3702 and gathers SMB hosts for
// up to `timeout_ms` milliseconds (stopping early when `cancel` fires).
std::vector<FoundServer> discover_ws_servers(int timeout_ms = 1200, const CancelToken *cancel = nullptr);

} // namespace flo
