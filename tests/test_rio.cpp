/*****************************************************************/ /**
 * @file   test_rio.cpp
 * @brief  Registered I/O: datagrams with extras, a received payload sent
 * back in place, meta buffers in another region, segmentation, truncation,
 * a full request queue, WRONG_FAMILY
 * without a system call, aborts by socket_close(), connected UDP, waking
 * an async I/O queue, completion queue room, and the tracking checks.
 * Loopback IPv4 only.
 *
 * Where RIO_AVAILABLE is false, only the UNSUPPORTED results are checked.
 *********************************************************************/
#include "internal.hpp"
#include "support.hpp"

#include <osprim/async_io.hpp>
#include <osprim/rio.hpp>
#include <osprim/socket.hpp>
#include <osprim/thread.hpp>

#include <doctest/doctest.h>

#include <string.h>

#include <memory>
#include <vector>

using namespace osprim;
using namespace osprim_test;

namespace
{
  constexpr int64_t MS = 1'000'000;

  constexpr socket_kind DATAGRAM = socket_kind::SOCKET_KIND_DATAGRAM;

  /// @brief Bytes per slot in the tests: a meta buffer, then the payload
  /// room.
  constexpr uint32_t SLOT  = 2048;
  constexpr uint32_t SLOTS = 32;

  /// @brief The memory the tests register.
  struct memory
  {
    alignas(4096) unsigned char bytes[SLOT * SLOTS];
  };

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

  /// @brief An IPv4 socket bound to 127.0.0.1 (port 0), registered I/O
  /// or not.
  bound bind_loopback(bool registered_io)
  {
    bound b;
    const socket_desc desc{
        DATAGRAM, socket_family::SOCKET_FAMILY_IPV4_ONLY, registered_io};
    const auto s = socket_open(desc, b.h);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    REQUIRE(socket_bind(b.h, loopback()).ok());
    REQUIRE(socket_local_endpoint(b.h, b.ep).ok());
    return b;
  }

  /// @brief A port nothing listens on: bound once, then closed.
  uint16_t closed_port()
  {
    bound b = bind_loopback(false);
    socket_close(b.h, false);
    return b.ep.port;
  }

  void register_region(memory& m, rio_region& out)
  {
    const auto s = rio_region_register(m.bytes, sizeof(m.bytes), out);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
  }

  void create_cq(
      rio_completion_queue& out, uint32_t capacity, async_io_queue* wake = nullptr)
  {
    rio_completion_queue_desc desc;
    desc.capacity = capacity;
    desc.wake     = wake;
    const auto s  = rio_completion_queue_create(desc, out);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
  }

  status<rio_request_queue_create_result> try_create_rq(
      socket_handle h, rio_completion_queue& cq, uint32_t max_receives,
      uint32_t max_sends, rio_request_queue& out)
  {
    rio_request_queue_desc desc;
    desc.socket        = h;
    desc.max_receives  = max_receives;
    desc.max_sends     = max_sends;
    desc.receive_queue = &cq;
    desc.send_queue    = &cq;
    return rio_request_queue_create(desc, out);
  }

  void create_rq(
      socket_handle h, rio_completion_queue& cq, uint32_t max_receives,
      uint32_t max_sends, rio_request_queue& out)
  {
    const auto s = try_create_rq(h, cq, max_receives, max_sends, out);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
  }

  /// @brief The payload of slot `i` of the region, `payload` bytes.
  rio_buffer data_of(
      const rio_region& r, uint32_t i,
      uint32_t payload = SLOT - RIO_DATAGRAM_OVERHEAD)
  {
    return rio_buffer{&r, i * SLOT + RIO_DATAGRAM_OVERHEAD, payload};
  }

  /// @brief The meta buffer of slot `i` of the region.
  rio_buffer meta_of(const rio_region& r, uint32_t i)
  {
    return rio_buffer{&r, i * SLOT, RIO_DATAGRAM_OVERHEAD};
  }

