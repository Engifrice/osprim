/*****************************************************************/ /**
 * @file   test_async_io_socket.cpp
 * @brief  Socket operations on the completion queue: datagrams (pieces,
 * extras, truncation), WRONG_FAMILY without a system call, TCP connect
 * (unbound client: Windows binds it), accept, stream send and receive
 * (ring buffer pieces, end of stream), readable waits, refused connects,
 * connected UDP, cancellation, and the tracking checks. Loopback IPv4 only.
 *
 * Where the platform has no backend (Android, Apple) or Linux refuses
 * io_uring, the tests return early (test_async_io.cpp checks why).
 *********************************************************************/
#include "internal.hpp"
#include "support.hpp"

#include <osprim/async_io.hpp>
#include <osprim/socket.hpp>

#include <doctest/doctest.h>

#include <string.h>

#include <vector>

using namespace osprim;
using namespace osprim_test;

namespace
{
  constexpr int64_t MS = 1'000'000;

  constexpr socket_kind DATAGRAM = socket_kind::SOCKET_KIND_DATAGRAM;
  constexpr socket_kind STREAM   = socket_kind::SOCKET_KIND_STREAM;

  /// @brief Whether the OSPRIM_ASSERT of this build aborts.
  [[maybe_unused]] constexpr bool asserts_abort() noexcept
  {
#if defined(OSPRIM_TEST_USER_CONFIG)
    return false;
#elif defined(NDEBUG)
    return false;
#else
    return true;
#endif
  }

  /// @brief Creates a queue. @return false if the tests should skip
  /// (test_async_io.cpp checks the reason)
  bool create_queue(async_io_queue& q)
  {
    async_io_queue_desc desc;
    desc.capacity = 32;
    const auto s  = async_io_queue_create(desc, q);
    if constexpr (!ASYNC_IO_AVAILABLE)
      return false;
    if (s.ok())
      return true;
#if OSPRIM_OS_LINUX
    note(
        "io_uring unavailable here: result %d, native code %d",
        static_cast<int>(s.result), s.native_code);
    return false;
#else
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    return true;
#endif
  }

  /// @brief 127.0.0.1:port, IPv4-mapped.
  ip_endpoint loopback(uint16_t port = 0)
  {
    ip_endpoint e{};
    e.address[10] = 0xff;
    e.address[11] = 0xff;
    e.address[12] = 127;
    e.address[15] = 1;
    e.port        = port;
    return e;
  }

  /// @brief An IPv4 socket bound to 127.0.0.1 (port 0), and its endpoint.
  struct bound
  {
    socket_handle h{};
    ip_endpoint ep{};
  };

  bound bind_loopback(socket_kind kind)
  {
    bound b;
    const socket_desc desc{kind, socket_family::SOCKET_FAMILY_IPV4_ONLY, false};
    REQUIRE(socket_open(desc, b.h).ok());
    REQUIRE(socket_bind(b.h, loopback()).ok());
    REQUIRE(socket_local_endpoint(b.h, b.ep).ok());
    return b;
  }

  socket_handle open_unbound(socket_kind kind)
  {
    socket_handle h{};
    const socket_desc desc{kind, socket_family::SOCKET_FAMILY_IPV4_ONLY, false};
    REQUIRE(socket_open(desc, h).ok());
    return h;
  }

  void attach(async_io_queue& q, socket_handle h)
  {
    const auto s = async_io_queue_attach_socket(q, h);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
  }

  void submit(async_io_queue& q, std::vector<async_io_op_header*> ops)
  {
    size_t submitted = 0;
    const auto s     = async_io_queue_submit(q, ops.data(), ops.size(), submitted);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    REQUIRE(submitted == ops.size());
  }

