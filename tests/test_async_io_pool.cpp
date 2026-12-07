/*****************************************************************/ /**
 * @file   test_async_io_pool.cpp
 * @brief  Buffer pools: availability, multishot datagram receives (one
 * buffer each, sender and extras decoded, truncation), an empty pool, a
 * buffer given back at another address, pooled TCP receives (single-shot
 * and multishot, end of stream), cancellation and tracking. Loopback IPv4.
 *
 * Pools exist on Linux 6.0+ only: elsewhere creation must return
 * UNSUPPORTED without a system call; on older kernels the tests skip with
 * a note.
 *********************************************************************/
#include "internal.hpp"
#include "support.hpp"

#include <osprim/async_io.hpp>
#include <osprim/region.hpp>
#include <osprim/socket.hpp>

#include <doctest/doctest.h>

#include <string.h>

#include <new>
#include <vector>

using namespace osprim;
using namespace osprim_test;

namespace
{
  constexpr int64_t MS = 1'000'000;

  constexpr socket_kind DATAGRAM = socket_kind::SOCKET_KIND_DATAGRAM;
  constexpr socket_kind STREAM   = socket_kind::SOCKET_KIND_STREAM;

  /// @brief Room of each test buffer.
  constexpr uint32_t BUFFER_SIZE = 2048;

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

  /// @brief Ring memory aligned to region_granularity(), and its buffers
  /// (8-aligned).
  struct pool_memory
  {
    size_t ring_size = region_granularity();
    void* ring       = ::operator new(ring_size, std::align_val_t{ring_size});
    std::vector<uint64_t> words;

    explicit pool_memory(size_t buffers)
        : words(buffers * BUFFER_SIZE / 8)
    {
    }

    ~pool_memory() { ::operator delete(ring, std::align_val_t{ring_size}); }

    pool_memory(const pool_memory&)            = delete;
    pool_memory& operator=(const pool_memory&) = delete;

    unsigned char* buffer(size_t i) noexcept
    {
      return reinterpret_cast<unsigned char*>(words.data()) + i * BUFFER_SIZE;
    }
  };

  /// @brief Creates a pool of `entries` on `q`. @return false if pools
  /// are unavailable here (checked to be UNSUPPORTED)
  bool create_pool(
      async_io_queue& q, pool_memory& mem, uint32_t entries, async_io_pool& pool)
  {
    REQUIRE(entries * 16 <= mem.ring_size);
    async_io_pool_desc desc;
    desc.ring_memory = mem.ring;
    desc.entries     = entries;
    const auto s     = async_io_pool_create(q, desc, pool);
    if (s.result == async_io_pool_create_result::ASYNC_IO_POOL_CREATE_UNSUPPORTED)
    {
      if constexpr (ASYNC_IO_POOL_AVAILABLE)
        note("buffer pools unavailable here (kernel before 6.0)");
      else
        CHECK(s.native_kind == native_error_kind::NATIVE_ERROR_NONE);
      return false;
    }
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    return true;
  }

  /// @brief Gives buffer `index` of `mem` to the pool under id `index`.
  void provide(async_io_pool& pool, pool_memory& mem, size_t index)
  {
    const async_io_pool_buffer b{
        mem.buffer(index), BUFFER_SIZE, static_cast<uint16_t>(index)};
    async_io_pool_provide(pool, &b, 1);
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

  /// @brief Collects completions of `op` until its last (no `more`).
  std::vector<async_io_completion> collect_until_last(
      async_io_queue& q, const async_io_op_header& op)
  {
    std::vector<async_io_completion> done;
    for (;;)
    {
      const async_io_completion c = collect(q, 1)[0];
      REQUIRE(c.op == &op);
      done.push_back(c);
      if (!c.more)
        return done;
      REQUIRE(done.size() < 64);
    }
  }

  void send_to(
      socket_handle tx, const ip_endpoint& to, const void* data, uint32_t size)
  {
    const socket_buffer piece{data, size};
    datagram_send d{};
    d.to           = to;
    d.buffers      = &piece;
    d.buffer_count = 1;
    size_t sent    = 0;
    REQUIRE(socket_send_datagrams(tx, &d, 1, sent).ok());
    REQUIRE(sent == 1);
  }

  async_io_pool_datagram_receive_op datagram_receive_op(
      socket_handle s, async_io_pool& pool)
  {
    async_io_pool_datagram_receive_op r{};
    r.header.kind = async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL;
    r.socket      = s;
    r.pool        = &pool;
    return r;
  }
} // namespace

TEST_CASE("async_io pools: availability")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  pool_memory mem(1);
  async_io_pool pool{};
  if (create_pool(q, mem, 4, pool))
  {
    CHECK(ASYNC_IO_POOL_AVAILABLE);
    async_io_pool_destroy(pool);
  }
  async_io_queue_destroy(q);
}

