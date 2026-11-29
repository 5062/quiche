#ifndef QUICHE_QUIC_CORE_QUIC_TRACE_UTILS_H_
#define QUICHE_QUIC_CORE_QUIC_TRACE_UTILS_H_

#if defined(QUICHE_MOQ_TRACE)

#include <optional>
#include <quic_trace/trace.hpp>

#include "quiche/quic/core/quic_packets.h"
#include "quiche/quic/core/quic_types.h"
#include "quiche/quic/platform/api/quic_socket_address.h"

namespace quic {

// The connection whose packet is being written on this thread, if any.
//
// QuicConnection::SendPacketToWriter sets it around a write to a writer that
// sends at once, so the socket wrapper's TX udp_socket event names the
// connection, as mvfst's and Quinn's do. A batch writer can flush several
// connections' packets in one call, and a send made outside a connection, such
// as the dispatcher's stateless reply, names none.
inline thread_local std::optional<uint64_t> quic_trace_send_connection_id;

// Describe one end of a connection path for `quic_connection_path`. An
// uninitialized address, such as a wildcard the stack never resolved, is
// recorded as the unspecified IPv6 address with its port.
inline quic_trace::PathEndpoint QuicTracePathEndpoint(const QuicIpAddress& host,
                                                      uint16_t port) {
  if (!host.IsInitialized()) {
    return quic_trace::PathEndpoint::ipv6({}, port);
  }
  const sockaddr_storage address =
      QuicSocketAddress(host, port).generic_address();
  return quic_trace::PathEndpoint::from_sockaddr(
      reinterpret_cast<const sockaddr*>(&address));
}

// Map the encryption level to the shared provider's packet-space enum.
inline quic_trace_packet_space QuicTracePacketSpace(EncryptionLevel level) {
  switch (level) {
    case ENCRYPTION_INITIAL:
      return QUIC_TRACE_PACKET_SPACE_INITIAL;
    case ENCRYPTION_HANDSHAKE:
      return QUIC_TRACE_PACKET_SPACE_HANDSHAKE;
    case ENCRYPTION_ZERO_RTT:
      return QUIC_TRACE_PACKET_SPACE_ZERO_RTT;
    case ENCRYPTION_FORWARD_SECURE:
      return QUIC_TRACE_PACKET_SPACE_DATA;
    case NUM_ENCRYPTION_LEVELS:
      break;
  }
  return QUIC_TRACE_PACKET_SPACE_DATA;
}

// Non-data long headers carry no packet number space.
inline std::optional<quic_trace_packet_space> QuicTracePacketSpace(
    const QuicPacketHeader& header) {
  if (header.form == IETF_QUIC_SHORT_HEADER_PACKET) {
    return QUIC_TRACE_PACKET_SPACE_DATA;
  }
  switch (header.long_packet_type) {
    case INITIAL:
      return QUIC_TRACE_PACKET_SPACE_INITIAL;
    case HANDSHAKE:
      return QUIC_TRACE_PACKET_SPACE_HANDSHAKE;
    case ZERO_RTT_PROTECTED:
      return QUIC_TRACE_PACKET_SPACE_ZERO_RTT;
    default:
      return std::nullopt;
  }
}

// Stamp a write's result with the instant its last send system call returned.
inline WriteResult QuicTraceSent(WriteResult result,
                                 std::optional<uint64_t> sent_ns) {
  result.quic_trace_sent_ns = sent_ns;
  return result;
}

}  // namespace quic

// A write's result, stamped with `sent_ns` in the traced build. The untraced
// build declares no `sent_ns`, so the macro drops it.
#define QUIC_TRACE_SENT(result, sent_ns) ::quic::QuicTraceSent(result, sent_ns)

#else

#define QUIC_TRACE_SENT(result, sent_ns) (result)

#endif  // defined(QUICHE_MOQ_TRACE)

#endif  // QUICHE_QUIC_CORE_QUIC_TRACE_UTILS_H_