  /// @brief Collects exactly `n` completions (10 s at most).
  std::vector<async_io_completion> collect(async_io_queue& q, size_t n)
  {
    std::vector<async_io_completion> done;
    std::vector<async_io_completion> out(n);
    const awake_instant deadline = deadline_after(10'000 * MS);
    while (done.size() < n)
    {
      const size_t missing = n - done.size();
      size_t count         = 0;
      const auto s =
          async_io_queue_wait(q, out.data(), missing, missing, deadline, count);
      INFO("native code: " << s.native_code);
      REQUIRE(s.result != async_io_wait_result::ASYNC_IO_WAIT_SYSTEM_ERROR);
      for (size_t i = 0; i < count; ++i)
        done.push_back(out[i]);
      if (s.result == async_io_wait_result::ASYNC_IO_WAIT_TIMED_OUT)
        break;
    }
    REQUIRE(done.size() == n);
    return done;
  }

  /// @brief The completion of `op` among `done`.
  const async_io_completion& completion_of(
      const std::vector<async_io_completion>& done, const async_io_op_header& op)
  {
    for (const async_io_completion& c : done)
      if (c.op == &op)
        return c;
    FAIL("no completion for this operation");
    return done[0];
  }

  /// @brief A connected TCP pair on loopback, both ends attached to `q`.
  struct tcp_pair
  {
    socket_handle listener{};
    socket_handle client{};
    socket_handle server{};
  };

  tcp_pair connect_pair(async_io_queue& q)
  {
    tcp_pair p;
    const bound l = bind_loopback(STREAM);
    REQUIRE(socket_listen(l.h, 4).ok());
    p.listener = l.h;
    p.client   = open_unbound(STREAM);
    attach(q, p.listener);
    attach(q, p.client);
    async_io_accept_op a{};
    a.header.kind = async_io_op_kind::ASYNC_IO_OP_ACCEPT;
    a.listener    = p.listener;
    async_io_connect_op c{};
    c.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
    c.socket      = p.client;
    c.peer        = l.ep;
    submit(q, {&a.header, &c.header});
    const std::vector<async_io_completion> done = collect(q, 2);
    const async_io_completion& accepted         = completion_of(done, a.header);
    REQUIRE(accepted.result.ok());
    REQUIRE(completion_of(done, c.header).result.ok());
    p.server = socket_handle{accepted.accepted, l.h.kind, l.h.family};
    attach(q, p.server);
    return p;
  }

  void close_pair(tcp_pair& p)
  {
    socket_close(p.server, false);
    socket_close(p.client, false);
    socket_close(p.listener, false);
  }

  /// @brief A port nothing listens on: bound once, then closed.
  uint16_t closed_port(socket_kind kind)
  {
    bound b = bind_loopback(kind);
    socket_close(b.h, false);
    return b.ep.port;
  }
} // namespace

TEST_CASE("async_io sockets: datagrams")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound rx = bind_loopback(DATAGRAM);
  const bound tx = bind_loopback(DATAGRAM);
  attach(q, rx.h);
  attach(q, tx.h);
  datagram_extra granted = datagram_extra::DATAGRAM_EXTRA_NONE;
  (void)socket_set_receive_extras(
      rx.h, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS, granted);

