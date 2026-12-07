/*****************************************************************/ /**
 * @file   test_socket.cpp
 * @brief  Sockets: endpoint layout, opening every kind and family, the
 * settings applied to every socket, binding, endpoints, options and
 * tracking.
 *
 * IPv6 may be missing on CI machines (containers often have no ::1):
 * the IPv6 parts are skipped with a note when it is.
 *********************************************************************/
#include "internal.hpp"
#include "support.hpp"

#include <osprim/socket.hpp>

#include <doctest/doctest.h>

#include <string.h>

#include <chrono>
#include <initializer_list>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if OSPRIM_OS_WINDOWS
  #include "win32.hpp"
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <errno.h>
  #include <fcntl.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

using namespace osprim;
using namespace osprim_test;

namespace
{
  constexpr socket_kind DATAGRAM = socket_kind::SOCKET_KIND_DATAGRAM;
  constexpr socket_kind STREAM   = socket_kind::SOCKET_KIND_STREAM;
  constexpr socket_family DUAL   = socket_family::SOCKET_FAMILY_IPV6_DUAL;
  constexpr socket_family V6     = socket_family::SOCKET_FAMILY_IPV6_ONLY;
  constexpr socket_family V4     = socket_family::SOCKET_FAMILY_IPV4_ONLY;

  /// @brief a.b.c.d:port, IPv4-mapped.
  ip_endpoint ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port = 0)
  {
    ip_endpoint e{};
    e.address[10] = 0xff;
    e.address[11] = 0xff;
    e.address[12] = a;
    e.address[13] = b;
    e.address[14] = c;
    e.address[15] = d;
    e.port        = port;
    return e;
  }

  /// @brief [::1]:port.
  ip_endpoint ipv6_loopback(uint16_t port = 0)
  {
    ip_endpoint e{};
    e.address[15] = 1;
    e.port        = port;
    return e;
  }

  /// @brief [::]:port.
  ip_endpoint ipv6_any(uint16_t port = 0)
  {
    ip_endpoint e{};
    e.port = port;
    return e;
  }

  status<socket_open_result> open_socket(
      socket_kind kind, socket_family family, socket_handle& out)
  {
    socket_desc desc;
    desc.kind   = kind;
    desc.family = family;
    return socket_open(desc, out);
  }

  /// @brief Whether an IPv6 socket can be opened and bound to ::1.
  bool ipv6_loopback_available()
  {
    socket_handle s{};
    const auto o = open_socket(DATAGRAM, V6, s);
    if (!o.ok())
    {
      note(
          "IPv6 sockets unavailable (result %d, native code %d)",
          static_cast<int>(o.result), o.native_code);
      return false;
    }
    const auto b = socket_bind(s, ipv6_loopback());
    socket_close(s, false);
    if (!b.ok())
      note(
          "::1 unavailable (result %d, native code %d)", static_cast<int>(b.result),
          b.native_code);
    return b.ok();
  }

  /// @brief Reads an int socket option directly from the OS.
  /// Windows writes some options as a single byte (TCP_NODELAY, IPV6_V6ONLY
  /// on some sockets) and reports that size: only those bytes are read.
  int raw_option(socket_handle s, int level, int name)
  {
    unsigned char bytes[sizeof(int)] = {};
#if OSPRIM_OS_WINDOWS
    int size = sizeof(bytes);
    REQUIRE(
        ::getsockopt(
            static_cast<SOCKET>(s.native), level, name,
            reinterpret_cast<char*>(bytes), &size)
        == 0);
#else
    socklen_t size = sizeof(bytes);
    REQUIRE(::getsockopt(s.native, level, name, bytes, &size) == 0);
#endif
    if (size == 1)
      return bytes[0];
    REQUIRE(size == static_cast<decltype(size)>(sizeof(int)));
    int value = 0;
    ::memcpy(&value, bytes, sizeof(value));
    return value;
  }

  /// @brief True if a one-byte receive reports "would block" (non-blocking).
  bool receive_would_block(socket_handle s)
  {
    char byte = 0;
#if OSPRIM_OS_WINDOWS
    const int r = ::recv(static_cast<SOCKET>(s.native), &byte, 1, 0);
    return r == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK;
#else
    const ssize_t r = ::recv(s.native, &byte, 1, 0);
    return r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
  }

  bool is_ipv4_loopback(const ip_endpoint& e)
  {
    const ip_endpoint l = ipv4(127, 0, 0, 1, e.port);
    return ::memcmp(e.address, l.address, 16) == 0 && e.scope_id == 0;
  }
} // namespace

TEST_CASE("socket: endpoint layout")
{
  static_assert(sizeof(ip_endpoint) == 24);
  static_assert(alignof(ip_endpoint) == 4);
  static_assert(std::is_standard_layout_v<ip_endpoint>);
  static_assert(std::is_trivially_copyable_v<ip_endpoint>);
  static_assert(offsetof(ip_endpoint, port) == 16);
  static_assert(offsetof(ip_endpoint, reserved) == 18);
  static_assert(offsetof(ip_endpoint, scope_id) == 20);
  static_assert(std::is_trivially_copyable_v<socket_handle>);

  CHECK(ipv4(127, 0, 0, 1, 80) == ipv4(127, 0, 0, 1, 80));
  CHECK_FALSE(ipv4(127, 0, 0, 1, 80) == ipv4(127, 0, 0, 1, 81));
  CHECK(detail::ip_is_v4_mapped(ipv4(0, 0, 0, 0).address));
  CHECK_FALSE(detail::ip_is_v4_mapped(ipv6_loopback().address));
  CHECK_FALSE(detail::ip_is_v4_mapped(ipv6_any().address));

  CHECK(detail::ip_fits_family(ipv4(127, 0, 0, 1), V4));
  CHECK(detail::ip_fits_family(ipv4(127, 0, 0, 1), DUAL));
  CHECK_FALSE(detail::ip_fits_family(ipv4(127, 0, 0, 1), V6));
  CHECK_FALSE(detail::ip_fits_family(ipv6_loopback(), V4));
  CHECK(detail::ip_fits_family(ipv6_loopback(), DUAL));
  CHECK(detail::ip_fits_family(ipv6_loopback(), V6));
}

TEST_CASE("socket: open and close every kind and family")
{
  session s;
  for (const socket_kind kind : {DATAGRAM, STREAM})
  {
    for (const socket_family family : {DUAL, V6, V4})
    {
      socket_handle h{};
      const auto o = open_socket(kind, family, h);
      if (family != V4
          && o.result == socket_open_result::SOCKET_OPEN_FAMILY_UNSUPPORTED)
      {
        note("IPv6 unsupported on this machine");
        continue;
      }
      REQUIRE(o.ok());
      CHECK(h.kind == kind);
      CHECK(h.family == family);
      CHECK(socket_native(h) == h.native);
      socket_close(h, kind == STREAM); // abort: nothing to reset, must not fail
    }
  }
}

TEST_CASE("socket: registered I/O")
{
  session s;
  socket_desc desc;
  desc.family        = V4;
  desc.registered_io = true;
  socket_handle h{};
  const auto o = socket_open(desc, h);
#if OSPRIM_OS_WINDOWS
  if (!o.ok())
    note(
        "registered I/O socket refused: result %d, native code %d",
        static_cast<int>(o.result), o.native_code);
  REQUIRE(o.ok());
  socket_close(h, false);
#else
  CHECK(o.result == socket_open_result::SOCKET_OPEN_UNSUPPORTED);
#endif
}

TEST_CASE("socket: settings applied to every socket")
{
  session s;
  for (const socket_kind kind : {DATAGRAM, STREAM})
  {
    for (const socket_family family : {DUAL, V6, V4})
    {
      CAPTURE(static_cast<int>(kind));
      CAPTURE(static_cast<int>(family));
      socket_handle h{};
      const auto o = open_socket(kind, family, h);
      if (!o.ok() && family != V4)
        continue; // IPv6 unsupported: reported by the open test
      REQUIRE(o.ok());

#if OSPRIM_OS_WINDOWS
      DWORD flags = 0;
      REQUIRE(::GetHandleInformation(reinterpret_cast<HANDLE>(h.native), &flags));
      CHECK((flags & HANDLE_FLAG_INHERIT) == 0);
      if (kind == STREAM)
        CHECK(raw_option(h, SOL_SOCKET, SO_EXCLUSIVEADDRUSE) != 0);
#else
      CHECK((::fcntl(h.native, F_GETFL) & O_NONBLOCK) != 0);
      CHECK((::fcntl(h.native, F_GETFD) & FD_CLOEXEC) != 0);
      if (kind == STREAM)
        CHECK(raw_option(h, SOL_SOCKET, SO_REUSEADDR) != 0);
#endif
#if OSPRIM_OS_APPLE
      CHECK(raw_option(h, SOL_SOCKET, SO_NOSIGPIPE) != 0);
#endif
      if (family != V4)
        CHECK((raw_option(h, IPPROTO_IPV6, IPV6_V6ONLY) != 0) == (family == V6));

      // Non-blocking: a receive on a bound UDP socket returns at once
      if (kind == DATAGRAM && family != V6)
      {
        REQUIRE(socket_bind(h, ipv4(127, 0, 0, 1)).ok());
        CHECK(receive_would_block(h));
      }
      socket_close(h, false);
    }
  }
}