  /// @brief A receive into slot `i` (its payload room and meta buffer).
  rio_datagram_receive receive_record(
      const rio_region& r, uint32_t i, uint64_t user,
      uint32_t payload = SLOT - RIO_DATAGRAM_OVERHEAD)
  {
    return rio_datagram_receive{data_of(r, i, payload), meta_of(r, i), user};
  }

  unsigned char* payload_of(memory& m, uint32_t i)
  {
    return m.bytes + i * SLOT + RIO_DATAGRAM_OVERHEAD;
  }

  void post_receives(
      rio_request_queue& rq, std::vector<rio_datagram_receive> records)
  {
    size_t posted = 0;
    const auto s =
        rio_request_queue_receive(rq, records.data(), records.size(), posted);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    REQUIRE(posted == records.size());
  }

  void post_sends(rio_request_queue& rq, std::vector<rio_datagram_send> records)
  {
    size_t posted = 0;
    const auto s =
        rio_request_queue_send(rq, records.data(), records.size(), posted);
    INFO("native code: " << s.native_code);
    REQUIRE(s.ok());
    REQUIRE(posted == records.size());
  }

  rio_datagram_send send_record(
      const rio_buffer& data, const rio_buffer& meta, const ip_endpoint& to,
      uint64_t user)
  {
    rio_datagram_send d{};
    d.data = data;
    d.meta = meta;
    d.to   = to;
    d.user = user;
    return d;
  }

  /// @brief A send of `payload` bytes from slot `i`, with its meta buffer.
  rio_datagram_send send_record(
      const rio_region& r, uint32_t i, uint32_t payload, const ip_endpoint& to,
      uint64_t user)
  {
    return send_record(data_of(r, i, payload), meta_of(r, i), to, user);
  }