  // A receive waiting before the send; the datagram in two pieces
  char in[64] = {};
  async_io_datagram_receive_op r{};
  r.header.kind       = async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM;
  r.socket            = rx.h;
  r.datagram.buffer   = in;
  r.datagram.capacity = sizeof(in);
  const char a[]      = "hello ";
  const char b[]      = "queue";
  async_io_datagram_send_op d{};
  d.header.kind = async_io_op_kind::ASYNC_IO_OP_SEND_DATAGRAM;
  d.socket      = tx.h;
  d.datagram.to = rx.ep;
  {
    // The piece array is only read during submission
    const socket_buffer pieces[2] = {{a, 6}, {b, 5}};
    d.datagram.buffers            = pieces;
    d.datagram.buffer_count       = 2;
    submit(q, {&r.header, &d.header});
    d.datagram.buffers = nullptr;
  }
  std::vector<async_io_completion> done = collect(q, 2);
  const async_io_completion& sent       = completion_of(done, d.header);
  const async_io_completion& got        = completion_of(done, r.header);
  CHECK(sent.result.ok());
  CHECK(sent.transferred == 11);
  INFO("receive native code: " << got.result.native_code);
  REQUIRE(got.result.ok());
  CHECK(got.transferred == 11);
  CHECK(r.datagram.size == 11);
  CHECK(::memcmp(in, "hello queue", 11) == 0);
  CHECK_FALSE(r.datagram.truncated);
  CHECK(r.datagram.from.port == tx.ep.port);
  CHECK(::memcmp(r.datagram.from.address, tx.ep.address, 16) == 0);
  if ((granted & datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS)
      != datagram_extra::DATAGRAM_EXTRA_NONE)
  {
    CHECK(
        (r.datagram.present & datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS)
        != datagram_extra::DATAGRAM_EXTRA_NONE);
    CHECK(::memcmp(r.datagram.local.address, rx.ep.address, 16) == 0);
  }

  // Larger than the buffer: filled, the rest lost
  r.datagram.capacity = 4;
  d.datagram.to       = rx.ep;
  const socket_buffer whole{"truncated", 9};
  d.datagram.buffers      = &whole;
  d.datagram.buffer_count = 1;
  submit(q, {&r.header, &d.header});
  done                           = collect(q, 2);
  const async_io_completion& cut = completion_of(done, r.header);
  REQUIRE(cut.result.ok());
  CHECK(r.datagram.truncated);
  CHECK(r.datagram.size == 4);
  CHECK(cut.transferred == 4);
  CHECK(::memcmp(in, "trun", 4) == 0);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: wrong family completes without a system call")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound u         = bind_loopback(DATAGRAM);
  const socket_handle t = open_unbound(STREAM);
  attach(q, u.h);
  attach(q, t);
  ip_endpoint v6{};
  v6.address[15]  = 1; // ::1, not IPv4
  v6.port         = 9;
  const char byte = 'x';
  const socket_buffer piece{&byte, 1};
  async_io_datagram_send_op d{};
  d.header.kind           = async_io_op_kind::ASYNC_IO_OP_SEND_DATAGRAM;
  d.socket                = u.h;
  d.datagram.to           = v6;
  d.datagram.buffers      = &piece;
  d.datagram.buffer_count = 1;
  async_io_connect_op c{};
  c.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
  c.socket      = t;
  c.peer        = v6;
  submit(q, {&d.header, &c.header});
  const std::vector<async_io_completion> done = collect(q, 2);
  for (const async_io_completion& x : done)
  {
    CHECK(x.result.result == async_io_result::ASYNC_IO_WRONG_FAMILY);
    CHECK(x.result.native_kind == native_error_kind::NATIVE_ERROR_NONE);
    CHECK(x.result.native_code == 0);
    CHECK(x.transferred == 0);
  }
  socket_close(t, false);
  socket_close(u.h, false);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: TCP connect, accept, streams")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound listener = bind_loopback(STREAM);
  REQUIRE(socket_listen(listener.h, 4).ok());
  // Not bound: Windows binds it before ConnectEx
  const socket_handle client = open_unbound(STREAM);
  attach(q, listener.h);
  attach(q, client);

  async_io_accept_op a{};
  a.header.kind = async_io_op_kind::ASYNC_IO_OP_ACCEPT;
  a.listener    = listener.h;
  async_io_connect_op c{};
  c.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
  c.socket      = client;
  c.peer        = listener.ep;
  submit(q, {&a.header, &c.header});
  std::vector<async_io_completion> done = collect(q, 2);
  const async_io_completion& accepted   = completion_of(done, a.header);
  const async_io_completion& connected  = completion_of(done, c.header);
  INFO("accept native code: " << accepted.result.native_code);
  INFO("connect native code: " << connected.result.native_code);
  REQUIRE(accepted.result.ok());
  REQUIRE(connected.result.ok());
  CHECK(accepted.transferred == 0);
  CHECK(connected.transferred == 0);
  const socket_handle server{accepted.accepted, listener.h.kind, listener.h.family};
  ip_endpoint client_ep{};
  REQUIRE(socket_local_endpoint(client, client_ep).ok());
  CHECK(a.peer.port == client_ep.port);
  CHECK(::memcmp(a.peer.address, client_ep.address, 16) == 0);
  // The connect context is set: the peer is known
  ip_endpoint remote{};
  REQUIRE(socket_remote_endpoint(client, remote).ok());
  CHECK(remote.port == listener.ep.port);
  attach(q, server);