TEST_CASE("socket: bind and endpoints")
{
  session s;
  for (const socket_kind kind : {DATAGRAM, STREAM})
  {
    CAPTURE(static_cast<int>(kind));
    socket_handle h{};
    REQUIRE(open_socket(kind, V4, h).ok());
    ip_endpoint e{};
    CHECK(
        socket_local_endpoint(h, e).result
        == socket_endpoint_result::SOCKET_ENDPOINT_NONE);
    CHECK(
        socket_remote_endpoint(h, e).result
        == socket_endpoint_result::SOCKET_ENDPOINT_NONE);

    REQUIRE(socket_bind(h, ipv4(127, 0, 0, 1)).ok());
    REQUIRE(socket_local_endpoint(h, e).ok());
    CHECK(is_ipv4_loopback(e));
    CHECK(e.port != 0);
    CHECK(e.reserved == 0);
    CHECK(
        socket_remote_endpoint(h, e).result
        == socket_endpoint_result::SOCKET_ENDPOINT_NONE);
    socket_close(h, false);
  }

  // A dual-stack socket bound to IPv4 loopback reports it IPv4-mapped
  {
    socket_handle h{};
    const auto o = open_socket(DATAGRAM, DUAL, h);
    if (o.ok())
    {
      REQUIRE(socket_bind(h, ipv4(127, 0, 0, 1)).ok());
      ip_endpoint e{};
      REQUIRE(socket_local_endpoint(h, e).ok());
      CHECK(is_ipv4_loopback(e));
      socket_close(h, false);
    }
  }

  if (!ipv6_loopback_available())
    return;
  for (const socket_family family : {DUAL, V6})
  {
    socket_handle h{};
    REQUIRE(open_socket(DATAGRAM, family, h).ok());
    REQUIRE(socket_bind(h, ipv6_loopback()).ok());
    ip_endpoint e{};
    REQUIRE(socket_local_endpoint(h, e).ok());
    CHECK(e == ipv6_loopback(e.port));
    CHECK(e.port != 0);
    socket_close(h, false);
  }
  {
    socket_handle h{};
    REQUIRE(open_socket(DATAGRAM, DUAL, h).ok());
    REQUIRE(socket_bind(h, ipv6_any()).ok());
    ip_endpoint e{};
    REQUIRE(socket_local_endpoint(h, e).ok());
    CHECK(e == ipv6_any(e.port));
    socket_close(h, false);
  }
}

TEST_CASE("socket: addresses of the wrong family are refused")
{
  session s;
  socket_handle h{};
  REQUIRE(open_socket(DATAGRAM, V4, h).ok());
  const auto b = socket_bind(h, ipv6_loopback());
  CHECK(b.result == socket_bind_result::SOCKET_BIND_WRONG_FAMILY);
  CHECK(b.native_kind == native_error_kind::NATIVE_ERROR_NONE);
  socket_close(h, false);

  if (open_socket(DATAGRAM, V6, h).ok())
  {
    CHECK(
        socket_bind(h, ipv4(127, 0, 0, 1)).result
        == socket_bind_result::SOCKET_BIND_WRONG_FAMILY);
    socket_close(h, false);
  }
}

TEST_CASE("socket: address unavailable")
{
  session s;
  socket_handle h{};
  REQUIRE(open_socket(DATAGRAM, V4, h).ok());
  // 192.0.2.0/24 is reserved for documentation: never a local address
  const auto b = socket_bind(h, ipv4(192, 0, 2, 1));
  CHECK(b.result == socket_bind_result::SOCKET_BIND_ADDRESS_UNAVAILABLE);
  socket_close(h, false);
}

TEST_CASE("socket: address in use, and shared ports")
{
  session s;
  socket_handle first{};
  REQUIRE(open_socket(DATAGRAM, V4, first).ok());
  REQUIRE(socket_bind(first, ipv4(127, 0, 0, 1)).ok());
  ip_endpoint taken{};
  REQUIRE(socket_local_endpoint(first, taken).ok());

  socket_handle second{};
  REQUIRE(open_socket(DATAGRAM, V4, second).ok());
  CHECK(
      socket_bind(second, taken).result
      == socket_bind_result::SOCKET_BIND_ADDRESS_IN_USE);
  socket_close(second, false);
  socket_close(first, false);

  // Both sockets share the port
  REQUIRE(open_socket(DATAGRAM, V4, first).ok());
  REQUIRE(socket_set_shared_port(first, true).ok());
  REQUIRE(socket_bind(first, ipv4(127, 0, 0, 1)).ok());
  REQUIRE(socket_local_endpoint(first, taken).ok());
  REQUIRE(open_socket(DATAGRAM, V4, second).ok());
  REQUIRE(socket_set_shared_port(second, true).ok());
  CHECK(socket_bind(second, taken).ok());
  socket_close(second, false);
  socket_close(first, false);
}

TEST_CASE("socket: load balance groups")
{
  session s;
  socket_handle first{};
  REQUIRE(open_socket(DATAGRAM, V4, first).ok());
  const auto g = socket_set_load_balance_group(first, true);
#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
  REQUIRE(g.ok());
  REQUIRE(socket_bind(first, ipv4(127, 0, 0, 1)).ok());
  ip_endpoint taken{};
  REQUIRE(socket_local_endpoint(first, taken).ok());
  socket_handle second{};
  REQUIRE(open_socket(DATAGRAM, V4, second).ok());
  REQUIRE(socket_set_load_balance_group(second, true).ok());
  CHECK(socket_bind(second, taken).ok());
  socket_close(second, false);
#else
  CHECK(g.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED);
#endif
  socket_close(first, false);
}

TEST_CASE("socket: buffer sizes")
{
  session s;
  for (const socket_kind kind : {DATAGRAM, STREAM})
  {
    CAPTURE(static_cast<int>(kind));
    socket_handle h{};
    REQUIRE(open_socket(kind, V4, h).ok());
    socket_buffer_sizes before{};
    REQUIRE(socket_set_buffer_sizes(h, {0, 0}, before).ok());
    CHECK(before.send > 0);
    CHECK(before.receive > 0);

    socket_buffer_sizes granted{};
    REQUIRE(socket_set_buffer_sizes(h, {0, 64 * 1024}, granted).ok());
    CHECK(granted.send == before.send);  // 0: unchanged
    CHECK(granted.receive >= 64 * 1024); // Linux doubles, others keep it
    note(
        "%s buffers: default send %u receive %u; 64 KiB receive granted as %u",
        kind == STREAM ? "TCP" : "UDP", before.send, before.receive,
        granted.receive);

    REQUIRE(socket_set_buffer_sizes(h, {4 * 1024 * 1024, 4 * 1024 * 1024}, granted)
                .ok());
    note("4 MiB granted as send %u receive %u", granted.send, granted.receive);
    socket_close(h, false);
  }
}

TEST_CASE("socket: TCP options")
{
  session s;
  socket_handle h{};
  REQUIRE(open_socket(STREAM, V4, h).ok());
  REQUIRE(socket_set_no_delay(h, true).ok());
  CHECK(raw_option(h, IPPROTO_TCP, TCP_NODELAY) != 0);
  REQUIRE(socket_set_no_delay(h, false).ok());
  CHECK(raw_option(h, IPPROTO_TCP, TCP_NODELAY) == 0);

  const auto u = socket_set_unsent_limit(h, 16 * 1024);
#if OSPRIM_OS_WINDOWS
  CHECK(u.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED);
#else
  REQUIRE(u.ok());
  CHECK(raw_option(h, IPPROTO_TCP, TCP_NOTSENT_LOWAT) == 16 * 1024);
  CHECK(socket_set_unsent_limit(h, UINT32_MAX).ok());
#endif
  socket_close(h, false);
}

TEST_CASE("socket: UDP options")
{
  session s;
  for (const socket_family family : {DUAL, V6, V4})
  {
    CAPTURE(static_cast<int>(family));
    socket_handle h{};
    if (!open_socket(DATAGRAM, family, h).ok())
      continue; // IPv6 unsupported: reported by the open test
    REQUIRE(socket_set_broadcast(h, true).ok());
    CHECK(raw_option(h, SOL_SOCKET, SO_BROADCAST) != 0);
    REQUIRE(socket_set_broadcast(h, false).ok());

    const auto on = socket_set_dont_fragment(h, true);
    if (!on.ok())
      note(
          "dont_fragment refused: result %d, native code %d",
          static_cast<int>(on.result), on.native_code);
    CHECK(on.ok());
    CHECK(socket_set_dont_fragment(h, false).ok());
    socket_close(h, false);
  }
}

