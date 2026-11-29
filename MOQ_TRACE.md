# MoQ draft-16 trace instrumentation

This fork adds LTTng-UST tracepoints for MoQ per-object relay processing to
Google QUICHE, in both the MoQ layer and the QUIC transport layer. It is a local
measurement fork: it is not intended for upstream submission and is not part of
any product build.

## Revision

The instrumented branch starts at `2b79d575776fe8c9028e83ce4dc41e5e1f81ba7b`
(2026-06-02), the last revision that implements the draft-16 control plane and
wire format:

- `kDefaultMoqtVersion` is `moqt-16`.
- Client and server SETUP are the dedicated control messages `0x20` and `0x21`.
- Object identifiers and the fields that precede them are QUIC-style varints.

The revision that most recently advertises `moqt-16` in ALPN, `d5bf62fc4`, cannot
be used. It already implements the draft-17 control plane (`kSetup` `0x2f00` on a
uni stream) and the draft-18 EBML-style `moq_varint` encoding. Adding `moqt-16` to
its ALPN list would negotiate draft-18 bytes under a draft-16 label and the peer
would decode nothing, so the negotiated version would misdescribe the wire rather
than select a compatibility mode. Real dual-version support would be a second
protocol implementation, not an instrumentation change.

## What the instrumentation emits

MoQ object lifecycles, one event stream per logical object:

| Call site | Emission |
| --- | --- |
| `MoqtDataParser::ParseNextItemFromStream`, `kObjectId` | object start, header parse phase |
| `IncomingDataStream::OnObjectMessage` | per fragment, a payload read phase followed by a create phase (first fragment) or a frame commit phase (each later fragment) |
| `MoqtRelayTrackPublisher::OnObjectFragment` | the listener fan-out, which ends the create or frame commit phase and is recorded as notify |
| `IncomingDataStream::OnObjectPayloadConsumed` | object end, and payload read for a fragment that never reached the cache |
| `MoqtRelayTrackPublisher::OnObjectFragment`, group eviction | `abandoned` object end for an object of the evicted group still arriving, whose stream may never end |
| `OutgoingSubgroupStream::SendObjects` | clone phase, one TX object per subscriber copy in the subscription's window, and the copy work that notify excludes |
| `OutgoingUniStream::WriteObjectToStream` | header encode phase, payload write phase |

Transport lifecycles, taken from the shared QUIC core rather than from MoQ aware
code:

| Call site | Emission |
| --- | --- |
| `QuicConnection::OnPacket`, `QuicConnection::QuicTraceFinishPacket` | RX packet start at the completion of the receive system call that returned its datagram, a `read_queue` phase until processing begins, and the end with its outcome; early framer returns close before processing another packet |
| `QuicConnection` public header, header unprotect, payload decrypt, `UpdatePacketContent` | RX packet phases `header_parse`, `header_unprotect`, `payload_decrypt`, and one `frame_process` per frame other than padding, from the frame callback after the framer decodes it until the framer starts decoding the next frame or the packet ends |
| `QuicStreamSequencer::OnFrameData`, `QuicConnection::OnStreamFrame` | STREAM frame byte range, stamped when the receive buffer accepted its bytes and before the stream is told; `dropped` for a frame the session or stream discarded, and `malformed` for one whose processing closed the connection |
| `QuicPacketCreator::CreateAndSerializeStreamFrame`, `SerializePacket`, and the connectivity probe, path challenge, path response, and large packet number connection close serializers | TX packet start, phases `frame_encode` and `packet_encrypt`, then a `send_queue` phase |
| `QuicConnection::WritePacket`, `FlushCoalescedPacket`, `WriteQueuedPackets`, `WritePacketUsingWriter` | TX packet end at the completion of the send system call that accepted its datagram, or `dropped` when that send failed |
| `QuicConnection::SendPacketToWriter` | `quic_connection_path` before the first send and whenever the addresses a connection sends between change |
| `QuicConnection::CanWrite` | `quic_send_blocked` for the first of amplification, pacing, and the congestion window that keeps data from being sent |
| `QuicStream::WriteBufferedData`, `QuicStream::CanWriteNewData` | per stream `quic_send_blocked` while stream or connection flow control holds the stream's buffered data, and while the send buffer refuses new data |
| `QuicUdpSocketApi::ReadPacket`, `ReadMultiplePackets`, `WritePacket`, `QuicLinuxSocketUtils::WritePacket` and `WriteMultiplePackets` | UDP socket start and end around each system call, including batch flushes, with buffer, datagram, and byte counts; `ECONNRESET` records `connection_reset` |