  // A send in two pieces; a receive into a ring that wraps (two pieces),
  // repeated until every byte arrived
  const char head[] = "stream ";
  const char tail[] = "bytes";
  async_io_stream_send_op w{};
  w.header.kind              = async_io_op_kind::ASYNC_IO_OP_SEND_STREAM;
  w.socket                   = client;
  const socket_buffer out[2] = {{head, 7}, {tail, 5}};
  w.buffers                  = out;
  w.count                    = 2;
  submit(q, {&w.header});
  done = collect(q, 1);
  REQUIRE(done[0].result.ok());
  CHECK(done[0].transferred == 12);

  char ring[8]      = {};
  char received[16] = {};
  size_t total      = 0;
  async_io_stream_receive_op rd{};
  rd.header.kind = async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM;
  rd.socket      = server;
  while (total < 12)
  {
    const socket_mutable_buffer pieces[2] = {{ring + 5, 3}, {ring, 5}};
    rd.buffers                            = pieces;
    rd.count                              = 2;
    submit(q, {&rd.header});
    done = collect(q, 1);
    INFO("receive native code: " << done[0].result.native_code);
    REQUIRE(done[0].result.ok());
    const uint32_t n = done[0].transferred;
    REQUIRE(n > 0);
    REQUIRE(total + n <= sizeof(received));
    // In ring order: ring[5..8), then ring[0..5)
    for (uint32_t i = 0; i < n; ++i)
      received[total + i] = i < 3 ? ring[5 + i] : ring[i - 3];
    total += n;
  }
  CHECK(::memcmp(received, "stream bytes", 12) == 0);

  // The client stops sending: the end of the stream (OK, 0 bytes)
  REQUIRE(socket_shutdown(client, socket_direction::SOCKET_DIRECTION_SEND).ok());
  const socket_mutable_buffer room{ring, sizeof(ring)};
  rd.buffers = &room;
  rd.count   = 1;
  submit(q, {&rd.header});
  done = collect(q, 1);
  CHECK(done[0].result.ok());
  CHECK(done[0].transferred == 0);

  socket_close(server, false);
  socket_close(client, false);
  socket_close(listener.h, false);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: readable wait holds no buffer")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  tcp_pair p = connect_pair(q);
  async_io_readable_op r{};
  r.header.kind = async_io_op_kind::ASYNC_IO_OP_READABLE;
  r.socket      = p.server;

  // Nothing sent: it waits, and cancelling ends it
  submit(q, {&r.header});
  async_io_completion out[1]{};
  size_t count = 0;
  const auto quiet =
      async_io_queue_wait(q, out, 1, 1, deadline_after(50 * MS), count);
  CHECK(quiet.result == async_io_wait_result::ASYNC_IO_WAIT_TIMED_OUT);
  CHECK(count == 0);
  async_io_queue_cancel(q, r.header);
  std::vector<async_io_completion> done = collect(q, 1);
  CHECK(done[0].result.result == async_io_result::ASYNC_IO_CANCELED);