TEST_CASE("socket: tracking")
{
  if (!tracking_compiled)
    return;
  {
    session s;
    socket_handle h{};
    REQUIRE(open_socket(DATAGRAM, V4, h).ok());
    detail::track_meta m{};
    CHECK(
        detail::track_get(
            detail::SOCKET_TRACK_TYPE, detail::socket_key(h.native), &m));
    const diagnostic_log& log = s.end();
    REQUIRE(log.count == 1);
    CHECK(log.entries[0].kind == diagnostic_kind::DIAGNOSTIC_HANDLE_LEAK);
    CHECK(::strcmp(log.entries[0].handle_type, "socket") == 0);
    CHECK(log.entries[0].native_value == detail::socket_key(h.native));
    // After deinitialize: not tracked any more. Windows already released
    // it (WSACleanup resets open sockets), POSIX closes it here.
    socket_close(h, false);
  }
  {
    session s;
    socket_handle h{};
    REQUIRE(open_socket(STREAM, V4, h).ok());
    socket_close(h, false);
    CHECK(detail::tracked_count() == 0);
  }
}

/*****************************/
/* DATAGRAMS                 */
/*****************************/

namespace
{
  /// @brief A bound socket and its endpoint.
  struct bound_socket
  {
    socket_handle h{};
    ip_endpoint ep{};
  };

  /// @brief A UDP socket bound to `address` (port 0).
  bound_socket udp_bind(socket_family family, const ip_endpoint& address)
  {
    bound_socket u;
    REQUIRE(open_socket(DATAGRAM, family, u.h).ok());
    REQUIRE(socket_bind(u.h, address).ok());
    REQUIRE(socket_local_endpoint(u.h, u.ep).ok());
    return u;
  }