  /// @brief Dequeues exactly `n` completions, polling (10 s at most).
  std::vector<rio_completion> dequeue(rio_completion_queue& cq, size_t n)
  {
    std::vector<rio_completion> done;
    std::vector<rio_completion> out(n == 0 ? 1 : n);
    const awake_instant deadline = deadline_after(10'000 * MS);
    while (done.size() < n && awake_now() < deadline)
    {
      const size_t got =
          rio_completion_queue_dequeue(cq, out.data(), n - done.size());
      for (size_t i = 0; i < got; ++i)
        done.push_back(out[i]);
      if (got == 0)
        sleep_until(deadline_after(1 * MS));
    }
    REQUIRE(done.size() == n);
    return done;
  }

  const rio_completion& completion_of(
      const std::vector<rio_completion>& done, uint64_t user)
  {
    for (const rio_completion& c : done)
      if (c.user == user)
        return c;
    FAIL("no completion for this request");
    return done[0];
  }

  bool has(datagram_extra set, datagram_extra bit)
  {
    return (set & bit) != datagram_extra::DATAGRAM_EXTRA_NONE;
  }
} // namespace

TEST_CASE("rio: availability")
{
  session s;
  if constexpr (RIO_AVAILABLE)
  {
    auto mem = std::make_unique<memory>();
    rio_region region{};
    register_region(*mem, region);
    rio_region_deregister(region);
  }
  else
  {
    alignas(8) unsigned char bytes[64];
    rio_region region{};
    const auto r = rio_region_register(bytes, sizeof(bytes), region);
    CHECK(r.result == rio_region_register_result::RIO_REGION_REGISTER_UNSUPPORTED);
    CHECK(r.native_kind == native_error_kind::NATIVE_ERROR_NONE);
    rio_completion_queue cq{};
    rio_completion_queue_desc desc;
    desc.capacity = 4;
    CHECK(
        rio_completion_queue_create(desc, cq).result
        == rio_completion_queue_create_result::
            RIO_COMPLETION_QUEUE_CREATE_UNSUPPORTED);
    rio_request_queue rq{};
    CHECK(
        rio_request_queue_create(rio_request_queue_desc{}, rq).result
        == rio_request_queue_create_result::RIO_REQUEST_QUEUE_CREATE_UNSUPPORTED);
    // No registered I/O socket either
    socket_handle h{};
    const socket_desc d{DATAGRAM, socket_family::SOCKET_FAMILY_IPV4_ONLY, true};
    CHECK(socket_open(d, h).result == socket_open_result::SOCKET_OPEN_UNSUPPORTED);
  }
}

TEST_CASE("rio: datagrams with extras, and a reply in place")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 64);
  const bound rx         = bind_loopback(true);
  const bound tx         = bind_loopback(true);
  datagram_extra granted = datagram_extra::DATAGRAM_EXTRA_NONE;
  (void)socket_set_receive_extras(
      rx.h,
      datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS
          | datagram_extra::DATAGRAM_EXTRA_ECN,
      granted);
  rio_request_queue rrq{};
  rio_request_queue trq{};
  create_rq(rx.h, cq, 4, 4, rrq);
  create_rq(tx.h, cq, 4, 4, trq);

  // A receive waiting before the send; the send chooses its source and ECN
  post_receives(rrq, {receive_record(region, 0, 1)});
  ::memcpy(payload_of(*mem, 1), "hello rio", 9);
  rio_datagram_send d = send_record(region, 1, 9, rx.ep, 2);
  d.local             = loopback();
  d.ecn               = 2;
  post_sends(trq, {d});
  std::vector<rio_completion> done = dequeue(cq, 2);
  const rio_completion& sent       = completion_of(done, 2);
  const rio_completion& got        = completion_of(done, 1);
  INFO("send native code: " << sent.result.native_code);
  INFO("receive native code: " << got.result.native_code);
  REQUIRE(sent.result.ok());
  REQUIRE(got.result.ok());
  CHECK(sent.transferred == 9);
  CHECK(got.transferred == 9);
  datagram_receive out{};
  rio_datagram(meta_of(region, 0), got, out);
  const void* payload = payload_of(*mem, 0);
  CHECK(out.size == 9);
  CHECK(::memcmp(payload, "hello rio", 9) == 0);
  CHECK_FALSE(out.truncated);
  CHECK(out.from.port == tx.ep.port);
  CHECK(::memcmp(out.from.address, tx.ep.address, 16) == 0);
  if (has(granted, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS))
  {
    CHECK(has(out.present, datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS));
    CHECK(::memcmp(out.local.address, rx.ep.address, 16) == 0);
  }
  if (has(granted, datagram_extra::DATAGRAM_EXTRA_ECN))
  {
    CHECK(has(out.present, datagram_extra::DATAGRAM_EXTRA_ECN));
    CHECK(out.ecn == 2);
  }

  // The received payload goes back to the sender where it is, with the
  // meta buffer of another slot
  post_receives(trq, {receive_record(region, 2, 3)});
  post_sends(
      rrq,
      {send_record(data_of(region, 0, out.size), meta_of(region, 6), out.from, 4)});
  done = dequeue(cq, 2);
  REQUIRE(completion_of(done, 4).result.ok());
  const rio_completion& back = completion_of(done, 3);
  REQUIRE(back.result.ok());
  datagram_receive echo{};
  rio_datagram(meta_of(region, 2), back, echo);
  payload = payload_of(*mem, 2);
  CHECK(echo.size == 9);
  CHECK(::memcmp(payload, "hello rio", 9) == 0);
  CHECK(echo.from.port == rx.ep.port);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