  // Data arrives: OK with 0 bytes, the data still waiting for a try-now
  // receive
  submit(q, {&r.header});
  const char ping[] = "ping";
  const socket_buffer piece{ping, 4};
  size_t sent = 0;
  REQUIRE(socket_send_stream(p.client, &piece, 1, sent).ok());
  REQUIRE(sent == 4);
  done = collect(q, 1);
  INFO("readable native code: " << done[0].result.native_code);
  REQUIRE(done[0].result.ok());
  CHECK(done[0].op == &r.header);
  CHECK(done[0].transferred == 0);
  char in[16]  = {};
  size_t total = 0;
  while (total < 4)
  {
    const socket_mutable_buffer room{
        in + total, static_cast<uint32_t>(sizeof(in) - total)};
    size_t received = 0;
    const auto st   = socket_receive_stream(p.server, &room, 1, received);
    if (st.result == stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK)
      continue; // loopback hands the bytes over in pieces
    REQUIRE(st.ok());
    REQUIRE(received > 0);
    total += received;
  }
  CHECK(::memcmp(in, "ping", 4) == 0);

  // The peer stops sending: readable again, the receive reads the end
  submit(q, {&r.header});
  REQUIRE(socket_shutdown(p.client, socket_direction::SOCKET_DIRECTION_SEND).ok());
  done = collect(q, 1);
  REQUIRE(done[0].result.ok());
  const socket_mutable_buffer room{in, sizeof(in)};
  size_t received = 0;
  REQUIRE(socket_receive_stream(p.server, &room, 1, received).ok());
  CHECK(received == 0);

  close_pair(p);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: refused connect and connected UDP")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  // TCP: nothing listens (Windows retries for about two seconds)
  const socket_handle t = open_unbound(STREAM);
  attach(q, t);
  async_io_connect_op c{};
  c.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
  c.socket      = t;
  c.peer        = loopback(closed_port(STREAM));
  submit(q, {&c.header});
  std::vector<async_io_completion> done = collect(q, 1);
  INFO("connect native code: " << done[0].result.native_code);
  CHECK(done[0].result.result == async_io_result::ASYNC_IO_REFUSED);
  socket_close(t, false);

