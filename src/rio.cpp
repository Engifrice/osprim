/*****************************************************************/ /**
 * @file   rio.cpp
 * @brief  Registered I/O: argument checks, tracking and its Debug checks.
 * The backend lives in rio_windows.cpp. Elsewhere, registering and
 * creating return UNSUPPORTED without a system call.
 *
 * Tracking:
 * - Regions and completion queues are tracked under their address: never
 *   deregistering or destroying one is a leak.
 * - A completion queue counts its requests in flight (added by posting,
 *   taken back by dequeuing), the request queues using it, and keeps the
 *   id of its wake queue, whose metadata counts the completion queues
 *   waking it: destroying a completion queue with requests in flight or
 *   sockets still open, and destroying the wake queue first, are caught.
 * - A request queue is tracked under its socket, with the keys of its
 *   completion queues: socket_close() ends the record and gives back its
 *   uses of the completion queues; a second request queue on a socket is
 *   caught.
 * - Regions do not count requests: a completion does not name its buffer.
 *********************************************************************/
#include "internal.hpp"

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
#if OSPRIM_OS_WINDOWS
      /// @brief `b` lies inside its region. Only read by OSPRIM_ASSERT,
      /// which may be compiled out.
      [[maybe_unused]] bool inside_region(const rio_buffer& b) noexcept
      {
        if (b.region == nullptr)
          return false;
        const auto* r = detail::rio_state<detail::rio_region_state>(*b.region);
        return b.offset <= r->size && b.size <= r->size - b.offset;
      }

      /// @brief A valid payload buffer (see rio_buffer).
      [[maybe_unused]] bool data_valid(const rio_buffer& b) noexcept
      {
        return b.size != 0 && inside_region(b);
      }

      /// @brief A valid meta buffer (see rio_buffer).
      [[maybe_unused]] bool meta_valid(const rio_buffer& b) noexcept
      {
        return b.offset % 8 == 0 && b.size >= RIO_DATAGRAM_OVERHEAD
               && inside_region(b);
      }

  #if OSPRIM_TRACKING
      /// @brief Adds `delta` to word `word` of a completion queue's record.
      void cq_add(uint64_t key, size_t word, int64_t delta) noexcept
      {
        detail::track_meta m{};
        if (!detail::track_get(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, key, &m))
          return;
        m.words[word] += static_cast<uint64_t>(delta);
        detail::track_set_meta(detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, key, m);
      }

      /// @brief Adds `delta` to the RIO count of async I/O queue `id`.
      void queue_rio_add(uint64_t id, int64_t delta) noexcept
      {
        detail::track_meta m{};
        if (!detail::track_get(detail::ASYNC_IO_QUEUE_TRACK_TYPE, id, &m))
          return;
        m.words[detail::QUEUE_META_RIO] += static_cast<uint64_t>(delta);
        detail::track_set_meta(detail::ASYNC_IO_QUEUE_TRACK_TYPE, id, m);
      }

      /// @brief Counts `posted` requests into `cq`.
      void count_posted(rio_completion_queue* cq, size_t posted) noexcept
      {
        if (posted != 0)
          cq_add(
              detail::rio_key(*cq), detail::RIO_CQ_META_IN_FLIGHT,
              static_cast<int64_t>(posted));
      }
  #endif
#endif

      template<class R>
      status<R> unsupported(R r) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_NONE, 0};
      }
    } // namespace

    namespace detail
    {
      void rio_socket_closing(native_socket_t socket) noexcept
      {
#if OSPRIM_OS_WINDOWS && OSPRIM_TRACKING
        track_meta m{};
        if (!track_get(RIO_REQUEST_QUEUE_TRACK_TYPE, socket_key(socket), &m))
          return;
        cq_add(m.words[RIO_RQ_META_RECEIVE_QUEUE], RIO_CQ_META_USERS, -1);
        cq_add(m.words[RIO_RQ_META_SEND_QUEUE], RIO_CQ_META_USERS, -1);
        track_close(
            RIO_REQUEST_QUEUE_TRACK_TYPE, socket_key(socket),
            std::source_location::current());
#else
        (void)socket;
#endif
      }
    } // namespace detail

    /*****************************/
    /* REGIONS                   */
    /*****************************/

    status<rio_region_register_result> rio_region_register(
        void* memory, uint32_t size, rio_region& out,
        std::source_location loc) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          memory != nullptr && size != 0,
          "osprim::rio_region_register: null memory or size 0");
      const status<rio_region_register_result> s =
          detail::platform_rio_region_register(memory, size, out);
      if (s.ok())
        detail::track_open(detail::RIO_REGION_TRACK_TYPE, detail::rio_key(out), loc);
      return s;