TEST_CASE("rio: meta buffers in another region than the payloads")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto payloads = std::make_unique<memory>();
  auto metas    = std::make_unique<memory>();
  rio_region data_region{};
  rio_region meta_region{};
  register_region(*payloads, data_region);
  register_region(*metas, meta_region);
  rio_completion_queue cq{};
  create_cq(cq, 16);
  const bound rx         = bind_loopback(true);
  const bound tx         = bind_loopback(true);
  datagram_extra granted = datagram_extra::DATAGRAM_EXTRA_NONE;
  (void)socket_set_receive_extras(rx.h, datagram_extra::DATAGRAM_EXTRA_ECN, granted);
  rio_request_queue rrq{};
  rio_request_queue trq{};
  create_rq(rx.h, cq, 2, 2, rrq);
  create_rq(tx.h, cq, 2, 2, trq);

  // Payloads at odd offsets of one region, meta buffers in the other
  const rio_buffer rx_data{&data_region, 3, 64};
  const rio_buffer rx_meta{&meta_region, 0, RIO_DATAGRAM_OVERHEAD};
  const rio_buffer tx_data{&data_region, 1001, 11};
  const rio_buffer tx_meta{&meta_region, 256, RIO_DATAGRAM_OVERHEAD};
  ::memcpy(payloads->bytes + 1001, "other place", 11);
  post_receives(rrq, {rio_datagram_receive{rx_data, rx_meta, 1}});
  rio_datagram_send d = send_record(tx_data, tx_meta, rx.ep, 2);
  d.ecn               = 1;
  post_sends(trq, {d});
  const std::vector<rio_completion> done = dequeue(cq, 2);
  INFO("send native code: " << completion_of(done, 2).result.native_code);
  INFO("receive native code: " << completion_of(done, 1).result.native_code);
  REQUIRE(completion_of(done, 2).result.ok());
  const rio_completion& got = completion_of(done, 1);
  REQUIRE(got.result.ok());
  CHECK(got.transferred == 11);
  datagram_receive out{};
  rio_datagram(rx_meta, got, out);
  CHECK(out.size == 11);
  CHECK(::memcmp(payloads->bytes + 3, "other place", 11) == 0);
  CHECK(out.from.port == tx.ep.port);
  if (has(granted, datagram_extra::DATAGRAM_EXTRA_ECN))
  {
    CHECK(has(out.present, datagram_extra::DATAGRAM_EXTRA_ECN));
    CHECK(out.ecn == 1);
  }

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(meta_region);
  rio_region_deregister(data_region);
}

TEST_CASE("rio: an empty datagram, sent without a data buffer")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto m = std::make_unique<memory>();
  rio_region region{};
  register_region(*m, region);
  rio_completion_queue cq{};
  create_cq(cq, 16);
  const bound rx = bind_loopback(true);
  const bound tx = bind_loopback(true);
  rio_request_queue rrq{};
  rio_request_queue trq{};
  create_rq(rx.h, cq, 2, 2, rrq);
  create_rq(tx.h, cq, 2, 2, trq);

  post_receives(rrq, {receive_record(region, 0, 1)});
  // Size 0: no region needed for the payload
  post_sends(trq, {send_record(rio_buffer{nullptr, 0, 0}, meta_of(region, 1), rx.ep, 2)});
  const std::vector<rio_completion> done = dequeue(cq, 2);
  INFO("send native code: " << completion_of(done, 2).result.native_code);
  INFO("receive native code: " << completion_of(done, 1).result.native_code);
  REQUIRE(completion_of(done, 2).result.ok());
  CHECK(completion_of(done, 2).transferred == 0);
  const rio_completion& got = completion_of(done, 1);
  REQUIRE(got.result.ok());
  CHECK(got.transferred == 0);
  datagram_receive out{};
  rio_datagram(meta_of(region, 0), got, out);
  CHECK(out.size == 0);
  CHECK(!out.truncated);
  CHECK(out.from.port == tx.ep.port);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