TEST_CASE("async_io pools: multishot datagrams")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  pool_memory mem(4);
  async_io_pool pool{};
  if (!create_pool(q, mem, 8, pool))
  {
    async_io_queue_destroy(q);
    return;
  }
  for (size_t i = 0; i < 4; ++i)
    provide(pool, mem, i);
  const bound rx = bind_loopback(DATAGRAM);
  const bound tx = bind_loopback(DATAGRAM);
  attach(q, rx.h);
  datagram_extra granted = datagram_extra::DATAGRAM_EXTRA_NONE;
  (void)socket_set_receive_extras(
      rx.h, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS, granted);

  async_io_pool_datagram_receive_op r = datagram_receive_op(rx.h, pool);
  submit(q, {&r.header});
  // Three datagrams, the last larger than a buffer's payload room
  const uint32_t room = BUFFER_SIZE - ASYNC_IO_POOL_DATAGRAM_OVERHEAD;
  std::vector<unsigned char> big(room + 100, 0x5a);
  send_to(tx.h, rx.ep, "one", 3);
  send_to(tx.h, rx.ep, "three", 5);
  send_to(tx.h, rx.ep, big.data(), static_cast<uint32_t>(big.size()));

  const std::vector<async_io_completion> done = collect(q, 3);
  bool used[4]                                = {};
  for (size_t i = 0; i < 3; ++i)
  {
    const async_io_completion& c = done[i];
    INFO("completion " << i << ", native code " << c.result.native_code);
    REQUIRE(c.op == &r.header);
    REQUIRE(c.result.ok());
    CHECK(c.more);
    REQUIRE(c.buffer_id < 4);
    CHECK_FALSE(used[c.buffer_id]);
    used[c.buffer_id] = true;
    datagram_receive d{};
    const auto* payload = static_cast<const unsigned char*>(
        async_io_pool_datagram(mem.buffer(c.buffer_id), c.transferred, d));
    CHECK(payload == mem.buffer(c.buffer_id) + ASYNC_IO_POOL_DATAGRAM_OVERHEAD);
    CHECK(d.from.port == tx.ep.port);
    CHECK(::memcmp(d.from.address, tx.ep.address, 16) == 0);
    if (datagram_extra_has(granted, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS))
    {
      CHECK(datagram_extra_has(
          d.present, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS));
      CHECK(::memcmp(d.local.address, rx.ep.address, 16) == 0);
    }
    // Datagrams arrive in order on loopback
    if (i == 0)
    {
      CHECK(d.size == 3);
      CHECK_FALSE(d.truncated);
      CHECK(::memcmp(payload, "one", 3) == 0);
    }
    else if (i == 1)
    {
      CHECK(d.size == 5);
      CHECK_FALSE(d.truncated);
      CHECK(::memcmp(payload, "three", 5) == 0);
    }
    else
    {
      CHECK(d.size == room);
      CHECK(d.truncated);
      CHECK(payload[0] == 0x5a);
      CHECK(payload[room - 1] == 0x5a);
    }
    provide(pool, mem, c.buffer_id);
  }

  // Cancelling ends the operation: its last completion has no `more`
  async_io_queue_cancel(q, r.header);
  const std::vector<async_io_completion> last = collect_until_last(q, r.header);
  CHECK(last.back().result.result == async_io_result::ASYNC_IO_CANCELED);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  async_io_pool_destroy(pool);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io pools: empty pool, buffer given back elsewhere")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  pool_memory mem(3);
  async_io_pool pool{};
  if (!create_pool(q, mem, 2, pool))
  {
    async_io_queue_destroy(q);
    return;
  }
  provide(pool, mem, 0);
  provide(pool, mem, 1);
  const bound rx = bind_loopback(DATAGRAM);
  const bound tx = bind_loopback(DATAGRAM);
  attach(q, rx.h);

  // Two buffers, three datagrams: the operation stops with POOL_EMPTY
  async_io_pool_datagram_receive_op r = datagram_receive_op(rx.h, pool);
  submit(q, {&r.header});
  send_to(tx.h, rx.ep, "a", 1);
  send_to(tx.h, rx.ep, "b", 1);
  send_to(tx.h, rx.ep, "c", 1);
  const std::vector<async_io_completion> done = collect_until_last(q, r.header);
  REQUIRE(done.size() == 3);
  CHECK(done[0].result.ok());
  CHECK(done[1].result.ok());
  CHECK(done[0].buffer_id != done[1].buffer_id);
  CHECK(done[2].result.result == async_io_result::ASYNC_IO_POOL_EMPTY);
  CHECK(done[2].transferred == 0);

  // Id 0 comes back at the address of the third buffer; "c" is still
  // waiting in the socket
  const async_io_pool_buffer elsewhere{mem.buffer(2), BUFFER_SIZE, 0};
  async_io_pool_provide(pool, &elsewhere, 1);
  submit(q, {&r.header});
  const async_io_completion c = collect(q, 1)[0];
  REQUIRE(c.result.ok());
  CHECK(c.buffer_id == 0);
  datagram_receive d{};
  const auto* payload = static_cast<const unsigned char*>(
      async_io_pool_datagram(mem.buffer(2), c.transferred, d));
  CHECK(d.size == 1);
  CHECK(payload[0] == 'c');
  // The pool is empty again: the operation stops by itself
  if (c.more)
    CHECK(
        collect_until_last(q, r.header).back().result.result
        == async_io_result::ASYNC_IO_POOL_EMPTY);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  async_io_pool_destroy(pool);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io pools: TCP")
{
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  pool_memory mem(4);
  async_io_pool pool{};
  if (!create_pool(q, mem, 4, pool))
  {
    async_io_queue_destroy(q);
    return;
  }
  for (size_t i = 0; i < 4; ++i)
    provide(pool, mem, i);

  // A connection, through the queue
  const bound listener = bind_loopback(STREAM);
  REQUIRE(socket_listen(listener.h, 4).ok());
  socket_handle client{};
  const socket_desc desc{STREAM, socket_family::SOCKET_FAMILY_IPV4_ONLY, false};
  REQUIRE(socket_open(desc, client).ok());
  attach(q, listener.h);
  attach(q, client);
  async_io_accept_op a{};
  a.header.kind = async_io_op_kind::ASYNC_IO_OP_ACCEPT;
  a.listener    = listener.h;
  async_io_connect_op cn{};
  cn.header.kind = async_io_op_kind::ASYNC_IO_OP_CONNECT;
  cn.socket      = client;
  cn.peer        = listener.ep;
  submit(q, {&a.header, &cn.header});
  std::vector<async_io_completion> done = collect(q, 2);
  const async_io_completion& accepted = done[0].op == &a.header ? done[0] : done[1];
  REQUIRE(done[0].result.ok());
  REQUIRE(done[1].result.ok());
  const socket_handle server{accepted.accepted, listener.h.kind, listener.h.family};
  attach(q, server);

  auto send_stream = [&](const char* text, uint32_t size)
  {
    const socket_buffer piece{text, size};
    async_io_stream_send_op w{};
    w.header.kind = async_io_op_kind::ASYNC_IO_OP_SEND_STREAM;
    w.socket      = client;
    w.buffers     = &piece;
    w.count       = 1;
    submit(q, {&w.header});
    const async_io_completion c = collect(q, 1)[0];
    REQUIRE(c.result.ok());
    REQUIRE(c.transferred == size);
  };

  // Single-shot: one completion, no `more`
  async_io_pool_stream_receive_op r{};
  r.header.kind = async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM_POOL;
  r.socket      = server;
  r.pool        = &pool;
  r.multishot   = false;
  submit(q, {&r.header});
  send_stream("hello", 5);
  async_io_completion c = collect(q, 1)[0];
  INFO("native code: " << c.result.native_code);
  REQUIRE(c.result.ok());
  CHECK_FALSE(c.more);
  REQUIRE(c.transferred == 5);
  REQUIRE(c.buffer_id < 4);
  CHECK(::memcmp(mem.buffer(c.buffer_id), "hello", 5) == 0);
  provide(pool, mem, c.buffer_id);

  // Multishot: one completion per arrival, then the end of the stream
  r.multishot = true;
  submit(q, {&r.header});
  send_stream("x", 1);
  c = collect(q, 1)[0];
  REQUIRE(c.result.ok());
  CHECK(c.more);
  REQUIRE(c.transferred == 1);
  CHECK(mem.buffer(c.buffer_id)[0] == 'x');
  provide(pool, mem, c.buffer_id);
  send_stream("y", 1);
  c = collect(q, 1)[0];
  REQUIRE(c.result.ok());
  CHECK(c.more);
  REQUIRE(c.transferred == 1);
  CHECK(mem.buffer(c.buffer_id)[0] == 'y');
  provide(pool, mem, c.buffer_id);
  REQUIRE(socket_shutdown(client, socket_direction::SOCKET_DIRECTION_SEND).ok());
  c = collect(q, 1)[0];
  CHECK(c.result.ok());
  CHECK_FALSE(c.more);
  CHECK(c.transferred == 0);

  socket_close(server, false);
  socket_close(client, false);
  socket_close(listener.h, false);
  async_io_pool_destroy(pool);
  async_io_queue_destroy(q);
}

