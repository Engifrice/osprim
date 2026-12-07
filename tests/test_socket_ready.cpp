/*****************************************************************/ /**
 * @file   test_socket_ready.cpp
 * @brief  Readiness queues: availability, readable and writable events,
 * timeouts, wakes, TCP connect, accept and hang-up, watch and unwatch
 * errors. Loopback IPv4 only.
 *********************************************************************/
#include "support.hpp"

#include <osprim/socket.hpp>
#include <osprim/socket_ready.hpp>

#include <doctest/doctest.h>

#include <chrono>
#include <thread>

using namespace osprim;
using namespace osprim_test;

namespace
{
  constexpr socket_readiness READ   = socket_readiness::SOCKET_READINESS_READ;
  constexpr socket_readiness WRITE  = socket_readiness::SOCKET_READINESS_WRITE;
  constexpr socket_readiness HANGUP = socket_readiness::SOCKET_READINESS_HANGUP;

  constexpr int64_t MS = 1000000;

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

  /// @brief The bits each user (below 32) has shown so far: events are
  /// edges, so one collected while waiting for another user must be kept.
  struct seen_bits
  {
    socket_readiness by_user[32] = {};
  };

  /// @brief Collects events until `user` has shown every bit of `bits`
  /// (counting earlier events), or two seconds passed. @return The bits
  /// `user` showed; they are forgotten afterwards
  socket_readiness wait_for(
      socket_ready_queue& q, seen_bits& seen, uint64_t user, socket_readiness bits)
  {
    REQUIRE(user < 32);
    const awake_instant end = awake_now().after(2000 * MS);
    while (!socket_readiness_has(seen.by_user[user], bits) && awake_now() < end)
    {
      socket_ready_event events[8];
      size_t n     = 0;
      const auto r = socket_ready_queue_wait(q, events, 8, end, n);
      REQUIRE(r.result != socket_ready_wait_result::SOCKET_READY_WAIT_SYSTEM_ERROR);
      for (size_t i = 0; i < n; ++i)
      {
        REQUIRE(events[i].user < 32);
        seen.by_user[events[i].user] |= events[i].ready;
      }
    }
    const socket_readiness got = seen.by_user[user];
    seen.by_user[user]         = socket_readiness::SOCKET_READINESS_NONE;
    return got;
  }

  /// @brief Collects what is ready now, until nothing is.
  void drain(socket_ready_queue& q)
  {
    for (int round = 0; round < 100; ++round)
    {
      socket_ready_event events[8];
      size_t n = 0;
      (void)socket_ready_queue_wait(q, events, 8, awake_now(), n);
      if (n == 0)
        return;
    }
  }

  /// @brief Waits until `deadline`, failing on any event; early returns
  /// (OK with no event) wait again. @return The last result
  socket_ready_wait_result wait_quiet(socket_ready_queue& q, awake_instant deadline)
  {
    for (;;)
    {
      socket_ready_event events[8];
      size_t n     = 0;
      const auto r = socket_ready_queue_wait(q, events, 8, deadline, n);
      CHECK(n == 0);
      if (r.result != socket_ready_wait_result::SOCKET_READY_WAIT_OK || n != 0)
        return r.result;
    }
  }
} // namespace

TEST_CASE("socket ready queue: available where the OS has one")
{
  session s;
  socket_ready_queue q;
  const auto c = socket_ready_queue_create(q);
  if constexpr (!SOCKET_READY_QUEUE_AVAILABLE)
  {
    CHECK(
        c.result
        == socket_ready_queue_create_result::SOCKET_READY_QUEUE_CREATE_UNSUPPORTED);
    CHECK(c.native_code == 0);
  }
  else
  {
    REQUIRE(c.ok());
    socket_ready_queue_destroy(q);
  }
}

TEST_CASE("socket ready queue: writable, readable, timeout")
{
  if constexpr (!SOCKET_READY_QUEUE_AVAILABLE)
    return;
  session s;
  socket_ready_queue q;
  REQUIRE(socket_ready_queue_create(q).ok());
  const bound rx = bind_loopback(socket_kind::SOCKET_KIND_DATAGRAM);
  const bound tx = bind_loopback(socket_kind::SOCKET_KIND_DATAGRAM);
  const socket_ready_watch w{rx.h, 7};
  size_t watched = 0;
  REQUIRE(socket_ready_queue_watch(q, &w, 1, watched).ok());
  CHECK(watched == 1);

  // Watching reports the current state once: room to send
  seen_bits seen;
  CHECK(socket_readiness_has(wait_for(q, seen, 7, WRITE), WRITE));
  drain(q);

  // Nothing happens: a timeout, never before the deadline
  const awake_instant deadline = awake_now().after(20 * MS);
  CHECK(
      wait_quiet(q, deadline)
      == socket_ready_wait_result::SOCKET_READY_WAIT_TIMED_OUT);
  CHECK(awake_now() >= deadline);

  // A datagram arrives: readable
  const char byte           = 'r';
  const socket_buffer piece = {&byte, 1};
  const datagram_send d{rx.ep, &piece, 1};
  size_t sent = 0;
  REQUIRE(socket_send_datagrams(tx.h, &d, 1, sent).ok());
  CHECK(socket_readiness_has(wait_for(q, seen, 7, READ), READ));

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  socket_ready_queue_destroy(q);
}