TEST_CASE("rio: segmentation and truncation")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 64);
  const bound rx = bind_loopback(true);
  const bound tx = bind_loopback(true);
  rio_request_queue rrq{};
  rio_request_queue trq{};
  create_rq(rx.h, cq, 8, 8, rrq);
  create_rq(tx.h, cq, 8, 8, trq);

  socket_segmentation support{};
  REQUIRE(socket_segmentation_support(tx.h, support).ok());
  if (support.send)
  {
    // 300 bytes cut into packets of 100
    post_receives(
        rrq, {receive_record(region, 0, 1), receive_record(region, 1, 2),
              receive_record(region, 2, 3)});
    ::memset(payload_of(*mem, 3), 's', 300);
    rio_datagram_send d = send_record(region, 3, 300, rx.ep, 4);
    d.segment_size      = 100;
    post_sends(trq, {d});
    const std::vector<rio_completion> done = dequeue(cq, 4);
    INFO("send native code: " << completion_of(done, 4).result.native_code);
    CHECK(completion_of(done, 4).result.ok());
    CHECK(completion_of(done, 4).transferred == 300);
    for (uint64_t user = 1; user <= 3; ++user)
    {
      CHECK(completion_of(done, user).result.ok());
      CHECK(completion_of(done, user).transferred == 100);
    }
  }
  else
    note("no send segmentation on this system");

  // Larger than the payload room: filled, the rest lost, still OK
  post_receives(rrq, {receive_record(region, 4, 5, 4)});
  ::memcpy(payload_of(*mem, 5), "truncated", 9);
  post_sends(trq, {send_record(region, 5, 9, rx.ep, 6)});
  const std::vector<rio_completion> done = dequeue(cq, 2);
  CHECK(completion_of(done, 6).result.ok());
  const rio_completion& cut = completion_of(done, 5);
  INFO("receive native code: " << cut.result.native_code);
  REQUIRE(cut.result.ok());
  CHECK(cut.transferred == 4);
  datagram_receive out{};
  rio_datagram(meta_of(region, 4), cut, out);
  const void* payload = payload_of(*mem, 4);
  CHECK(out.truncated);
  CHECK(out.size == 4);
  CHECK(::memcmp(payload, "trun", 4) == 0);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

TEST_CASE("rio: full request queue, wrong family, aborts on close")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 16);
  const bound u = bind_loopback(true);
  rio_request_queue rq{};
  create_rq(u.h, cq, 2, 2, rq);

  // Three receives on room for two: OK, two posted
  const rio_datagram_receive receives[3] = {
      receive_record(region, 0, 1), receive_record(region, 1, 2),
      receive_record(region, 2, 3)};
  size_t posted = 0;
  auto r        = rio_request_queue_receive(rq, receives, 3, posted);
  INFO("native code: " << r.native_code);
  CHECK(r.ok());
  CHECK(posted == 2);

  // The second send is IPv6 on an IPv4 socket: refused before any system
  // call, the first one still goes
  ip_endpoint v6{};
  v6.address[15]                   = 1; // ::1
  v6.port                          = 9;
  const rio_datagram_send sends[2] = {
      send_record(region, 3, 1, loopback(closed_port()), 10),
      send_record(region, 4, 1, v6, 11)};
  r = rio_request_queue_send(rq, sends, 2, posted);
  CHECK(r.result == rio_post_result::RIO_POST_WRONG_FAMILY);
  CHECK(r.native_kind == native_error_kind::NATIVE_ERROR_NONE);
  CHECK(posted == 1);
  std::vector<rio_completion> done = dequeue(cq, 1);
  CHECK(done[0].user == 10);
  CHECK(done[0].result.ok());

  // Closing aborts the waiting receives
  socket_close(u.h, false);
  done = dequeue(cq, 2);
  for (const rio_completion& c : done)
  {
    CHECK((c.user == 1 || c.user == 2));
    CHECK(c.result.result == async_io_result::ASYNC_IO_CANCELED);
  }
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

