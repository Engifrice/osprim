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

#include <initializer_list>
#include <type_traits>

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