TEST_CASE("socket ready queue: wakes")
{
  if constexpr (!SOCKET_READY_QUEUE_AVAILABLE)
    return;
  session s;
  socket_ready_queue q;
  REQUIRE(socket_ready_queue_create(q).ok());
  socket_ready_event events[4];
  size_t n = 99;

  // A wake sent before the wait makes it return at once
  socket_ready_queue_wake(q);
  CHECK(socket_ready_queue_wait(q, events, 4, awake_instant::forever(), n).ok());
  CHECK(n == 0);

  // Two wakes make one early return: nothing is pending afterwards
  socket_ready_queue_wake(q);
  socket_ready_queue_wake(q);
  CHECK(socket_ready_queue_wait(q, events, 4, awake_instant::forever(), n).ok());
  CHECK(
      socket_ready_queue_wait(q, events, 4, awake_now(), n).result
      == socket_ready_wait_result::SOCKET_READY_WAIT_TIMED_OUT);

  // From another thread, while the owner waits
  std::thread waker(
      [&q]
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        socket_ready_queue_wake(q);
      });
  CHECK(socket_ready_queue_wait(q, events, 4, awake_instant::forever(), n).ok());
  waker.join();
  socket_ready_queue_destroy(q);
}

TEST_CASE("socket ready queue: TCP accept, connect and hang-up")
{
  if constexpr (!SOCKET_READY_QUEUE_AVAILABLE)
    return;
  session s;
  socket_ready_queue q;
  REQUIRE(socket_ready_queue_create(q).ok());
  const bound listener = bind_loopback(socket_kind::SOCKET_KIND_STREAM);
  REQUIRE(socket_listen(listener.h, 4).ok());
  const socket_ready_watch lw{listener.h, 1};
  size_t watched = 0;
  REQUIRE(socket_ready_queue_watch(q, &lw, 1, watched).ok());

  socket_handle client{};
  const socket_desc desc{
      socket_kind::SOCKET_KIND_STREAM, socket_family::SOCKET_FAMILY_IPV4_ONLY,
      false};
  REQUIRE(socket_open(desc, client).ok());
  const auto c = socket_connect(client, listener.ep);
  REQUIRE((c.ok() || c.result == socket_connect_result::SOCKET_CONNECT_IN_PROGRESS));
  // Watched once the connect started (an unconnected TCP socket reports
  // a hang-up on Linux)
  const socket_ready_watch cw{client, 2};
  REQUIRE(socket_ready_queue_watch(q, &cw, 1, watched).ok());

  // The connect ends: writable
  seen_bits seen;
  CHECK(socket_readiness_has(wait_for(q, seen, 2, WRITE), WRITE));
  CHECK(socket_connect_check(client).ok());

  // The listener has a connection waiting: readable
  CHECK(socket_readiness_has(wait_for(q, seen, 1, READ), READ));
  socket_handle server{};
  ip_endpoint peer{};
  REQUIRE(socket_accept(listener.h, server, peer).ok());

  // The server closes: the client sees the hang-up and the end of the stream
  socket_close(server, false);
  CHECK(socket_readiness_has(wait_for(q, seen, 2, READ | HANGUP), READ | HANGUP));
  char byte                         = 0;
  const socket_mutable_buffer piece = {&byte, 1};
  size_t received                   = 99;
  CHECK(socket_receive_stream(client, &piece, 1, received).ok());
  CHECK(received == 0);

  socket_close(client, false);
  socket_close(listener.h, false);
  socket_ready_queue_destroy(q);
}

TEST_CASE("socket ready queue: watch and unwatch")
{
  if constexpr (!SOCKET_READY_QUEUE_AVAILABLE)
    return;
  session s;
  socket_ready_queue q;
  REQUIRE(socket_ready_queue_create(q).ok());
  const bound a = bind_loopback(socket_kind::SOCKET_KIND_DATAGRAM);
  const bound b = bind_loopback(socket_kind::SOCKET_KIND_DATAGRAM);
  const bound c = bind_loopback(socket_kind::SOCKET_KIND_DATAGRAM);

  // A batch
  const socket_ready_watch watches[3] = {{a.h, 10}, {b.h, 11}, {c.h, 12}};
  size_t watched                      = 0;
  REQUIRE(socket_ready_queue_watch(q, watches, 3, watched).ok());
  CHECK(watched == 3);

  // Watching again: Linux refuses, Apple replaces the user value
  const socket_ready_watch again{a.h, 20};
  const auto w = socket_ready_queue_watch(q, &again, 1, watched);
#if OSPRIM_OS_APPLE
  CHECK(w.ok());
  CHECK(watched == 1);
#else
  CHECK(w.result == socket_ready_watch_result::SOCKET_READY_WATCH_ALREADY_WATCHED);
  CHECK(watched == 0);
#endif

  const socket_handle all[3] = {a.h, b.h, c.h};
  size_t unwatched           = 0;
  REQUIRE(socket_ready_queue_unwatch(q, all, 3, unwatched).ok());
  CHECK(unwatched == 3);
  const auto u = socket_ready_queue_unwatch(q, all, 3, unwatched);
  CHECK(u.result == socket_ready_unwatch_result::SOCKET_READY_UNWATCH_NOT_WATCHED);
  CHECK(unwatched == 0);

  // An unwatched socket reports nothing
  drain(q);
  const char byte           = 'u';
  const socket_buffer piece = {&byte, 1};
  const datagram_send d{a.ep, &piece, 1};
  size_t sent = 0;
  REQUIRE(socket_send_datagrams(b.h, &d, 1, sent).ok());
  CHECK(
      wait_quiet(q, awake_now().after(50 * MS))
      == socket_ready_wait_result::SOCKET_READY_WAIT_TIMED_OUT);

  socket_close(c.h, false);
  socket_close(b.h, false);
  socket_close(a.h, false);
  socket_ready_queue_destroy(q);
}