TEST_CASE("rio: connected UDP")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 16);
  const bound u = bind_loopback(true);
  REQUIRE(socket_connect(u.h, loopback(closed_port())).ok());
  rio_request_queue rq{};
  create_rq(u.h, cq, 2, 2, rq);
  // The peer's closed port fails the waiting receive; `to` all zero is the
  // connected peer
  post_receives(rq, {receive_record(region, 0, 1)});
  post_sends(rq, {send_record(region, 1, 1, ip_endpoint{}, 2)});
  const std::vector<rio_completion> done = dequeue(cq, 2);
  CHECK(completion_of(done, 2).result.ok());
  INFO("receive native code: " << completion_of(done, 1).result.native_code);
  CHECK(completion_of(done, 1).result.result == async_io_result::ASYNC_IO_REFUSED);
  socket_close(u.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

TEST_CASE("rio: an armed completion queue wakes the async I/O wait")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  async_io_queue q{};
  async_io_queue_desc qdesc;
  qdesc.capacity = 4;
  REQUIRE(async_io_queue_create(qdesc, q).ok());
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 16, &q);
  const bound rx = bind_loopback(true);
  const bound tx = bind_loopback(false);
  rio_request_queue rq{};
  create_rq(rx.h, cq, 2, 2, rq);
  const char byte = 'w';
  const socket_buffer piece{&byte, 1};
  datagram_send d{};
  d.to           = rx.ep;
  d.buffers      = &piece;
  d.buffer_count = 1;
  async_io_completion out[1];
  size_t count = 0;

  // Armed (twice is fine) with nothing finished: the wait times out
  REQUIRE(rio_completion_queue_arm(cq).ok());
  REQUIRE(rio_completion_queue_arm(cq).ok());
  auto w = async_io_queue_wait(q, out, 1, 1, deadline_after(50 * MS), count);
  CHECK(w.result == async_io_wait_result::ASYNC_IO_WAIT_TIMED_OUT);
  CHECK(count == 0);

  // A completion makes it return early, with nothing of its own
  post_receives(rq, {receive_record(region, 0, 1)});
  size_t sent = 0;
  REQUIRE(socket_send_datagrams(tx.h, &d, 1, sent).ok());
  w = async_io_queue_wait(q, out, 1, 1, deadline_after(10'000 * MS), count);
  CHECK(w.result == async_io_wait_result::ASYNC_IO_WAIT_OK);
  CHECK(count == 0);
  CHECK(dequeue(cq, 1)[0].user == 1);

  // Arming with a completion already there notifies at once
  post_receives(rq, {receive_record(region, 1, 2)});
  REQUIRE(socket_send_datagrams(tx.h, &d, 1, sent).ok());
  sleep_until(deadline_after(200 * MS));
  REQUIRE(rio_completion_queue_arm(cq).ok());
  w = async_io_queue_wait(q, out, 1, 1, deadline_after(10'000 * MS), count);
  CHECK(w.result == async_io_wait_result::ASYNC_IO_WAIT_OK);
  CHECK(count == 0);
  CHECK(dequeue(cq, 1)[0].user == 2);

  socket_close(tx.h, false);
  socket_close(rx.h, false);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
  async_io_queue_destroy(q);
}

TEST_CASE("rio: completion queue room")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  session s;
  // Room for 8: A takes 4, B asks for 8 more. Neither request queue fills
  // the completion queue exactly (whether Windows accepts that is left
  // untested).
  rio_completion_queue cq{};
  create_cq(cq, 8);
  const bound a = bind_loopback(true);
  const bound b = bind_loopback(true);
  rio_request_queue qa{};
  rio_request_queue qb{};
  {
    const auto first = try_create_rq(a.h, cq, 2, 2, qa);
    INFO("A, 2 + 2 on room for 8: native code " << first.native_code);
    REQUIRE(first.ok());
  }
  {
    const auto full = try_create_rq(b.h, cq, 4, 4, qb);
    INFO("B, 4 + 4 on the 4 left: native code " << full.native_code);
    CHECK(
        full.result
        == rio_request_queue_create_result::
            RIO_REQUEST_QUEUE_CREATE_COMPLETION_QUEUE_FULL);
  }
  // Nothing in flight: the room comes back shortly after the close
  // (asynchronously: within a millisecond, measured)
  socket_close(a.h, false);
  const awake_instant deadline = deadline_after(2'000 * MS);
  auto again                   = try_create_rq(b.h, cq, 3, 3, qb);
  while (!again.ok() && awake_now() < deadline)
  {
    REQUIRE(
        again.result
        == rio_request_queue_create_result::
            RIO_REQUEST_QUEUE_CREATE_COMPLETION_QUEUE_FULL);
    sleep_until(deadline_after(1 * MS));
    again = try_create_rq(b.h, cq, 3, 3, qb);
  }
  INFO("B, 3 + 3 after A's close: native code " << again.native_code);
  REQUIRE(again.ok());
  socket_close(b.h, false);
  rio_completion_queue_destroy(cq);
}

TEST_CASE("rio: tracking")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  if (!tracking_compiled)
    return;
  session s;
  auto mem = std::make_unique<memory>();
  rio_region region{};
  register_region(*mem, region);
  rio_completion_queue cq{};
  create_cq(cq, 16);
  detail::track_meta m{};
  CHECK(
      detail::track_get(detail::RIO_REGION_TRACK_TYPE, detail::rio_key(region), &m));
  const uint64_t cq_key = detail::rio_key(cq);
  REQUIRE(detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, cq_key, &m));
  CHECK(m.words[detail::RIO_CQ_META_USERS] == 0);

  // A request queue uses its completion queue once per direction
  const bound u = bind_loopback(true);
  rio_request_queue rq{};
  create_rq(u.h, cq, 2, 2, rq);
  const uint64_t socket = detail::socket_key(u.h.native);
  REQUIRE(detail::track_get(detail::RIO_REQUEST_QUEUE_TRACK_TYPE, socket, &m));
  CHECK(m.words[detail::RIO_RQ_META_RECEIVE_QUEUE] == cq_key);
  CHECK(m.words[detail::RIO_RQ_META_SEND_QUEUE] == cq_key);
  REQUIRE(detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, cq_key, &m));
  CHECK(m.words[detail::RIO_CQ_META_USERS] == 2);

  // Requests count until dequeued, even past the socket's close
  post_receives(rq, {receive_record(region, 0, 1)});
  REQUIRE(detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, cq_key, &m));
  CHECK(m.words[detail::RIO_CQ_META_IN_FLIGHT] == 1);
  socket_close(u.h, false);
  CHECK_FALSE(detail::track_get(detail::RIO_REQUEST_QUEUE_TRACK_TYPE, socket, &m));
  REQUIRE(detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, cq_key, &m));
  CHECK(m.words[detail::RIO_CQ_META_USERS] == 0);
  CHECK(m.words[detail::RIO_CQ_META_IN_FLIGHT] == 1);
  (void)dequeue(cq, 1);
  REQUIRE(detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, cq_key, &m));
  CHECK(m.words[detail::RIO_CQ_META_IN_FLIGHT] == 0);
  rio_completion_queue_destroy(cq);
  rio_region_deregister(region);
}