## Boundaries

- **Read path.** An RX packet starts at the completion of the receive system
  call that returned its datagram. That instant travels on `QuicReceivedPacket`,
  which `Clone()` preserves for the dispatcher's buffered packet store, and then
  on `ReceivedPacketInfo`, which the connection keeps for coalesced packets and
  restores for undecryptable packets it replays, so every packet starts at its
  own read. A packet that came from no traced read, such as one a test builds,
  gets no trace. Neither does a packet the dispatcher builds without a
  connection, such as its Initial ACK for buffered packets or a stateless
  connection close; its send still appears as a socket event. RX packet sizes
  describe individual encoded packets after the framer splits coalesced
  datagrams.
- **Sends.** A TX packet waits in the toolkit's `quic_trace::PendingSend`, which
  travels with its bytes through the coalescer and the write-blocked queue, and
  ends at the `WriteResult` of the send that carried it. A send that would block
  keeps its packets waiting for the retry, and a failed send ends them
  `dropped`. A batch writer reports no traced send for the packets it only
  buffered, so those record abandonment; the relay uses
  `QuicDefaultPacketWriter`, which sends each packet at once.
- **Sockets.** TX socket events describe actual sends, so enqueueing a batch or
  flushing an empty batch emits nothing. GSO reports one buffer and the number of
  datagrams its segments represent, and a partial `sendmmsg` reports only the
  accepted buffers and bytes. Each interrupted send attempt gets its own socket
  event before the `EINTR` retry; the write result carries the last attempt's
  completion time. RX socket events carry no connection ID because
  one socket serves several connections. A TX socket event names the connection
  whose packet a writer sends at once, as mvfst's and Quinn's do; a batch writer
  can flush several connections' packets in one call, so its sends name none.
  Socket events, and the stamp of a STREAM frame's acceptance, read no clock
  while nothing is traced.
- **STREAM frames.** TX STREAM frames are recorded once their packet's frames are
  encoded, before encryption, as in mvfst and Quinn, and a frame without bytes
  covers no range.
- **Packet outcomes.** These match mvfst's and Quinn's. A packet whose frame
  closes the connection over an error ends `malformed`, one that carries the
  peer's CONNECTION_CLOSE, a stateless reset, or a version negotiation ends
  `success`, and one the framer ignores or that arrives before its keys ends
  `dropped`. A frame whose processing ends with an error leaves its
  `frame_process` phase abandoned.
- **Send-blocked intervals.** The transmit reasons are evaluated at each
  `CanWrite` for data, so an interval ends at the first check after the limit
  lifts, and only the first limit that holds is recorded. A blocked write records
  its interval on its stream, with the stream ID, as in mvfst and Quinn.
- **Sampling.** None is applied. Analysis selects the packets that carry the
  objects it measures.

## Synchronous delivery

QUICHE runs the application inside packet processing. A STREAM frame reaches the
MoQT parser, the relay cache, and every subscriber's outbound stream before
`QuicConnection::OnStreamFrame` returns. The instrumentation keeps that work out
of the phases that describe other layers:

- RX object phases are sequential per fragment. Payload read ends where the
  fragment enters the relay cache, and create or frame commit ends where the
  cache starts notifying listeners. The listener loop is the notify phase,
  minus each copy's work from the start of its lifecycle until
  `SendObjects` returns, which belongs to that copy. `moq_trace::FanOut` and
  `moq_trace::CopyWork` from the toolkit's C++ facade record it.