#else
      (void)memory;
      (void)size;
      (void)out;
      (void)loc;
      return unsupported(
          rio_region_register_result::RIO_REGION_REGISTER_UNSUPPORTED);
#endif
    }

    void rio_region_deregister(rio_region& region, std::source_location loc) noexcept
    {
#if OSPRIM_OS_WINDOWS
      detail::track_close(
          detail::RIO_REGION_TRACK_TYPE, detail::rio_key(region), loc);
      detail::platform_rio_region_deregister(region);
#else
      (void)region;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::rio_region_deregister: no region can exist");
#endif
    }

    /*****************************/
    /* COMPLETION QUEUES         */
    /*****************************/

    status<rio_completion_queue_create_result> rio_completion_queue_create(
        const rio_completion_queue_desc& desc, rio_completion_queue& out,
        std::source_location loc) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          desc.capacity >= 1 && desc.capacity <= RIO_COMPLETION_QUEUE_CAPACITY_MAX,
          "osprim::rio_completion_queue_create: capacity out of range");
      const status<rio_completion_queue_create_result> s =
          detail::platform_rio_completion_queue_create(desc, out);
      if (s.ok())
      {
        detail::track_meta m{};
        if (desc.wake != nullptr)
          m.words[detail::RIO_CQ_META_WAKE] =
              detail::platform_async_io_id(*desc.wake);
        detail::track_open(
            detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, detail::rio_key(out), loc, &m);
  #if OSPRIM_TRACKING
        if (desc.wake != nullptr)
          queue_rio_add(m.words[detail::RIO_CQ_META_WAKE], 1);
  #endif
      }
      return s;
#else
      (void)desc;
      (void)out;
      (void)loc;
      return unsupported(
          rio_completion_queue_create_result::
              RIO_COMPLETION_QUEUE_CREATE_UNSUPPORTED);
#endif
    }

    void rio_completion_queue_destroy(
        rio_completion_queue& cq, std::source_location loc) noexcept
    {
#if OSPRIM_OS_WINDOWS
  #if OSPRIM_TRACKING
      detail::track_meta m{};
      if (detail::track_get(
              detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, detail::rio_key(cq), &m))
      {
        OSPRIM_ASSERT(
            m.words[detail::RIO_CQ_META_USERS] == 0,
            "osprim::rio_completion_queue_destroy: sockets using it still open");
        OSPRIM_ASSERT(
            m.words[detail::RIO_CQ_META_IN_FLIGHT] == 0,
            "osprim::rio_completion_queue_destroy: completions not dequeued yet");
        if (m.words[detail::RIO_CQ_META_WAKE] != 0)
          queue_rio_add(m.words[detail::RIO_CQ_META_WAKE], -1);
      }
  #endif
      detail::track_close(
          detail::RIO_COMPLETION_QUEUE_TRACK_TYPE, detail::rio_key(cq), loc);
      detail::platform_rio_completion_queue_destroy(cq);
#else
      (void)cq;
      (void)loc;
      OSPRIM_ASSERT(
          false, "osprim::rio_completion_queue_destroy: no queue can exist");
#endif
    }

    status<rio_arm_result> rio_completion_queue_arm(
        rio_completion_queue& cq) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          detail::rio_state<detail::rio_completion_queue_state>(cq)->wake,
          "osprim::rio_completion_queue_arm: created without a wake queue");
      return detail::platform_rio_completion_queue_arm(cq);
#else
      (void)cq;
      OSPRIM_ASSERT(false, "osprim::rio_completion_queue_arm: no queue can exist");
      return unsupported(rio_arm_result::RIO_ARM_SYSTEM_ERROR);
#endif
    }

    size_t rio_completion_queue_dequeue(
        rio_completion_queue& cq, rio_completion* out, size_t capacity) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          out != nullptr || capacity == 0,
          "osprim::rio_completion_queue_dequeue: null out");
      const size_t n =
          detail::platform_rio_completion_queue_dequeue(cq, out, capacity);
  #if OSPRIM_TRACKING
      if (n != 0)
        cq_add(
            detail::rio_key(cq), detail::RIO_CQ_META_IN_FLIGHT,
            -static_cast<int64_t>(n));
  #endif
      return n;
#else
      (void)cq;
      (void)out;
      (void)capacity;
      OSPRIM_ASSERT(
          false, "osprim::rio_completion_queue_dequeue: no queue can exist");
      return 0;