TEST_CASE("async_io pools: tracking")
{
  if (!tracking_compiled)
    return;
  pool_memory mem(1);
  {
    // A pool never destroyed is a leak (and so is its queue)
    session s;
    async_io_queue q{};
    if (!create_queue(q))
    {
      s.end();
      return;
    }
    async_io_pool pool{};
    if (!create_pool(q, mem, 4, pool))
    {
      async_io_queue_destroy(q);
      return;
    }
    const diagnostic_log& log = s.end();
    REQUIRE(log.count == 2);
    bool pool_leaked = false;
    for (size_t i = 0; i < 2; ++i)
    {
      CHECK(log.entries[i].kind == diagnostic_kind::DIAGNOSTIC_HANDLE_LEAK);
      pool_leaked |= ::strcmp(log.entries[i].handle_type, "async_io_pool") == 0;
    }
    CHECK(pool_leaked);
    // After deinitialize: not tracked any more
    async_io_pool_destroy(pool);
    async_io_queue_destroy(q);
  }
  {
    // A multishot receive counts against its pool until its last completion
    session s;
    async_io_queue q{};
    if (!create_queue(q))
      return;
    async_io_pool pool{};
    if (!create_pool(q, mem, 4, pool))
    {
      async_io_queue_destroy(q);
      return;
    }
    provide(pool, mem, 0);
    const bound rx = bind_loopback(DATAGRAM);
    attach(q, rx.h);
    async_io_pool_datagram_receive_op r = datagram_receive_op(rx.h, pool);
    submit(q, {&r.header});
    detail::track_meta m{};
    REQUIRE(
        detail::track_get(
            detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(pool), &m));
    CHECK(m.words[detail::POOL_META_IN_FLIGHT] == 1);
    async_io_queue_cancel(q, r.header);
    (void)collect_until_last(q, r.header);
    REQUIRE(
        detail::track_get(
            detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(pool), &m));
    CHECK(m.words[detail::POOL_META_IN_FLIGHT] == 0);
    socket_close(rx.h, false);
    async_io_pool_destroy(pool);
    async_io_queue_destroy(q);
  }
}

#if defined(OSPRIM_TEST_USER_CONFIG)
TEST_CASE("async_io pools: destroying the queue first (user config)")
{
  if (!tracking_compiled)
    return;
  session s;
  async_io_queue q{};
  if (!create_queue(q))
    return;
  pool_memory mem(1);
  async_io_pool pool{};
  if (!create_pool(q, mem, 4, pool))
  {
    async_io_queue_destroy(q);
    return;
  }
  const int before = osprim_test_assert_failures.load();
  async_io_queue_destroy(q); // reported; the ring closes with the pool
  CHECK(osprim_test_assert_failures.load() == before + 1);
  async_io_pool_destroy(pool); // its unregistration fails quietly
}
#endif