- Each application callback made while an inbound packet is being processed
  runs inside `QuicConnection::QuicTraceApplicationScope` and is recorded as the
  RX `application` packet phase. The scopes sit in the `WebTransportStreamAdapter`
  read and write callbacks and in `WebTransportHttp3::AssociateStream`, where
  MoQT accepts and reads a new stream. Nested callbacks extend one phase.
- A frame's `frame_process` phase ends when the first application scope opens,
  so it covers QUIC and HTTP/3 frame handling only. Transport work that follows
  the callback within the same frame is not measured, and the next frame starts
  its own phase.
- The RX packet lifecycle still ends in `OnPacketComplete`, so `rx_packet_span`
  includes the synchronous application work. `rx_packet_transport_span`
  subtracts the `application` phases and is the figure to compare with Quinn,
  which never records the phase because it ends a packet before the application
  reads it.

## Identity and fragmentation contract

- Every `QuicConnection` allocates a process-wide monotonic connection ID and
  exposes it to its `MoqtSession`. Wire connection IDs rotate and are
  variable-length, so they cannot serve as the join key.
- The relay allocates one logical object identity when an object first enters the
  cache, keyed by full track name, group, subgroup, and object. Every later
  fragment and every downstream copy carries that identity. Wire aliases differ
  between the upstream and the downstream session and cannot be the join key.
- One RX lifecycle describes one logical object. One TX lifecycle describes one
  subscriber copy. A fragment or a partial write is a repeated phase interval
  inside the lifecycle, not a separate lifecycle, so copy counts stay exact.
- MOQT datagram objects are out of scope. The transport contract correlates
  objects through STREAM byte ranges and there is no QUIC DATAGRAM frame event, so
  only streamed subgroup objects are measured.

## Build

The hooks compile behind `QUICHE_MOQ_TRACE` and need the C++ facade headers and
the two provider archives from `moq-trace`. Bazel cannot depend on a path outside
the execution root, so they arrive through `--cxxopt`, `--linkopt`, and
`CPLUS_INCLUDE_PATH`:

```sh
moq_trace/build.sh                         # traced build of //quiche:moqt_relay
TRACE=0 moq_trace/build.sh                 # same sources, hooks compiled out
TRACE=0 moq_trace/test.sh                  # the MoQ test targets, hooks off
```

Run the scripts from an environment that supplies Clang, Bazelisk or Bazel, ICU,
and the `moq_trace` pkg-config package. The scripts never enter or select a
development shell or depend on the location of a `moq-trace` checkout.

Options are collected wherever they appear and the first argument that names a
directory is the worktree, so `moq_trace/test.sh . --jobs=8` tests this checkout
and `moq_trace/test.sh --jobs=8` tests the checkout that holds the script. An
option is never mistaken for a target, and `moq_trace/build.sh` and
`moq_trace/test.sh` fall back to their own checkout and to their default targets.
Set `MOQ_TRACE_OUTBASE` to a second Bazel output base when the traced and
untraced configurations should both stay compiled: each run otherwise
invalidates the other one's objects, and the alternate base leaves the workspace
`bazel-*` symlinks pointing at the traced binary.

Captures run from the moq-workspace that pins this fork, with
`just bench --relay google-quiche` at its root. Its `profiles/google-quiche.toml`
supplies Google QUICHE's relay arguments and readiness behavior, and the
`moq-trace` runner owns process cleanup, certificate generation, capture, and
analysis.

Traced builds require Linux and LTTng-UST. A build without the macro compiles the
modified sources with no trace code and no new link dependencies. Traced builds
consume the installed `moq_trace` pkg-config package, which supplies the facade
headers, provider archives, LTTng dependency, and provider-retention linker
flag. The compiler and Bazel executable are found on `PATH`; ICU is found with
`pkg-config`. Nonstandard locations can use
`MOQ_TRACE_CLANG`, `MOQ_TRACE_CLANGXX`, `MOQ_TRACE_BAZELISK`,
`MOQ_TRACE_ICU_INCLUDE`, and `MOQ_TRACE_ICU_LIBDIR`.