  /// @brief Receives into `records` until `want` datagrams arrived or two
  /// seconds passed (loopback delivery is not always immediate on Windows).
  size_t receive_until(socket_handle s, datagram_receive* records, size_t want)
  {
    using clock    = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::seconds(2);
    size_t got     = 0;
    while (got < want && clock::now() < end)
    {
      size_t n     = 0;
      const auto r = socket_receive_datagrams(s, records + got, want - got, n);
      REQUIRE(r.ok());
      got += n;
      if (n == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return got;
  }

  /// @brief One datagram made of a single piece.
  datagram_send one_piece(const ip_endpoint& to, const socket_buffer& piece)
  {
    return datagram_send{to, &piece, 1};
  }
} // namespace

TEST_CASE("datagrams: gather, order and sender")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));

  const char header[]        = "hdr:";
  const char* payloads[3]    = {"zero", "one", "two"};
  socket_buffer pieces[3][2] = {};
  datagram_send records[3]   = {};
  for (size_t i = 0; i < 3; ++i)
  {
    pieces[i][0] = {header, 4};
    pieces[i][1] = {payloads[i], static_cast<uint32_t>(::strlen(payloads[i]))};
    records[i]   = {rx.ep, pieces[i], 2};
  }
  size_t sent  = 0;
  const auto r = socket_send_datagrams(tx.h, records, 3, sent);
  REQUIRE(r.ok());
  CHECK(sent == 3);

  char buffers[3][32]          = {};
  datagram_receive received[3] = {};
  for (size_t i = 0; i < 3; ++i)
    received[i] = {buffers[i], sizeof(buffers[i]), 0, {}, false};
  REQUIRE(receive_until(rx.h, received, 3) == 3);
  for (size_t i = 0; i < 3; ++i)
  {
    CAPTURE(i);
    const std::string expected = std::string("hdr:") + payloads[i];
    CHECK(received[i].size == expected.size());
    CHECK(std::string(buffers[i], received[i].size) == expected);
    CHECK_FALSE(received[i].truncated);
    CHECK(received[i].from == tx.ep);
  }
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: nothing waiting, and empty batches")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  char buffer[16]       = {};
  datagram_receive r    = {buffer, sizeof(buffer), 0, {}, false};
  size_t n              = 99;
  REQUIRE(socket_receive_datagrams(rx.h, &r, 1, n).ok());
  CHECK(n == 0);
  n = 99;
  REQUIRE(socket_receive_datagrams(rx.h, &r, 0, n).ok());
  CHECK(n == 0);
  n = 99;
  REQUIRE(socket_send_datagrams(rx.h, nullptr, 0, n).ok());
  CHECK(n == 0);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: truncation and empty datagrams")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));

  char big[100];
  for (size_t i = 0; i < sizeof(big); ++i)
    big[i] = static_cast<char>(i);
  const socket_buffer big_piece  = {big, sizeof(big)};
  const datagram_send records[2] = {
      one_piece(rx.ep, big_piece), datagram_send{rx.ep, nullptr, 0}};
  size_t sent  = 0;
  const auto r = socket_send_datagrams(tx.h, records, 2, sent);
  if (!r.ok())
    note(
        "send refused at record %zu: result %d, native code %d", sent,
        static_cast<int>(r.result), r.native_code);
  REQUIRE(r.ok());
  CHECK(sent == 2);

  char small[10]               = {};
  char other[10]               = {};
  datagram_receive received[2] = {
      {small, sizeof(small), 0, {}, false}, {other, sizeof(other), 0, {}, false}};
  REQUIRE(receive_until(rx.h, received, 2) == 2);
  CHECK(received[0].truncated);
  CHECK(received[0].size == sizeof(small));
  CHECK(::memcmp(small, big, sizeof(small)) == 0);
  CHECK_FALSE(
      received[1].truncated); // the empty one: the rest of the big one is gone
  CHECK(received[1].size == 0);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: a record of the wrong family stops the batch")
{
  session s;
  const bound_socket rx          = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx          = udp_bind(V4, ipv4(127, 0, 0, 1));
  const char byte                = 'x';
  const socket_buffer piece      = {&byte, 1};
  const datagram_send records[3] = {
      one_piece(rx.ep, piece), one_piece(ipv6_loopback(rx.ep.port), piece),
      one_piece(rx.ep, piece)};
  size_t sent  = 0;
  const auto r = socket_send_datagrams(tx.h, records, 3, sent);
  CHECK(r.result == datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
  CHECK(sent == 1);

  char buffer[4]               = {};
  datagram_receive received[3] = {
      {buffer, sizeof(buffer), 0, {}, false},
      {buffer, sizeof(buffer), 0, {}, false},
      {buffer, sizeof(buffer), 0, {}, false}};
  CHECK(receive_until(rx.h, received, 1) == 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  size_t n = 0;
  REQUIRE(socket_receive_datagrams(rx.h, received, 3, n).ok());
  CHECK(n == 0); // the third record was not sent
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: too large")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));
  std::vector<char> data(70000, 'x'); // above the 65,507-byte IPv4 maximum
  const socket_buffer piece  = {data.data(), static_cast<uint32_t>(data.size())};
  const datagram_send record = one_piece(rx.ep, piece);
  size_t sent                = 99;
  const auto r               = socket_send_datagrams(tx.h, &record, 1, sent);
  CHECK(r.result == datagram_send_result::DATAGRAM_SEND_TOO_LARGE);
  CHECK(sent == 0);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: batches larger than a chunk")
{
  // More records than one chunk, and more gather pieces than one chunk holds
  constexpr size_t COUNT = 200;
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));
  socket_buffer_sizes granted{};
  REQUIRE(socket_set_buffer_sizes(rx.h, {0, 4 * 1024 * 1024}, granted).ok());

  std::vector<uint32_t> index(COUNT);
  std::vector<socket_buffer> pieces(COUNT * 2);
  std::vector<datagram_send> records(COUNT);
  const char tag = 't';
  for (size_t i = 0; i < COUNT; ++i)
  {
    index[i]          = static_cast<uint32_t>(i);
    pieces[i * 2]     = {&tag, 1};
    pieces[i * 2 + 1] = {&index[i], sizeof(uint32_t)};
    records[i]        = {rx.ep, &pieces[i * 2], 2};
  }
  size_t sent  = 0;
  const auto r = socket_send_datagrams(tx.h, records.data(), COUNT, sent);
  REQUIRE(r.ok());
  CHECK(sent == COUNT);

  std::vector<char> buffers(COUNT * 8);
  std::vector<datagram_receive> received(COUNT);
  for (size_t i = 0; i < COUNT; ++i)
    received[i] = {&buffers[i * 8], 8, 0, {}, false};
  const size_t got = receive_until(rx.h, received.data(), COUNT);
  CHECK(got == COUNT);
  for (size_t i = 0; i < got; ++i)
  {
    CAPTURE(i);
    REQUIRE(received[i].size == 5);
    CHECK(buffers[i * 8] == 't');
    uint32_t value = 0;
    ::memcpy(&value, &buffers[i * 8 + 1], sizeof(value));
    CHECK(value == i); // loopback keeps the order
  }
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: dual-stack and IPv6 sockets")
{
  session s;
  const char byte           = 'x';
  const socket_buffer piece = {&byte, 1};
  char buffer[4]            = {};
  datagram_receive received = {buffer, sizeof(buffer), 0, {}, false};
  size_t sent               = 0;

  // IPv4 traffic between an IPV4_ONLY and a dual-stack socket: the
  // dual-stack side reports the IPv4 peer IPv4-mapped, like every endpoint
  socket_handle probe{};
  if (open_socket(DATAGRAM, DUAL, probe).ok())
  {
    socket_close(probe, false);
    const bound_socket dual = udp_bind(DUAL, ipv4(127, 0, 0, 1));
    const bound_socket v4   = udp_bind(V4, ipv4(127, 0, 0, 1));
    datagram_send record    = one_piece(dual.ep, piece);
    REQUIRE(socket_send_datagrams(v4.h, &record, 1, sent).ok());
    REQUIRE(receive_until(dual.h, &received, 1) == 1);
    CHECK(received.from == v4.ep);
    record = one_piece(v4.ep, piece);
    REQUIRE(socket_send_datagrams(dual.h, &record, 1, sent).ok());
    REQUIRE(receive_until(v4.h, &received, 1) == 1);
    CHECK(received.from == dual.ep);
    socket_close(v4.h, false);
    socket_close(dual.h, false);
  }

  if (!ipv6_loopback_available())
    return;
  const bound_socket a = udp_bind(V6, ipv6_loopback());
  const bound_socket b = udp_bind(DUAL, ipv6_loopback());
  datagram_send record = one_piece(b.ep, piece);
  REQUIRE(socket_send_datagrams(a.h, &record, 1, sent).ok());
  REQUIRE(receive_until(b.h, &received, 1) == 1);
  CHECK(received.from == a.ep);
  socket_close(b.h, false);
  socket_close(a.h, false);
}

/*****************************/
/* DATAGRAM EXTRAS           */
/*****************************/

namespace
{
  constexpr datagram_extra EXTRA_LOCAL =
      datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS;
  constexpr datagram_extra EXTRA_ECN = datagram_extra::DATAGRAM_EXTRA_ECN;
  constexpr datagram_extra EXTRA_TIMESTAMP =
      datagram_extra::DATAGRAM_EXTRA_TIMESTAMP;
  constexpr datagram_extra EXTRA_ALL = EXTRA_LOCAL | EXTRA_ECN | EXTRA_TIMESTAMP;

  /// @brief Turns every extra on, noting what was refused.
  datagram_extra enable_extras(socket_handle h)
  {
    datagram_extra granted{};
    const auto r = socket_set_receive_extras(h, EXTRA_ALL, granted);
    if (!r.ok())
      note(
          "extras refused: wanted 0x%x, granted 0x%x, native code %d",
          static_cast<unsigned>(EXTRA_ALL), static_cast<unsigned>(granted),
          r.native_code);
    CHECK(r.ok() == (granted == EXTRA_ALL));
    return granted;
  }

  /// @brief Sends one byte from `tx` to `rx` with `ecn` and `local`, and
  /// receives it with its extras.
  datagram_receive round_trip(
      const bound_socket& tx, const bound_socket& rx, uint8_t ecn,
      const ip_endpoint& local, char* buffer)
  {
    const char byte           = 'e';
    const socket_buffer piece = {&byte, 1};
    datagram_send record      = one_piece(rx.ep, piece);
    record.ecn                = ecn;
    record.local              = local;
    size_t sent               = 0;
    const auto r              = socket_send_datagrams(tx.h, &record, 1, sent);
    if (!r.ok())
      note(
          "send with extras refused: result %d, native code %d",
          static_cast<int>(r.result), r.native_code);
    REQUIRE(r.ok());
    datagram_receive received = {buffer, 4, 0, {}, false};
    REQUIRE(receive_until(rx.h, &received, 1) == 1);
    return received;
  }
} // namespace

TEST_CASE("datagram extras: flags")
{
  CHECK((EXTRA_LOCAL | EXTRA_ECN) != EXTRA_LOCAL);
  CHECK(datagram_extra_has(EXTRA_ALL, EXTRA_ECN));
  CHECK_FALSE(datagram_extra_has(EXTRA_LOCAL, EXTRA_ECN));
  CHECK((EXTRA_ALL & ~EXTRA_ECN) == (EXTRA_LOCAL | EXTRA_TIMESTAMP));
  CHECK(~datagram_extra::DATAGRAM_EXTRA_NONE == EXTRA_ALL);
  datagram_extra e = datagram_extra::DATAGRAM_EXTRA_NONE;
  e |= EXTRA_TIMESTAMP;
  CHECK(e == EXTRA_TIMESTAMP);
  e &= EXTRA_LOCAL;
  CHECK(e == datagram_extra::DATAGRAM_EXTRA_NONE);

  CHECK(detail::ip_is_unspecified(ipv6_any().address));
  CHECK(detail::ip_is_unspecified(ipv4(0, 0, 0, 0).address));
  CHECK_FALSE(detail::ip_is_unspecified(ipv4(127, 0, 0, 1).address));
  CHECK_FALSE(detail::ip_is_unspecified(ipv6_loopback().address));

  CHECK(detail::received_at_from_age(awake_instant{1000}, 300).ns == 700);
  CHECK(detail::received_at_from_age(awake_instant{1000}, -5).ns == 1000);
}

TEST_CASE("datagram extras: IPv4 arrival address, ECN and timestamps")
{
  session s;
  const bound_socket rx        = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx        = udp_bind(V4, ipv4(127, 0, 0, 1));
  const datagram_extra granted = enable_extras(rx.h);
#if OSPRIM_OS_WINDOWS
  // SIO_TIMESTAMPING needs build 20348 (Windows 11, Server 2022)
  CHECK(datagram_extra_has(granted, EXTRA_LOCAL | EXTRA_ECN));
#else
  CHECK(granted == EXTRA_ALL);
#endif

  char buffer[4]             = {};
  const awake_instant before = awake_now();
  const datagram_receive r   = round_trip(tx, rx, 1, ip_endpoint{}, buffer);
  const awake_instant after  = awake_now();
  CHECK(r.size == 1);

  REQUIRE(datagram_extra_has(r.present, EXTRA_LOCAL));
  CHECK(is_ipv4_loopback(r.local));
  CHECK(r.local.port == 0);
  CHECK(r.interface_index != 0);

#if OSPRIM_OS_WINDOWS
  if (!datagram_extra_has(r.present, EXTRA_ECN))
    note("Windows reported no ECN on loopback");
  else
    CHECK(r.ecn == 1);
#else
  REQUIRE(datagram_extra_has(r.present, EXTRA_ECN));
  CHECK(r.ecn == 1);
#endif

  if (datagram_extra_has(granted, EXTRA_TIMESTAMP))
  {
#if OSPRIM_OS_WINDOWS
    if (!datagram_extra_has(r.present, EXTRA_TIMESTAMP))
      note("Windows reported no timestamp on loopback");
#else
    REQUIRE(datagram_extra_has(r.present, EXTRA_TIMESTAMP));
#endif
    if (datagram_extra_has(r.present, EXTRA_TIMESTAMP))
    {
      // Never after the receive, and not before the send (2 ms of slack
      // for the conversion between clocks)
      CHECK(r.received_at <= after);
      CHECK(r.received_at.ns >= before.ns - 2000000);
      note(
          "timestamp: %lld us after the send, %lld us before the end of the receive",
          static_cast<long long>((r.received_at.ns - before.ns) / 1000),
          static_cast<long long>((after.ns - r.received_at.ns) / 1000));
    }
  }

  // Turning the extras off: nothing is reported any more
  datagram_extra none{};
  REQUIRE(socket_set_receive_extras(rx.h, datagram_extra::DATAGRAM_EXTRA_NONE, none)
              .ok());
  CHECK(none == datagram_extra::DATAGRAM_EXTRA_NONE);
  const datagram_receive plain = round_trip(tx, rx, 0, ip_endpoint{}, buffer);
  CHECK(plain.present == datagram_extra::DATAGRAM_EXTRA_NONE);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagram extras: choosing the source address")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(0, 0, 0, 0)); // any address
#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
  // The whole 127.0.0.0/8 network is a local source on Linux
  const ip_endpoint source = ipv4(127, 0, 0, 2);
#else
  // Apple and Windows only accept 127.0.0.1 as a loopback source
  const ip_endpoint source = ipv4(127, 0, 0, 1);
#endif
  char buffer[4]           = {};
  const datagram_receive r = round_trip(tx, rx, 0, source, buffer);
  CHECK(::memcmp(r.from.address, source.address, 16) == 0);
  CHECK(r.from.port == tx.ep.port);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagram extras: a local address of the other IP version stops the batch")
{
  session s;
  socket_handle probe{};
  if (!open_socket(DATAGRAM, DUAL, probe).ok())
    return;
  socket_close(probe, false);
  const bound_socket rx     = udp_bind(DUAL, ipv4(127, 0, 0, 1));
  const bound_socket tx     = udp_bind(DUAL, ipv6_any());
  const char byte           = 'x';
  const socket_buffer piece = {&byte, 1};
  datagram_send record      = one_piece(rx.ep, piece);
  record.local              = ipv6_loopback();
  size_t sent               = 99;
  CHECK(
      socket_send_datagrams(tx.h, &record, 1, sent).result
      == datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
  CHECK(sent == 0);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagram extras: dual-stack and IPv6 sockets")
{
  session s;
  char buffer[4] = {};
  socket_handle probe{};
  if (open_socket(DATAGRAM, DUAL, probe).ok())
  {
    socket_close(probe, false);
    // IPv4 traffic on a dual-stack socket
    const bound_socket rx        = udp_bind(DUAL, ipv4(127, 0, 0, 1));
    const bound_socket tx        = udp_bind(DUAL, ipv4(127, 0, 0, 1));
    const datagram_extra granted = enable_extras(rx.h);
    CHECK(datagram_extra_has(granted, EXTRA_LOCAL | EXTRA_ECN));
#if OSPRIM_OS_APPLE
    // The source address would go in an IPv6-level message there: not sent
    const ip_endpoint source = ip_endpoint{};
#else
    const ip_endpoint source = ipv4(127, 0, 0, 1);
#endif
    const datagram_receive r = round_trip(tx, rx, 2, source, buffer);
#if OSPRIM_OS_APPLE
    // Apple only takes IPv6-level options on IPv6 sockets: whether they
    // cover IPv4 traffic is what this reports
    note(
        "Apple dual-stack, IPv4 traffic: extras present 0x%x, ecn %u",
        static_cast<unsigned>(r.present), static_cast<unsigned>(r.ecn));
#else
    REQUIRE(datagram_extra_has(r.present, EXTRA_LOCAL));
    CHECK(is_ipv4_loopback(r.local));
  #if OSPRIM_OS_WINDOWS
    if (datagram_extra_has(r.present, EXTRA_ECN))
      CHECK(r.ecn == 2);
  #else
    REQUIRE(datagram_extra_has(r.present, EXTRA_ECN));
    CHECK(r.ecn == 2);
  #endif
#endif
    socket_close(tx.h, false);
    socket_close(rx.h, false);
  }

  if (!ipv6_loopback_available())
    return;
  const bound_socket rx        = udp_bind(V6, ipv6_loopback());
  const bound_socket tx        = udp_bind(V6, ipv6_loopback());
  const datagram_extra granted = enable_extras(rx.h);
  CHECK(datagram_extra_has(granted, EXTRA_LOCAL | EXTRA_ECN));
  const datagram_receive r = round_trip(tx, rx, 1, ipv6_loopback(), buffer);
  REQUIRE(datagram_extra_has(r.present, EXTRA_LOCAL));
  CHECK(::memcmp(r.local.address, ipv6_loopback().address, 16) == 0);
  CHECK(r.interface_index != 0);
#if OSPRIM_OS_WINDOWS
  if (datagram_extra_has(r.present, EXTRA_ECN))
    CHECK(r.ecn == 1);
#else
  REQUIRE(datagram_extra_has(r.present, EXTRA_ECN));
  CHECK(r.ecn == 1);
#endif
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

/*****************************/
/* SEGMENTATION AND MERGING  */
/*****************************/

namespace
{
  /// @brief Sends `size` bytes (byte i holds i % 251) as one record cut
  /// into `segment` byte packets.
  status<datagram_send_result> send_segmented(
      const bound_socket& tx, const bound_socket& rx, std::vector<char>& payload,
      uint32_t size, uint16_t segment)
  {
    payload.resize(size);
    for (uint32_t i = 0; i < size; ++i)
      payload[i] = static_cast<char>(i % 251);
    const socket_buffer piece = {payload.data(), size};
    datagram_send record      = one_piece(rx.ep, piece);
    record.segment_size       = segment;
    size_t sent               = 99;
    const auto r              = socket_send_datagrams(tx.h, &record, 1, sent);
    CHECK(sent == (r.ok() ? 1u : 0u));
    return r;
  }

  /// @brief Receives until `bytes` bytes arrived in at most `max` datagrams,
  /// or two seconds passed. @return The number of datagrams received
  size_t receive_bytes(
      socket_handle s, std::vector<std::vector<char>>& buffers,
      std::vector<datagram_receive>& records, size_t max, uint32_t bytes)
  {
    buffers.assign(max, std::vector<char>(SOCKET_MERGED_MAX));
    records.assign(max, datagram_receive{});
    for (size_t i = 0; i < max; ++i)
      records[i] = {buffers[i].data(), SOCKET_MERGED_MAX, 0, {}, false};
    using clock    = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::seconds(2);
    size_t got     = 0;
    uint32_t total = 0;
    while (got < max && total < bytes && clock::now() < end)
    {
      size_t n     = 0;
      const auto r = socket_receive_datagrams(s, records.data() + got, max - got, n);
      REQUIRE(r.ok());
      for (size_t i = got; i < got + n; ++i)
        total += records[i].size;
      got += n;
      if (n == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return got;
  }

  /// @brief True if the received datagrams, in order, hold the payload.
  bool same_bytes(
      const std::vector<datagram_receive>& records, size_t count,
      const std::vector<char>& payload)
  {
    std::string joined;
    for (size_t i = 0; i < count; ++i)
      joined.append(static_cast<const char*>(records[i].buffer), records[i].size);
    return joined == std::string(payload.begin(), payload.end());
  }
} // namespace

TEST_CASE("datagram segmentation: support query")
{
  session s;
  const bound_socket u = udp_bind(V4, ipv4(127, 0, 0, 1));
  socket_segmentation support{true, true};
  REQUIRE(socket_segmentation_support(u.h, support).ok());
#if OSPRIM_OS_APPLE
  CHECK_FALSE(support.send);
  CHECK_FALSE(support.receive);
#elif OSPRIM_OS_LINUX
  CHECK(support.send);
  CHECK(support.receive);
#else
  note(
      "segmentation support: send %d, receive %d", support.send ? 1 : 0,
      support.receive ? 1 : 0);
#endif
  socket_close(u.h, false);
}

TEST_CASE("datagram segmentation: one record becomes several packets")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));
  socket_segmentation support{};
  REQUIRE(socket_segmentation_support(tx.h, support).ok());

  std::vector<char> payload;
  const auto r = send_segmented(tx, rx, payload, 2500, 1000);
#if OSPRIM_OS_APPLE
  CHECK(r.result == datagram_send_result::DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE);
#else
  if (!support.send || !r.ok())
  {
    note(
        "segmented send: support %d, result %d, native code %d",
        support.send ? 1 : 0, static_cast<int>(r.result),
        static_cast<int>(r.native_code));
    CHECK(
        (r.ok()
         || r.result
                == datagram_send_result::DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE));
  }
  if (r.ok())
  {
    // Merging is off: the packets arrive one by one, the last one shorter
    std::vector<std::vector<char>> buffers;
    std::vector<datagram_receive> records;
    REQUIRE(receive_bytes(rx.h, buffers, records, 3, 2500) == 3);
    CHECK(records[0].size == 1000);
    CHECK(records[1].size == 1000);
    CHECK(records[2].size == 500);
    for (size_t i = 0; i < 3; ++i)
    {
      CAPTURE(i);
      CHECK(records[i].segment_size == 0);
      CHECK(records[i].from == tx.ep);
    }
    CHECK(same_bytes(records, 3, payload));
  }
#endif
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagram segmentation: merged receive")
{
  session s;
  const bound_socket rx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));
  const auto m          = socket_set_receive_merging(rx.h, true);
#if OSPRIM_OS_APPLE
  CHECK(m.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED);
#else
  #if OSPRIM_OS_LINUX
  REQUIRE(m.ok());
  #else
  if (!m.ok())
  {
    note(
        "merging refused: result %d, native code %d", static_cast<int>(m.result),
        static_cast<int>(m.native_code));
    CHECK(m.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED);
  }
  #endif
  std::vector<char> payload;
  const auto r = send_segmented(tx, rx, payload, 2500, 1000);
  if (r.ok())
  {
    std::vector<std::vector<char>> buffers;
    std::vector<datagram_receive> records;
    const size_t got = receive_bytes(rx.h, buffers, records, 3, 2500);
    REQUIRE(got >= 1);
    CHECK(same_bytes(records, got, payload));
  #if OSPRIM_OS_LINUX
    // Loopback hands the segmented packet to the merging socket whole
    REQUIRE(got == 1);
    CHECK(records[0].size == 2500);
    CHECK(records[0].segment_size == 1000);
    CHECK_FALSE(records[0].truncated);
  #else
    note(
        "merged receive: %zu datagrams, first size %u, segment size %u", got,
        static_cast<unsigned>(records[0].size),
        static_cast<unsigned>(records[0].segment_size));
  #endif
  }
  else
    note(
        "segmented send for merging: result %d, native code %d",
        static_cast<int>(r.result), static_cast<int>(r.native_code));
  if (m.ok())
    CHECK(socket_set_receive_merging(rx.h, false).ok());
#endif
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

/*****************************/
/* MULTICAST                 */
/*****************************/

namespace
{
  /// @brief ff15::77 (site-local scope, transient): an IPv6 group.
  ip_endpoint ipv6_group()
  {
    ip_endpoint e{};
    e.address[0]  = 0xff;
    e.address[1]  = 0x15;
    e.address[15] = 0x77;
    return e;
  }

  /// @brief Joins `group` on the default interface, sends one datagram to
  /// it from the same socket and waits for it to come back.
  /// @return The join's status; `*received` tells whether it came back
  status<socket_multicast_result> multicast_round_trip(
      socket_family family, const ip_endpoint& any, const ip_endpoint& group,
      bool* received)
  {
    *received            = false;
    const bound_socket u = udp_bind(family, any);
    const auto j         = socket_multicast_join(u.h, group, 0);
    if (j.ok())
    {
      CHECK(socket_set_multicast_hops(u.h, 1).ok());
      const char byte           = 'm';
      const socket_buffer piece = {&byte, 1};
      ip_endpoint to            = group;
      to.port                   = u.ep.port;
      const datagram_send r     = one_piece(to, piece);
      size_t sent               = 0;
      const auto st             = socket_send_datagrams(u.h, &r, 1, sent);
      if (st.ok())
      {
        char buffer[4]        = {};
        datagram_receive back = {buffer, sizeof(buffer), 0, {}, false};
        *received =
            receive_until(u.h, &back, 1) == 1 && back.size == 1 && buffer[0] == 'm';
      }
      else
        note(
            "multicast send refused: result %d, native code %d",
            static_cast<int>(st.result), st.native_code);
      CHECK(socket_multicast_leave(u.h, group, 0).ok());
    }
    socket_close(u.h, false);
    return j;
  }
} // namespace

TEST_CASE("multicast: addresses that are not groups, or of the wrong family")
{
  session s;
  const bound_socket u = udp_bind(V4, ipv4(0, 0, 0, 0));
  CHECK(
      socket_multicast_join(u.h, ipv4(127, 0, 0, 1), 0).result
      == socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY);
  CHECK(
      socket_multicast_join(u.h, ipv6_group(), 0).result
      == socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY);
  socket_close(u.h, false);

  socket_handle h{};
  if (open_socket(DATAGRAM, V6, h).ok())
  {
    CHECK(
        socket_multicast_join(h, ipv4(239, 255, 77, 1), 0).result
        == socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY);
    CHECK(
        socket_multicast_join(h, ipv6_loopback(), 0).result
        == socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY);
    socket_close(h, false);
  }
}

TEST_CASE("multicast: interface and hops")
{
  session s;
  for (const socket_family family : {DUAL, V6, V4})
  {
    CAPTURE(static_cast<int>(family));
    socket_handle h{};
    if (!open_socket(DATAGRAM, family, h).ok())
      continue; // IPv6 unsupported: reported by the open test
    const auto i = socket_set_multicast_interface(h, 0);
    if (!i.ok())
      note(
          "multicast interface 0 refused: result %d, native code %d",
          static_cast<int>(i.result), i.native_code);
    CHECK(i.ok());
    const auto hops = socket_set_multicast_hops(h, 3);
    if (!hops.ok())
      note(
          "multicast hops refused: result %d, native code %d",
          static_cast<int>(hops.result), hops.native_code);
    REQUIRE(hops.ok());
    if (family == V4)
      CHECK(raw_option(h, IPPROTO_IP, IP_MULTICAST_TTL) == 3);
    else
      CHECK(raw_option(h, IPPROTO_IPV6, IPV6_MULTICAST_HOPS) == 3);
    CHECK(socket_set_multicast_hops(h, 0).ok());
    CHECK(socket_set_multicast_hops(h, 255).ok());
    socket_close(h, false);
  }
}

TEST_CASE("multicast: join, receive, leave")
{
  session s;
  const ip_endpoint group = ipv4(239, 255, 77, 2);
  bool received           = false;
  const auto j = multicast_round_trip(V4, ipv4(0, 0, 0, 0), group, &received);
#if OSPRIM_OS_LINUX
  REQUIRE(j.ok());
  CHECK(received);
#else
  if (!j.ok() || !received)
    note(
        "IPv4 multicast on the default interface: join result %d, native code %d, "
        "received %d",
        static_cast<int>(j.result), j.native_code, received ? 1 : 0);
#endif

  // Joining twice and leaving a group not joined are refused
  const bound_socket u = udp_bind(V4, ipv4(0, 0, 0, 0));
  if (socket_multicast_join(u.h, group, 0).ok())
  {
    const auto twice = socket_multicast_join(u.h, group, 0);
    CHECK(twice.result == socket_multicast_result::SOCKET_MULTICAST_SYSTEM_ERROR);
    CHECK(socket_multicast_leave(u.h, group, 0).ok());
    const auto again = socket_multicast_leave(u.h, group, 0);
    CHECK(again.result == socket_multicast_result::SOCKET_MULTICAST_SYSTEM_ERROR);
  }

  // An interface index no machine has
  const auto none = socket_multicast_join(u.h, group, 0x7fffffff);
#if OSPRIM_OS_LINUX
  CHECK(none.result == socket_multicast_result::SOCKET_MULTICAST_NO_INTERFACE);
#else
  note(
      "join on a missing interface: result %d, native code %d",
      static_cast<int>(none.result), none.native_code);
  CHECK_FALSE(none.ok());
#endif
  socket_close(u.h, false);
}

TEST_CASE("multicast: dual-stack and IPv6 sockets")
{
  session s;
  socket_handle probe{};
  if (!open_socket(DATAGRAM, DUAL, probe).ok())
    return; // IPv6 unsupported: reported by the open test
  socket_close(probe, false);

  // An IPv4 group on a dual-stack socket
  bool received = false;
  const auto j =
      multicast_round_trip(DUAL, ipv6_any(), ipv4(239, 255, 77, 3), &received);
#if OSPRIM_OS_LINUX
  REQUIRE(j.ok());
  CHECK(received);
#elif OSPRIM_OS_APPLE
  CHECK(j.result == socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY);
  CHECK(j.native_code == 0); // refused before any system call
#else
  if (!j.ok() || !received)
    note(
        "IPv4 group on a dual-stack socket: join result %d, native code %d, "
        "received %d",
        static_cast<int>(j.result), j.native_code, received ? 1 : 0);
#endif

  // An IPv6 group (CI machines may have no IPv6 route: only noted)
  const auto j6 = multicast_round_trip(V6, ipv6_any(), ipv6_group(), &received);
  if (!j6.ok() || !received)
    note(
        "IPv6 multicast on the default interface: join result %d, native code %d, "
        "received %d",
        static_cast<int>(j6.result), j6.native_code, received ? 1 : 0);
}

/*****************************/
/* CONNECTIONS AND STREAMS   */
/*****************************/

namespace
{
  using steady = std::chrono::steady_clock;

  /// @brief A listening TCP socket on `address` (port 0), and its endpoint.
  bound_socket tcp_listen(socket_family family, const ip_endpoint& address)
  {
    bound_socket l;
    REQUIRE(open_socket(STREAM, family, l.h).ok());
    REQUIRE(socket_bind(l.h, address).ok());
    REQUIRE(socket_local_endpoint(l.h, l.ep).ok());
    REQUIRE(socket_listen(l.h, 16).ok());
    return l;
  }

  /// @brief Connects `h` to `to`, asking until done or `seconds` passed
  /// (Windows retries a refused loopback connect for about two seconds).
  status<socket_connect_result> connect_until(
      socket_handle h, const ip_endpoint& to, int seconds = 10)
  {
    auto c         = socket_connect(h, to);
    const auto end = steady::now() + std::chrono::seconds(seconds);
    while (c.result == socket_connect_result::SOCKET_CONNECT_IN_PROGRESS
           && steady::now() < end)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      c = socket_connect_check(h);
    }
    return c;
  }

  /// @brief Accepts one connection, asking for up to two seconds.
  status<socket_accept_result> accept_until(
      socket_handle listener, socket_handle& out, ip_endpoint& peer)
  {
    auto a         = socket_accept(listener, out, peer);
    const auto end = steady::now() + std::chrono::seconds(2);
    while ((a.result == socket_accept_result::SOCKET_ACCEPT_WOULD_BLOCK
            || a.result == socket_accept_result::SOCKET_ACCEPT_ABORTED)
           && steady::now() < end)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      a = socket_accept(listener, out, peer);
    }
    return a;
  }

  /// @brief A connected pair over `listen_on` / `connect_to`.
  struct tcp_pair
  {
    socket_handle client{};
    socket_handle server{};
    ip_endpoint client_ep{};
    ip_endpoint peer_seen{};
  };

  tcp_pair tcp_connect(
      socket_family listen_family, const ip_endpoint& listen_on,
      socket_family client_family, const ip_endpoint& connect_ip)
  {
    tcp_pair p;
    const bound_socket l = tcp_listen(listen_family, listen_on);
    REQUIRE(open_socket(STREAM, client_family, p.client).ok());
    ip_endpoint to = connect_ip;
    to.port        = l.ep.port;
    const auto c   = connect_until(p.client, to);
    if (!c.ok())
      note(
          "connect failed: result %d, native code %d", static_cast<int>(c.result),
          c.native_code);
    REQUIRE(c.ok());
    REQUIRE(accept_until(l.h, p.server, p.peer_seen).ok());
    REQUIRE(socket_local_endpoint(p.client, p.client_ep).ok());
    socket_close(l.h, false);
    return p;
  }

  /// @brief Receives until `want` bytes arrived, the stream ended or two
  /// seconds passed. @return The bytes received
  std::string receive_stream_until(socket_handle h, size_t want)
  {
    std::string got;
    const auto end = steady::now() + std::chrono::seconds(2);
    while (got.size() < want && steady::now() < end)
    {
      char a[3];
      char b[64];
      const socket_mutable_buffer pieces[2] = {{a, sizeof(a)}, {b, sizeof(b)}};
      size_t n                              = 0;
      const auto r                          = socket_receive_stream(h, pieces, 2, n);
      if (r.result == stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      REQUIRE(r.ok());
      if (n == 0)
        break; // end of the stream
      got.append(a, n < sizeof(a) ? n : sizeof(a));
      if (n > sizeof(a))
        got.append(b, n - sizeof(a));
    }
    return got;
  }
} // namespace

TEST_CASE("streams: connect, accept, gather and scatter, shutdown")
{
  session s;
  tcp_pair p = tcp_connect(V4, ipv4(127, 0, 0, 1), V4, ipv4(127, 0, 0, 1));
  CHECK(p.peer_seen == p.client_ep);

  // Nothing waiting yet
  {
    char byte                         = 0;
    const socket_mutable_buffer piece = {&byte, 1};
    size_t n                          = 99;
    CHECK(
        socket_receive_stream(p.server, &piece, 1, n).result
        == stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK);
    CHECK(n == 0);
  }

  // Client to server, gathered from two pieces, scattered into two
  const socket_buffer pieces[2] = {{"hello", 5}, {" world", 6}};
  size_t sent                   = 0;
  REQUIRE(socket_send_stream(p.client, pieces, 2, sent).ok());
  CHECK(sent == 11);
  CHECK(receive_stream_until(p.server, 11) == "hello world");

  // The client's sending side ends: the server reads the end of the stream
  REQUIRE(socket_shutdown(p.client, socket_direction::SOCKET_DIRECTION_SEND).ok());
  CHECK(receive_stream_until(p.server, 1).empty());

  // The other direction still works
  const socket_buffer reply = {"bye", 3};
  REQUIRE(socket_send_stream(p.server, &reply, 1, sent).ok());
  CHECK(sent == 3);
  CHECK(receive_stream_until(p.client, 3) == "bye");

  socket_close(p.server, false);
  socket_close(p.client, false);
}

TEST_CASE("streams: nothing to accept, refused connect, not connected")
{
  session s;
  const bound_socket l = tcp_listen(V4, ipv4(127, 0, 0, 1));
  socket_handle out{};
  ip_endpoint peer{};
  CHECK(
      socket_accept(l.h, out, peer).result
      == socket_accept_result::SOCKET_ACCEPT_WOULD_BLOCK);
  socket_close(l.h, false);

  // A port nobody holds refuses connections (a port bound without
  // listening does not do: macOS drops the connection request silently)
  socket_handle holder{};
  REQUIRE(open_socket(STREAM, V4, holder).ok());
  REQUIRE(socket_bind(holder, ipv4(127, 0, 0, 1)).ok());
  ip_endpoint closed{};
  REQUIRE(socket_local_endpoint(holder, closed).ok());
  CHECK(
      socket_shutdown(holder, socket_direction::SOCKET_DIRECTION_BOTH).result
      == socket_shutdown_result::SOCKET_SHUTDOWN_NOT_CONNECTED);
  socket_close(holder, false);

  socket_handle c{};
  REQUIRE(open_socket(STREAM, V4, c).ok());
  const auto r = connect_until(c, closed);
  if (r.result != socket_connect_result::SOCKET_CONNECT_REFUSED)
    note(
        "connect to a closed port: result %d, native code %d",
        static_cast<int>(r.result), r.native_code);
  CHECK(r.result == socket_connect_result::SOCKET_CONNECT_REFUSED);
  socket_close(c, false);

  // An address of the other family
  REQUIRE(open_socket(STREAM, V4, c).ok());
  CHECK(
      socket_connect(c, ipv6_loopback(1)).result
      == socket_connect_result::SOCKET_CONNECT_WRONG_FAMILY);
  socket_close(c, false);
}

TEST_CASE("streams: a reset connection")
{
  session s;
  tcp_pair p = tcp_connect(V4, ipv4(127, 0, 0, 1), V4, ipv4(127, 0, 0, 1));
  socket_close(p.server, true); // abort: the client gets a reset
  stream_receive_result last = stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK;
  const auto end             = steady::now() + std::chrono::seconds(2);
  while (last == stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK
         && steady::now() < end)
  {
    char byte                         = 0;
    const socket_mutable_buffer piece = {&byte, 1};
    size_t n                          = 0;
    last = socket_receive_stream(p.client, &piece, 1, n).result;
    if (last == stream_receive_result::STREAM_RECEIVE_WOULD_BLOCK)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(last == stream_receive_result::STREAM_RECEIVE_CONNECTION_RESET);
  socket_close(p.client, false);
}

TEST_CASE("streams: IPv4 client on a dual-stack listener")
{
  session s;
  socket_handle probe{};
  if (!open_socket(STREAM, DUAL, probe).ok())
    return; // IPv6 unsupported: reported by the open test
  socket_close(probe, false);
  tcp_pair p = tcp_connect(DUAL, ipv6_any(), V4, ipv4(127, 0, 0, 1));
  CHECK(is_ipv4_loopback(p.peer_seen));
  CHECK(p.peer_seen == p.client_ep);
  const socket_buffer piece = {"x", 1};
  size_t sent               = 0;
  REQUIRE(socket_send_stream(p.client, &piece, 1, sent).ok());
  CHECK(receive_stream_until(p.server, 1) == "x");
  socket_close(p.server, false);
  socket_close(p.client, false);
}

TEST_CASE("datagrams: connected UDP sockets")
{
  session s;
  const bound_socket rx    = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket tx    = udp_bind(V4, ipv4(127, 0, 0, 1));
  const bound_socket other = udp_bind(V4, ipv4(127, 0, 0, 1));
  REQUIRE(socket_connect(tx.h, rx.ep).ok());
  ip_endpoint remote{};
  REQUIRE(socket_remote_endpoint(tx.h, remote).ok());
  CHECK(remote == rx.ep);

  // An all-zero destination sends to the connected peer
  const char byte           = 'c';
  const socket_buffer piece = {&byte, 1};
  const datagram_send to_peer{ip_endpoint{}, &piece, 1};
  size_t sent = 0;
  REQUIRE(socket_send_datagrams(tx.h, &to_peer, 1, sent).ok());
  char buffer[4]     = {};
  datagram_receive r = {buffer, sizeof(buffer), 0, {}, false};
  REQUIRE(receive_until(rx.h, &r, 1) == 1);
  CHECK(r.from == tx.ep);
  CHECK(buffer[0] == 'c');

  // Only the peer's datagrams arrive on a connected socket
  const datagram_send stranger = one_piece(tx.ep, piece);
  REQUIRE(socket_send_datagrams(other.h, &stranger, 1, sent).ok());
  const datagram_send reply = one_piece(tx.ep, piece);
  REQUIRE(socket_send_datagrams(rx.h, &reply, 1, sent).ok());
  REQUIRE(receive_until(tx.h, &r, 1) == 1);
  CHECK(r.from == rx.ep);
  size_t n = 99;
  REQUIRE(socket_receive_datagrams(tx.h, &r, 1, n).ok());
  CHECK(n == 0);

  // A socket that is not connected refuses an all-zero destination
  CHECK_FALSE(socket_send_datagrams(other.h, &to_peer, 1, sent).ok());
  CHECK(sent == 0);

  socket_close(other.h, false);
  socket_close(tx.h, false);
  socket_close(rx.h, false);
}

TEST_CASE("datagrams: a connected UDP socket hears that its peer's port is closed")
{
  session s;
  ip_endpoint closed{};
  {
    const bound_socket gone = udp_bind(V4, ipv4(127, 0, 0, 1));
    closed                  = gone.ep;
    socket_close(gone.h, false);
  }
  const bound_socket tx = udp_bind(V4, ipv4(127, 0, 0, 1));
  REQUIRE(socket_connect(tx.h, closed).ok());
  const char byte           = 'p';
  const socket_buffer piece = {&byte, 1};
  const datagram_send to_peer{ip_endpoint{}, &piece, 1};
  size_t sent = 0;
  REQUIRE(socket_send_datagrams(tx.h, &to_peer, 1, sent).ok());

  datagram_receive_result last = datagram_receive_result::DATAGRAM_RECEIVE_OK;
  const auto end               = steady::now() + std::chrono::seconds(2);
  while (steady::now() < end)
  {
    char buffer[4]     = {};
    datagram_receive r = {buffer, sizeof(buffer), 0, {}, false};
    size_t n           = 0;
    const auto st      = socket_receive_datagrams(tx.h, &r, 1, n);
    last               = st.result;
    if (!st.ok())
    {
      if (st.result != datagram_receive_result::DATAGRAM_RECEIVE_REFUSED)
        note(
            "receive after the peer's port closed: result %d, native code %d",
            static_cast<int>(st.result), st.native_code);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(last == datagram_receive_result::DATAGRAM_RECEIVE_REFUSED);

  // Reported once: the socket keeps working
  size_t n           = 99;
  char buffer[4]     = {};
  datagram_receive r = {buffer, sizeof(buffer), 0, {}, false};
  CHECK(socket_receive_datagrams(tx.h, &r, 1, n).ok());
  CHECK(n == 0);
  socket_close(tx.h, false);
}

/*****************************/
/* TRAFFIC CLASS             */
/*****************************/

namespace
{
  constexpr traffic_class CLASS_VIDEO = traffic_class::TRAFFIC_CLASS_VIDEO;

  /// @brief [2001:db8::1]:9, a documentation address.
  ip_endpoint test_net_v6()
  {
    ip_endpoint e = ipv6_loopback(9);
    e.address[0]  = 0x20;
    e.address[1]  = 0x01;
    e.address[2]  = 0x0d;
    e.address[3]  = 0xb8;
    return e;
  }

#if !OSPRIM_OS_WINDOWS
  /// @brief The traffic class byte of one datagram received on `rx`, read
  /// from the OS control message (osprim only reports its ECN bits); -1 if
  /// nothing came within two seconds or no byte was reported.
  /// @pre `rx` receives the ECN extra
  int receive_class_byte(socket_handle rx)
  {
    using clock    = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::seconds(2);
    while (clock::now() < end)
    {
      unsigned char data[16];
      alignas(cmsghdr) unsigned char control[256];
      iovec piece{data, sizeof(data)};
      msghdr m{};
      m.msg_iov        = &piece;
      m.msg_iovlen     = 1;
      m.msg_control    = control;
      m.msg_controllen = sizeof(control);
      if (::recvmsg(rx.native, &m, MSG_DONTWAIT) < 0)
      {
        REQUIRE((errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      for (cmsghdr* c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c))
      {
        // Linux names the IPv4 message IP_TOS, Apple IP_RECVTOS (one byte)
        if (c->cmsg_level == IPPROTO_IP
            && (c->cmsg_type == IP_TOS || c->cmsg_type == IP_RECVTOS))
          return CMSG_DATA(c)[0];
        if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS)
        {
          int value = 0;
          ::memcpy(&value, CMSG_DATA(c), sizeof(value));
          return value;
        }
      }
      return -1;
    }
    return -1;
  }

  /// @brief Sends one byte from `tx` to `to` with `ecn`.
  void send_with_ecn(socket_handle tx, const ip_endpoint& to, uint8_t ecn)
  {
    const char byte           = 'c';
    const socket_buffer piece = {&byte, 1};
    datagram_send record      = one_piece(to, piece);
    record.ecn                = ecn;
    size_t sent               = 0;
    REQUIRE(socket_send_datagrams(tx, &record, 1, sent).ok());
    REQUIRE(sent == 1);
  }
#endif
} // namespace

TEST_CASE("socket: traffic class set and cleared")
{
  session s;
  for (const socket_family family : {DUAL, V6, V4})
  {
    for (const socket_kind kind : {DATAGRAM, STREAM})
    {
      CAPTURE(static_cast<int>(family));
      CAPTURE(static_cast<int>(kind));
      socket_handle h{};
      if (!open_socket(kind, family, h).ok())
        continue; // IPv6 unsupported: reported by the open test
      // Windows: an unconnected UDP socket names its destination, which
      // must be routed through a real interface (qWAVE refuses loopback
      // with ERROR_NOT_FOUND). Documentation addresses: nothing is sent
      const ip_endpoint to = family == V6 ? test_net_v6() : ipv4(192, 0, 2, 1, 9);
      const ip_endpoint* destination =
          OSPRIM_OS_WINDOWS && kind == DATAGRAM ? &to : nullptr;
      uint32_t flow = 7;
      const auto r  = socket_set_traffic_class(h, CLASS_VIDEO, destination, flow);
      if (OSPRIM_OS_WINDOWS && !r.ok())
      {
        // Refused by design: no qWAVE (Windows Server without the
        // feature), TCP before connecting, dual-stack sockets with an IPv4
        // peer; IPv6 without an IPv6 route (CI runners)
        note(
            "qWAVE refused: family %d kind %d, result %d, native code %d",
            static_cast<int>(family), static_cast<int>(kind),
            static_cast<int>(r.result), r.native_code);
        CHECK(flow == 0);
        // An IPv4 socket with an IPv4 destination must work wherever
        // qWAVE exists
        if (family == V4 && kind == DATAGRAM)
          CHECK(r.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED);
        socket_close(h, false);
        continue;
      }
      REQUIRE(r.ok());
#if OSPRIM_OS_WINDOWS
      CHECK(flow != 0);
#elif OSPRIM_OS_APPLE
      CHECK(flow == 0);
      CHECK(raw_option(h, SOL_SOCKET, 0x1116 /* SO_NET_SERVICE_TYPE */) == 3);
#else
      CHECK(flow == 0);
      if (family != V4)
        CHECK(raw_option(h, IPPROTO_IPV6, IPV6_TCLASS) == 40 << 2);
      if (family != V6)
        CHECK(raw_option(h, IPPROTO_IP, IP_TOS) == 40 << 2);
#endif
      socket_clear_traffic_class(h, flow);
      uint32_t none = 7;
      CHECK(socket_set_traffic_class(
                h, traffic_class::TRAFFIC_CLASS_BEST_EFFORT, destination, none)
                .ok());
      socket_clear_traffic_class(h, none);
      socket_close(h, false);
    }
  }
}

#if OSPRIM_OS_WINDOWS
TEST_CASE("socket: traffic class on a connected UDP socket (Windows)")
{
  session s;
  socket_handle h{};
  REQUIRE(open_socket(DATAGRAM, V4, h).ok());
  REQUIRE(socket_connect(h, ipv4(192, 0, 2, 1, 9)).ok());
  uint32_t flow = 0;
  const auto r  = socket_set_traffic_class(h, CLASS_VIDEO, nullptr, flow);
  if (r.result == socket_option_result::SOCKET_OPTION_UNSUPPORTED)
    note("no qWAVE");
  else
  {
    CHECK(r.ok());
    CHECK(flow != 0);
  }
  socket_clear_traffic_class(h, flow);
  socket_close(h, false);
}
#endif

#if !OSPRIM_OS_WINDOWS
TEST_CASE("socket: traffic class kept by datagrams sent with ECN")
{
  session s;
  struct path
  {
    socket_family tx_family;
    socket_family rx_family;
  };
  // Apple: dual-stack sockets only take IPv6-level control messages (not
  // covered)
  const path paths[] = {
      {V4, V4},
      {V6, V6},
  #if !OSPRIM_OS_APPLE
      {DUAL, V4},
  #endif
  };
  for (const path& p : paths)
  {
    CAPTURE(static_cast<int>(p.tx_family));
    if (p.rx_family == V6 && !ipv6_loopback_available())
      continue;
    const ip_endpoint address =
        p.rx_family == V6 ? ipv6_loopback() : ipv4(127, 0, 0, 1);
    const bound_socket rx = udp_bind(p.rx_family, address);
    datagram_extra granted{};
    REQUIRE(socket_set_receive_extras(rx.h, EXTRA_ECN, granted).ok());
    socket_handle tx{};
    REQUIRE(open_socket(DATAGRAM, p.tx_family, tx).ok());
    uint32_t flow = 0;
    REQUIRE(socket_set_traffic_class(tx, CLASS_VIDEO, nullptr, flow).ok());

    send_with_ecn(tx, rx.ep, 0);
    const int plain = receive_class_byte(rx.h);
    send_with_ecn(tx, rx.ep, 1);
    const int marked = receive_class_byte(rx.h);
    note(
        "traffic class on loopback (tx family %d): 0x%02x without ECN, 0x%02x with "
        "ECT(1)",
        static_cast<int>(p.tx_family), plain, marked);
    REQUIRE(plain >= 0);
    REQUIRE(marked >= 0);
    CHECK((marked & 3) == 1);
  #if OSPRIM_OS_APPLE
    // The DSCP Apple writes for a service type is its own choice, and
    // loopback may not carry it: only check that ECN does not erase it
    if ((plain & 0xfc) == 0)
      note("Apple: no DSCP visible on loopback for the video service type");
    CHECK((marked & 0xfc) == (plain & 0xfc));
  #else
    CHECK(plain == 40 << 2);
    CHECK((marked & 0xfc) == 40 << 2);
  #endif
    socket_close(tx, false);
    socket_close(rx.h, false);
  }
}
#endif