#endif
    }

    /*****************************/
    /* REQUEST QUEUES            */
    /*****************************/

    status<rio_request_queue_create_result> rio_request_queue_create(
        const rio_request_queue_desc& desc, rio_request_queue& out) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          desc.socket.kind == socket_kind::SOCKET_KIND_DATAGRAM,
          "osprim::rio_request_queue_create: DATAGRAM sockets only");
      OSPRIM_ASSERT(
          desc.receive_queue != nullptr && desc.send_queue != nullptr,
          "osprim::rio_request_queue_create: null completion queue");
  #if OSPRIM_TRACKING
      {
        detail::track_meta old{};
        const bool taken = detail::track_get(
            detail::RIO_REQUEST_QUEUE_TRACK_TYPE,
            detail::socket_key(desc.socket.native), &old);
        (void)taken;
        OSPRIM_ASSERT(
            !taken, "osprim::rio_request_queue_create: the socket has one already");
      }
  #endif
      const status<rio_request_queue_create_result> s =
          detail::platform_rio_request_queue_create(desc, out);
  #if OSPRIM_TRACKING
      if (s.ok())
      {
        detail::track_meta m{};
        m.words[detail::RIO_RQ_META_RECEIVE_QUEUE] =
            detail::rio_key(*desc.receive_queue);
        m.words[detail::RIO_RQ_META_SEND_QUEUE] = detail::rio_key(*desc.send_queue);
        detail::track_open(
            detail::RIO_REQUEST_QUEUE_TRACK_TYPE,
            detail::socket_key(desc.socket.native), std::source_location::current(),
            &m);
        cq_add(
            m.words[detail::RIO_RQ_META_RECEIVE_QUEUE], detail::RIO_CQ_META_USERS,
            1);
        cq_add(
            m.words[detail::RIO_RQ_META_SEND_QUEUE], detail::RIO_CQ_META_USERS, 1);
      }
  #endif
      return s;
#else
      (void)desc;
      (void)out;
      return unsupported(
          rio_request_queue_create_result::RIO_REQUEST_QUEUE_CREATE_UNSUPPORTED);
#endif
    }

    status<rio_post_result> rio_request_queue_send(
        rio_request_queue& rq, const rio_datagram_send* records, size_t count,
        size_t& posted) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          records != nullptr || count == 0,
          "osprim::rio_request_queue_send: null records");
      for (size_t i = 0; i < count; ++i)
        OSPRIM_ASSERT(
            (records[i].data.size == 0 || data_valid(records[i].data))
                && meta_valid(records[i].meta) && records[i].to.reserved == 0
                && records[i].local.reserved == 0,
            "osprim::rio_request_queue_send: payload outside its region, meta "
            "misaligned or below RIO_DATAGRAM_OVERHEAD, or reserved not 0");
      posted = 0;
      const status<rio_post_result> s =
          detail::platform_rio_request_queue_send(rq, records, count, &posted);
  #if OSPRIM_TRACKING
      count_posted(
          detail::rio_state<detail::rio_request_queue_state>(rq)->send_queue,
          posted);
  #endif
      return s;
#else
      (void)rq;
      (void)records;
      (void)count;
      posted = 0;
      OSPRIM_ASSERT(false, "osprim::rio_request_queue_send: no queue can exist");
      return unsupported(rio_post_result::RIO_POST_SYSTEM_ERROR);
#endif
    }

    status<rio_post_result> rio_request_queue_receive(
        rio_request_queue& rq, const rio_datagram_receive* records, size_t count,
        size_t& posted) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          records != nullptr || count == 0,
          "osprim::rio_request_queue_receive: null records");
      for (size_t i = 0; i < count; ++i)
        OSPRIM_ASSERT(
            data_valid(records[i].data) && meta_valid(records[i].meta),
            "osprim::rio_request_queue_receive: empty payload, buffer outside "
            "its region, or meta misaligned or below RIO_DATAGRAM_OVERHEAD");
      posted = 0;
      const status<rio_post_result> s =
          detail::platform_rio_request_queue_receive(rq, records, count, &posted);
  #if OSPRIM_TRACKING
      count_posted(
          detail::rio_state<detail::rio_request_queue_state>(rq)->receive_queue,
          posted);
  #endif
      return s;
#else
      (void)rq;
      (void)records;
      (void)count;
      posted = 0;
      OSPRIM_ASSERT(false, "osprim::rio_request_queue_receive: no queue can exist");
      return unsupported(rio_post_result::RIO_POST_SYSTEM_ERROR);
#endif
    }

    void rio_datagram(
        const rio_buffer& meta, const rio_completion& c,
        datagram_receive& out) noexcept
    {
#if OSPRIM_OS_WINDOWS
      OSPRIM_ASSERT(
          meta_valid(meta),
          "osprim::rio_datagram: meta outside its region, misaligned or below "
          "RIO_DATAGRAM_OVERHEAD");
      detail::platform_rio_datagram(meta, c, out);
#else
      (void)meta;
      (void)c;
      (void)out;
      OSPRIM_ASSERT(false, "osprim::rio_datagram: no region can exist");
#endif
    }
  } // namespace v0_1
} // namespace osprim