Traced builds link Bazel dependencies statically so each native provider archive
is linked once into the executable. Linking the archive into several shared
dependencies registers duplicate tracepoints and emits duplicate events.

Build output, Bazel convenience symlinks, and `moq_trace/artifacts` are ignored by
git. The artifacts directory holds the traced relay binary under `bin/`, the test
logs under `logs/`, and one directory per capture with its CTF trace, decoded
events, DuckDB file, and peer logs.

## Bring-up fixes beyond instrumentation

Two fixes belong to this fork and are not tracepoints:

1. `MoqtControlMessageParser::ReadTrackNamespace` accepts an empty namespace when
   parsing a SUBSCRIBE_NAMESPACE prefix. Draft-16 section 9.25 allows an empty
   prefix and the benchmark peer sends one. Unit tested by
   `EmptySubscribeNamespacePrefix`.
2. `MoqtRelayTrackPublisher::OnObjectFragment` tolerates a status change on an
   object that arrived in fragments. Draft-16 signals the end of a group with the
   stream FIN, so the fragment that completes an object carries `kEndOfGroup`
   while the earlier fragments of the same object carried the `kNormal`
   placeholder. The relay must not read that as a malformed track, and it must not
   advance track state before the payload is complete. Unit tested by
   `FragmentedObjectStatusIsKnownAtTheEnd`. A cached object's status can now
   change after it is inserted, so `CachedObject::metadata()` returns a copy
   taken under the object's mutex rather than a reference.

Both apply with or without `QUICHE_MOQ_TRACE`, so the untraced relay differs
from upstream in the same way. Without them, upstream rejects the empty-prefix
SUBSCRIBE_NAMESPACE the benchmark peer sends when its session starts, and marks
the track malformed at the end of the first group whose last object arrives in
more than one fragment.

## Verification

```sh
moq_trace/build.sh
moq_trace/test.sh
TRACE=0 moq_trace/test.sh
moq_trace/test.sh //quiche:quic_connection_test //quiche:quic_framer_test //quiche:quic_udp_socket_test //quiche:quiche_linux_tests
moq_trace/test_trace.sh
```

and, from the moq-workspace root, `just bench --relay google-quiche`.

The capture command is the acceptance check: the benchmark must complete without
mismatches, both providers must decode, and the analyzer must confirm that every
inbound object has exactly one outbound copy per subscriber. Exact event and
coverage counts vary with run timing, so the command validates the correlation
contract instead of comparing stale archived counts.

`test_trace.sh` runs duplicate and coalesced packet fixtures, the stream tests,
and GSO and sendmmsg fixtures under LTTng, and checks the events with the
toolkit's `moq-trace verify`, as the mvfst and Quinn forks check theirs. Besides
balanced lifecycles and phases, queue phases on their socket boundaries, and no
abandoned packet, it requires a dropped duplicate, a per-stream send-blocked
interval for stream flow control, connection flow control, and the send buffer,
and exact buffer, datagram, and byte counts for a GSO tail, an external batch
flush, and a partial write followed by would-block and retry. It needs LTTng and
the `moq-trace` command, which the moq-trace development shell provides, and
leaves the trace and fixture logs under `moq_trace/artifacts/test-trace.*`. From
the moq-workspace, `just test-trace` runs it with the other stacks' checks.

`//quiche:quiche_linux_tests` contains only the GSO and sendmmsg fixtures used by
the capture check.

The ordinary configuration keeps the standard suite green: with the macro off,
the `//quiche:moqt_*_test` targets pass, and the built relay exports neither
`lttng_ust_tracepoint_ptr_*` symbols nor a `lttng_ust_tracepoints_ptrs` section.