  // Connected UDP: the peer's closed port fails the waiting receive
  const bound u = bind_loopback(DATAGRAM);
  attach(q, u.h);
  REQUIRE(socket_connect(u.h, loopback(closed_port(DATAGRAM))).ok());
  char in[8] = {};
  async_io_datagram_receive_op r{};
  r.header.kind       = async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM;
  r.socket            = u.h;
  r.datagram.buffer   = in;
  r.datagram.capacity = sizeof(in);
  const char byte     = 'p';
  const socket_buffer piece{&byte, 1};
  async_io_datagram_send_op d{};
  d.header.kind           = async_io_op_kind::ASYNC_IO_OP_SEND_DATAGRAM;
  d.socket                = u.h;
  d.datagram.buffers      = &piece; // `to` all zero: the connected peer
  d.datagram.buffer_count = 1;
  submit(q, {&r.header, &d.header});
  done                            = collect(q, 2);
  const async_io_completion& sent = completion_of(done, d.header);
  const async_io_completion& got  = completion_of(done, r.header);
  CHECK(sent.result.ok());
  INFO("receive native code: " << got.result.native_code);
  CHECK(got.result.result == async_io_result::ASYNC_IO_REFUSED);
  socket_close(u.h, false);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: cancel a waiting receive")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound u = bind_loopback(DATAGRAM);
  attach(q, u.h);
  char in[8] = {};
  async_io_datagram_receive_op r{};
  r.header.kind       = async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM;
  r.socket            = u.h;
  r.datagram.buffer   = in;
  r.datagram.capacity = sizeof(in);
  submit(q, {&r.header});
  async_io_queue_cancel(q, r.header);
  const std::vector<async_io_completion> done = collect(q, 1);
  CHECK(done[0].result.result == async_io_result::ASYNC_IO_CANCELED);
  socket_close(u.h, false);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io sockets: tracking")
{
  if (!tracking_compiled)
    return;
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound u = bind_loopback(DATAGRAM);
  attach(q, u.h);
  detail::track_meta m{};
  REQUIRE(
      detail::track_get(
          detail::SOCKET_TRACK_TYPE, detail::socket_key(u.h.native), &m));
  CHECK(m.words[detail::SOCKET_META_QUEUE] != 0);
  CHECK(m.words[detail::SOCKET_META_IN_FLIGHT] == 0);

  // Counted while in flight, given back by the wait
  char in[8] = {};
  async_io_datagram_receive_op r{};
  r.header.kind       = async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM;
  r.socket            = u.h;
  r.datagram.buffer   = in;
  r.datagram.capacity = sizeof(in);
  submit(q, {&r.header});
  REQUIRE(
      detail::track_get(
          detail::SOCKET_TRACK_TYPE, detail::socket_key(u.h.native), &m));
  CHECK(m.words[detail::SOCKET_META_IN_FLIGHT] == 1);
  async_io_queue_cancel(q, r.header);
  (void)collect(q, 1);
  REQUIRE(
      detail::track_get(
          detail::SOCKET_TRACK_TYPE, detail::socket_key(u.h.native), &m));
  CHECK(m.words[detail::SOCKET_META_IN_FLIGHT] == 0);
  socket_close(u.h, false);
  async_io_queue_destroy(q);
}

#if defined(OSPRIM_TEST_USER_CONFIG)
TEST_CASE("async_io sockets: precondition checks (user config)")
{
  if (!tracking_compiled)
    return;
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  const bound u = bind_loopback(DATAGRAM);
  attach(q, u.h);
  int before = osprim_test_assert_failures.load();
  (void)async_io_queue_attach_socket(q, u.h); // twice (Windows refuses it too)
  CHECK(osprim_test_assert_failures.load() == before + 1);
  socket_close(u.h, false);

  // A second stream send on one socket in the same batch
  const bound listener = bind_loopback(STREAM);
  REQUIRE(socket_listen(listener.h, 4).ok());
  const socket_handle client = open_unbound(STREAM);
  attach(q, listener.h);
  attach(q, client);
  async_io_accept_op a{};
  a.header.kind = async_io_op_kind::ASYNC_IO_OP_ACCEPT;
  a.listener    = listener.h;
  async_io_connect_op c{};
  c.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
  c.socket      = client;
  c.peer        = listener.ep;
  submit(q, {&a.header, &c.header});
  std::vector<async_io_completion> done = collect(q, 2);
  const async_io_completion& accepted   = completion_of(done, a.header);
  REQUIRE(accepted.result.ok());
  REQUIRE(completion_of(done, c.header).result.ok());
  const socket_handle server{accepted.accepted, listener.h.kind, listener.h.family};
  const char byte = 's';
  const socket_buffer piece{&byte, 1};
  async_io_stream_send_op w1{};
  w1.header.kind             = async_io_op_kind::ASYNC_IO_OP_SEND_STREAM;
  w1.socket                  = client;
  w1.buffers                 = &piece;
  w1.count                   = 1;
  async_io_stream_send_op w2 = w1;
  before                     = osprim_test_assert_failures.load();
  submit(q, {&w1.header, &w2.header});
  CHECK(osprim_test_assert_failures.load() == before + 1);
  (void)collect(q, 2);

  // A readable wait counts as the socket's stream receive
  attach(q, server);
  async_io_readable_op r1{};
  r1.header.kind          = async_io_op_kind::ASYNC_IO_OP_READABLE;
  r1.socket               = server;
  async_io_readable_op r2 = r1;
  before                  = osprim_test_assert_failures.load();
  submit(q, {&r1.header, &r2.header});
  CHECK(osprim_test_assert_failures.load() == before + 1);
  async_io_queue_cancel(q, r1.header);
  async_io_queue_cancel(q, r2.header);
  (void)collect(q, 2);

  socket_close(server, false);
  socket_close(client, false);
  socket_close(listener.h, false);
  async_io_queue_destroy(q);
}
#endif