#if defined(OSPRIM_TEST_USER_CONFIG)
TEST_CASE("rio: precondition checks (user config)")
{
  if constexpr (!RIO_AVAILABLE)
    return;
  if (!tracking_compiled)
    return;
  session s;
  rio_completion_queue cq{};
  create_cq(cq, 16);
  const bound u = bind_loopback(true);
  rio_request_queue rq{};
  create_rq(u.h, cq, 2, 2, rq);
  // A second request queue on the socket (Windows refuses it too)
  rio_request_queue again{};
  int before = osprim_test_assert_failures.load();
  CHECK_FALSE(try_create_rq(u.h, cq, 1, 1, again).ok());
  CHECK(osprim_test_assert_failures.load() == before + 1);
  socket_close(u.h, false);
  rio_completion_queue_destroy(cq);

  // The wake queue destroyed before its completion queue
  async_io_queue q{};
  async_io_queue_desc qdesc;
  qdesc.capacity = 4;
  REQUIRE(async_io_queue_create(qdesc, q).ok());
  create_cq(cq, 16, &q);
  before = osprim_test_assert_failures.load();
  async_io_queue_destroy(q);
  CHECK(osprim_test_assert_failures.load() == before + 1);
  rio_completion_queue_destroy(cq); // never armed: nothing is posted
}
#endif
