/*****************************************************************/ /**
 * @file   async_io.cpp
 * @brief  Async I/O: argument checks, tracking and its Debug checks. The
 * backends live in async_io_windows.cpp (I/O completion ports) and
 * async_io_linux.cpp (io_uring). Android and Apple have none: creating a
 * queue returns UNSUPPORTED without a system call.
 *
 * Tracking:
 * - A queue is tracked as ASYNC_IO_QUEUE_TRACK_TYPE under a process-unique
 *   id (next_handle_id()), kept in the backend state: never destroying a
 *   queue is a leak.
 * - Attaching writes that id into the file's tracking metadata
 *   (FILE_META_QUEUE): attaching twice, and submitting on a file attached
 *   to another queue (or none), are caught on every platform. The word
 *   stays after the queue is destroyed, as the attachment does on Windows.
 * - Sockets get the same word (SOCKET_META_QUEUE), plus counts of their
 *   queued operations in flight: submission checks that at most one stream
 *   send and one stream receive (a readable wait counts as one) are in
 *   flight, socket_close() that none is. Counts are taken before the
 *   platform call and given back for the operations it did not start;
 *   waits give back the ones they return.
 * - An accepted socket is tracked by the wait that returns it, under the
 *   location of the submission (kept in the accept's native area).
 * - A multishot receive stays counted until its completion without `more`.
 * - A pool is tracked under its address (ASYNC_IO_POOL_TRACK_TYPE), with
 *   its queue's id and a count of its operations in flight; the queue's
 *   metadata counts its pools. Never destroying a pool is a leak;
 *   destroying it with operations in flight, destroying a queue before its
 *   pools, and using a pool of another queue are caught.
 * - The queue's metadata also counts the RIO completion queues that wake
 *   it (rio.cpp): destroying the queue before them is caught.
 *********************************************************************/
#include "internal.hpp"

#include <osprim/region.hpp>

namespace osprim
{
  inline namespace v0_1
  {
#if OSPRIM_OS_WINDOWS || OSPRIM_OS_LINUX

    namespace
    {
      /// @brief Only read by OSPRIM_ASSERT, which may be compiled out.
      [[maybe_unused]] bool is_stream(socket_handle s) noexcept
      {
        return s.kind == socket_kind::SOCKET_KIND_STREAM;
      }

      /// @brief The preconditions of one operation that need no tracking.
      void check_op(async_io_op_header& h) noexcept
      {
        using K = async_io_op_kind;
        switch (h.kind)
        {
        case K::ASYNC_IO_OP_READ:
        case K::ASYNC_IO_OP_WRITE:
        {
          const async_io_file_op& op = detail::async_io_file_op_of(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              op.size <= FILE_IO_MAX,
              "osprim::async_io_queue_submit: size above FILE_IO_MAX");
          OSPRIM_ASSERT(
              op.offset <= static_cast<uint64_t>(INT64_MAX) - op.size,
              "osprim::async_io_queue_submit: offset + size above INT64_MAX");
          OSPRIM_ASSERT(
              op.buffer != nullptr || op.size == 0,
              "osprim::async_io_queue_submit: null buffer");
          return;
        }
        case K::ASYNC_IO_OP_SEND_STREAM:
        {
          const auto& op = detail::async_io_op_as<async_io_stream_send_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              is_stream(op.socket),
              "osprim::async_io_queue_submit: stream send on a DATAGRAM socket");
          OSPRIM_ASSERT(
              op.count >= 1 && op.count <= SOCKET_GATHER_MAX,
              "osprim::async_io_queue_submit: stream send of 0 or more than "
              "SOCKET_GATHER_MAX buffers");
          OSPRIM_ASSERT(
              op.buffers != nullptr, "osprim::async_io_queue_submit: null buffers");
          return;
        }
        case K::ASYNC_IO_OP_RECEIVE_STREAM:
        {
          const auto& op = detail::async_io_op_as<async_io_stream_receive_op>(h);
          OSPRIM_ASSERT(
              is_stream(op.socket),
              "osprim::async_io_queue_submit: stream receive on a DATAGRAM socket");
          OSPRIM_ASSERT(
              op.count >= 1 && op.count <= SOCKET_GATHER_MAX,
              "osprim::async_io_queue_submit: stream receive of 0 or more than "
              "SOCKET_GATHER_MAX buffers");
          OSPRIM_ASSERT(
              op.buffers != nullptr, "osprim::async_io_queue_submit: null buffers");
          uint64_t room = 0;
          for (uint32_t i = 0; i < op.count && op.buffers != nullptr; ++i)
            room += op.buffers[i].size;
          OSPRIM_ASSERT(
              room != 0,
              "osprim::async_io_queue_submit: stream receive with no room (0 "
              "bytes would read as the end of the stream)");
          (void)room; // only read by OSPRIM_ASSERT, which may be compiled out
          return;
        }
        case K::ASYNC_IO_OP_SEND_DATAGRAM:
        {
          const auto& op = detail::async_io_op_as<async_io_datagram_send_op>(h);
          const datagram_send& r = op.datagram;
          OSPRIM_ASSERT(
              !is_stream(op.socket),
              "osprim::async_io_queue_submit: datagram send on a STREAM socket");
          OSPRIM_ASSERT(
              r.buffer_count <= SOCKET_GATHER_MAX,
              "osprim::async_io_queue_submit: more than SOCKET_GATHER_MAX buffers");
          OSPRIM_ASSERT(
              r.buffers != nullptr || r.buffer_count == 0,
              "osprim::async_io_queue_submit: null buffers");
          OSPRIM_ASSERT(
              r.to.reserved == 0 && r.local.reserved == 0,
              "osprim::async_io_queue_submit: reserved must be 0");
          OSPRIM_ASSERT(r.ecn <= 3, "osprim::async_io_queue_submit: ecn above 3");
          if (r.segment_size != 0)
          {
            uint64_t total = 0;
            for (uint32_t b = 0; b < r.buffer_count; ++b)
              total += r.buffers[b].size;
            OSPRIM_ASSERT(
                (total + r.segment_size - 1) / r.segment_size <= SOCKET_SEGMENTS_MAX,
                "osprim::async_io_queue_submit: more than SOCKET_SEGMENTS_MAX "
                "segments");
            (void)total; // only read by OSPRIM_ASSERT, which may be compiled out
          }
          return;
        }
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
        {
          const auto& op = detail::async_io_op_as<async_io_datagram_receive_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              !is_stream(op.socket),
              "osprim::async_io_queue_submit: datagram receive on a STREAM socket");
          return;
        }
        case K::ASYNC_IO_OP_CONNECT:
        {
          const auto& op = detail::async_io_op_as<async_io_connect_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              is_stream(op.socket),
              "osprim::async_io_queue_submit: connect on a DATAGRAM socket (use "
              "socket_connect(), which never waits for UDP)");
          OSPRIM_ASSERT(
              op.peer.reserved == 0,
              "osprim::async_io_queue_submit: reserved must be 0");
          return;
        }
        case K::ASYNC_IO_OP_ACCEPT:
        {
          const auto& op = detail::async_io_op_as<async_io_accept_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              is_stream(op.listener),
              "osprim::async_io_queue_submit: accept on a DATAGRAM socket");
          return;
        }
        case K::ASYNC_IO_OP_RECEIVE_STREAM_POOL:
        {
          const auto& op =
              detail::async_io_op_as<async_io_pool_stream_receive_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              is_stream(op.socket),
              "osprim::async_io_queue_submit: stream receive on a DATAGRAM socket");
          OSPRIM_ASSERT(
              op.pool != nullptr, "osprim::async_io_queue_submit: null pool");
          return;
        }
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL:
        {
          const auto& op =
              detail::async_io_op_as<async_io_pool_datagram_receive_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          OSPRIM_ASSERT(
              !is_stream(op.socket),
              "osprim::async_io_queue_submit: datagram receive on a STREAM socket");
          OSPRIM_ASSERT(
              op.pool != nullptr, "osprim::async_io_queue_submit: null pool");
          return;
        }
        case K::ASYNC_IO_OP_READABLE:
        {
          const auto& op = detail::async_io_op_as<async_io_readable_op>(h);
          (void)op; // only read by OSPRIM_ASSERT, which may be compiled out
          // A zero-byte receive on UDP would take a datagram and drop it
          OSPRIM_ASSERT(
              is_stream(op.socket),
              "osprim::async_io_queue_submit: readable wait on a DATAGRAM socket");
          return;
        }
        }
        OSPRIM_ASSERT(false, "osprim::async_io_queue_submit: invalid kind");
      }

  #if OSPRIM_TRACKING
      /// @brief Checks that `file` is attached to the queue `id`.
      void check_attached(file_handle file, uint64_t id) noexcept
      {
        detail::track_meta m{};
        if (!detail::track_get(
                detail::FILE_TRACK_TYPE, detail::file_key(file.native), &m))
          return;
        const uint64_t attached = m.words[detail::FILE_META_QUEUE];
        (void)attached; // only read by OSPRIM_ASSERT, which may be compiled out
        (void)id;
        OSPRIM_ASSERT(
            attached == id,
            "osprim::async_io_queue_submit: file not attached to this queue");
      }

      /// @brief Counts a socket operation in (`delta` 1, checking it
      /// against queue `id`) or out (`delta` -1) of the socket's tracking
      /// words.
      void socket_count(async_io_op_header& h, int delta, uint64_t id) noexcept
      {
        const socket_handle s = detail::async_io_socket_of(h);
        detail::track_meta m{};
        if (!detail::track_get(
                detail::SOCKET_TRACK_TYPE, detail::socket_key(s.native), &m))
          return;
        const bool send = h.kind == async_io_op_kind::ASYNC_IO_OP_SEND_STREAM;
        const bool receive =
            h.kind == async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM
            || h.kind == async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM_POOL
            || h.kind == async_io_op_kind::ASYNC_IO_OP_READABLE;
        if (delta > 0)
        {
          (void)id;
          OSPRIM_ASSERT(
              m.words[detail::SOCKET_META_QUEUE] == id,
              "osprim::async_io_queue_submit: socket not attached to this queue");
          OSPRIM_ASSERT(
              !send || m.words[detail::SOCKET_META_STREAM_SENDS] == 0,
              "osprim::async_io_queue_submit: a stream send is already in flight "
              "on this socket");
          OSPRIM_ASSERT(
              !receive || m.words[detail::SOCKET_META_STREAM_RECEIVES] == 0,
              "osprim::async_io_queue_submit: a stream receive is already in "
              "flight on this socket");
        }
        const uint64_t d = static_cast<uint64_t>(static_cast<int64_t>(delta));
        m.words[detail::SOCKET_META_IN_FLIGHT] += d;
        if (send)
          m.words[detail::SOCKET_META_STREAM_SENDS] += d;
        if (receive)
          m.words[detail::SOCKET_META_STREAM_RECEIVES] += d;
        detail::track_set_meta(
            detail::SOCKET_TRACK_TYPE, detail::socket_key(s.native), m);
      }

      /// @brief Counts a pooled receive in (`delta` 1, checking that its
      /// pool belongs to queue `id`) or out (`delta` -1) of its pool's
      /// tracking words.
      void pool_count(async_io_op_header& h, int delta, uint64_t id) noexcept
      {
        const async_io_pool* pool = detail::async_io_pool_of(h);
        if (pool == nullptr)
          return;
        detail::track_meta m{};
        if (!detail::track_get(
                detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(*pool),
                &m))
          return;
        (void)id;
        OSPRIM_ASSERT(
            delta < 0 || m.words[detail::POOL_META_QUEUE] == id,
            "osprim::async_io_queue_submit: pool of another queue");
        m.words[detail::POOL_META_IN_FLIGHT] +=
            static_cast<uint64_t>(static_cast<int64_t>(delta));
        detail::track_set_meta(
            detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(*pool), m);
      }

    #if OSPRIM_OS_LINUX
      /// @brief Adds `delta` to the pool count of queue `id` (pools exist
      /// on Linux only).
      void queue_pools_add(uint64_t id, int delta) noexcept
      {
        detail::track_meta m{};
        if (!detail::track_get(detail::ASYNC_IO_QUEUE_TRACK_TYPE, id, &m))
          return;
        m.words[detail::QUEUE_META_POOLS] +=
            static_cast<uint64_t>(static_cast<int64_t>(delta));
        detail::track_set_meta(detail::ASYNC_IO_QUEUE_TRACK_TYPE, id, m);
      }
    #endif
  #endif
    } // namespace

    status<async_io_queue_create_result> async_io_queue_create(
        const async_io_queue_desc& desc, async_io_queue& out,
        std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          desc.capacity >= 1 && desc.capacity <= ASYNC_IO_CAPACITY_MAX,
          "osprim::async_io_queue_create: capacity out of range");
      const uint64_t id = detail::next_handle_id();
      const status<async_io_queue_create_result> s =
          detail::platform_async_io_create(desc.capacity, id, out);
      if (s.ok())
        detail::track_open(detail::ASYNC_IO_QUEUE_TRACK_TYPE, id, loc);
      return s;
    }

    void async_io_queue_destroy(async_io_queue& q, std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          detail::platform_async_io_in_flight(q) == 0,
          "osprim::async_io_queue_destroy: operations still in flight");
  #if OSPRIM_TRACKING
      {
        detail::track_meta m{};
        if (detail::track_get(
                detail::ASYNC_IO_QUEUE_TRACK_TYPE, detail::platform_async_io_id(q),
                &m))
        {
          OSPRIM_ASSERT(
              m.words[detail::QUEUE_META_POOLS] == 0,
              "osprim::async_io_queue_destroy: pools not destroyed yet");
          OSPRIM_ASSERT(
              m.words[detail::QUEUE_META_RIO] == 0,
              "osprim::async_io_queue_destroy: RIO completion queues waking it "
              "not destroyed yet");
        }
      }
  #endif
      detail::track_close(
          detail::ASYNC_IO_QUEUE_TRACK_TYPE, detail::platform_async_io_id(q), loc);
      detail::platform_async_io_destroy(q);
    }

    status<async_io_attach_result> async_io_queue_attach(
        async_io_queue& q, file_handle file, std::source_location loc) noexcept
    {
      (void)loc;
  #if OSPRIM_TRACKING
      detail::track_meta m{};
      const bool tracked = detail::track_get(
          detail::FILE_TRACK_TYPE, detail::file_key(file.native), &m);
      OSPRIM_ASSERT(
          !tracked || m.words[detail::FILE_META_QUEUE] == 0,
          "osprim::async_io_queue_attach: file already attached to a queue");
  #endif
      const status<async_io_attach_result> s =
          detail::platform_async_io_attach(q, file.native);
  #if OSPRIM_TRACKING
      if (s.ok() && tracked)
      {
        m.words[detail::FILE_META_QUEUE] = detail::platform_async_io_id(q);
        detail::track_set_meta(
            detail::FILE_TRACK_TYPE, detail::file_key(file.native), m);
      }
  #endif
      return s;
    }

    status<async_io_attach_result> async_io_queue_attach_socket(
        async_io_queue& q, socket_handle socket, std::source_location loc) noexcept
    {
      (void)loc;
  #if OSPRIM_TRACKING
      detail::track_meta m{};
      const bool tracked = detail::track_get(
          detail::SOCKET_TRACK_TYPE, detail::socket_key(socket.native), &m);
      OSPRIM_ASSERT(
          !tracked || m.words[detail::SOCKET_META_QUEUE] == 0,
          "osprim::async_io_queue_attach_socket: socket already attached to a "
          "queue");
  #endif
      const status<async_io_attach_result> s =
          detail::platform_async_io_attach_socket(q, socket);
  #if OSPRIM_TRACKING
      if (s.ok() && tracked)
      {
        m.words[detail::SOCKET_META_QUEUE] = detail::platform_async_io_id(q);
        detail::track_set_meta(
            detail::SOCKET_TRACK_TYPE, detail::socket_key(socket.native), m);
      }
  #endif
      return s;
    }

    status<async_io_submit_result> async_io_queue_submit(
        async_io_queue& q, async_io_op_header* const* ops, size_t count,
        size_t& submitted, std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          ops != nullptr || count == 0, "osprim::async_io_queue_submit: null ops");
  #if OSPRIM_TRACKING
      const uint64_t id = detail::platform_async_io_id(q);
  #endif
      for (size_t i = 0; i < count; ++i)
      {
        OSPRIM_ASSERT(ops[i] != nullptr, "osprim::async_io_queue_submit: null op");
        async_io_op_header& h = *ops[i];
        check_op(h);
        if (h.kind == async_io_op_kind::ASYNC_IO_OP_ACCEPT)
          new (detail::async_io_op_as<async_io_accept_op>(h).native)
              std::source_location(loc);
  #if OSPRIM_TRACKING
        if (detail::async_io_is_pool_kind(h.kind))
          pool_count(h, 1, id);
        if (detail::async_io_is_socket_kind(h.kind))
          socket_count(h, 1, id);
        else
        {
          const async_io_file_op& op = detail::async_io_file_op_of(h);
          check_attached(op.file, id);
          detail::file_check_io(
              op.file, op.offset, op.buffer, op.size,
              h.kind == async_io_op_kind::ASYNC_IO_OP_WRITE);
        }
  #endif
      }
      submitted = 0;
      const status<async_io_submit_result> s =
          detail::platform_async_io_submit(q, ops, count, &submitted);
  #if OSPRIM_TRACKING
      // The operations not started are no longer counted
      for (size_t i = submitted; i < count; ++i)
      {
        if (detail::async_io_is_pool_kind(ops[i]->kind))
          pool_count(*ops[i], -1, id);
        if (detail::async_io_is_socket_kind(ops[i]->kind))
          socket_count(*ops[i], -1, id);
      }
  #endif
      return s;
    }

    status<async_io_wait_result> async_io_queue_wait(
        async_io_queue& q, async_io_completion* out, size_t capacity,
        size_t min_count, awake_instant deadline, size_t& count) noexcept
    {
      OSPRIM_ASSERT(
          min_count <= capacity,
          "osprim::async_io_queue_wait: min_count above capacity");
      OSPRIM_ASSERT(
          out != nullptr || capacity == 0, "osprim::async_io_queue_wait: null out");
      count                                = 0;
      const status<async_io_wait_result> s = detail::platform_async_io_wait(
          q, out, capacity, min_count, deadline, &count);
      for (size_t i = 0; i < count; ++i)
      {
        async_io_op_header& h = *out[i].op;
        if (!detail::async_io_is_socket_kind(h.kind) || out[i].more)
          continue; // a multishot receive goes on: still counted
  #if OSPRIM_TRACKING
        if (detail::async_io_is_pool_kind(h.kind))
          pool_count(h, -1, 0);
        socket_count(h, -1, 0);
  #endif
        if (h.kind == async_io_op_kind::ASYNC_IO_OP_ACCEPT && out[i].result.ok())
          detail::track_open(
              detail::SOCKET_TRACK_TYPE, detail::socket_key(out[i].accepted),
              *detail::async_io_accept_loc(
                  detail::async_io_op_as<async_io_accept_op>(h)));
      }
      return s;
    }

    void async_io_queue_cancel(async_io_queue& q, async_io_op_header& op) noexcept
    {
      detail::platform_async_io_cancel(q, op);
    }

    void async_io_queue_wake(async_io_queue& q) noexcept
    {
      detail::platform_async_io_wake(q);
    }

#else // No backend: no queue can exist

    status<async_io_queue_create_result> async_io_queue_create(
        const async_io_queue_desc& desc, async_io_queue& out,
        std::source_location loc) noexcept
    {
      (void)desc;
      (void)out;
      (void)loc;
      return {
          async_io_queue_create_result::ASYNC_IO_QUEUE_CREATE_UNSUPPORTED,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    void async_io_queue_destroy(async_io_queue& q, std::source_location loc) noexcept
    {
      (void)q;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_destroy: no queue can exist");
    }

    status<async_io_attach_result> async_io_queue_attach(
        async_io_queue& q, file_handle file, std::source_location loc) noexcept
    {
      (void)q;
      (void)file;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_attach: no queue can exist");
      return {
          async_io_attach_result::ASYNC_IO_ATTACH_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    status<async_io_attach_result> async_io_queue_attach_socket(
        async_io_queue& q, socket_handle socket, std::source_location loc) noexcept
    {
      (void)q;
      (void)socket;
      (void)loc;
      OSPRIM_ASSERT(
          false, "osprim::async_io_queue_attach_socket: no queue can exist");
      return {
          async_io_attach_result::ASYNC_IO_ATTACH_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    status<async_io_submit_result> async_io_queue_submit(
        async_io_queue& q, async_io_op_header* const* ops, size_t count,
        size_t& submitted, std::source_location loc) noexcept
    {
      (void)q;
      (void)ops;
      (void)count;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_submit: no queue can exist");
      submitted = 0;
      return {
          async_io_submit_result::ASYNC_IO_SUBMIT_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    status<async_io_wait_result> async_io_queue_wait(
        async_io_queue& q, async_io_completion* out, size_t capacity,
        size_t min_count, awake_instant deadline, size_t& count) noexcept
    {
      (void)q;
      (void)out;
      (void)capacity;
      (void)min_count;
      (void)deadline;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_wait: no queue can exist");
      count = 0;
      return {
          async_io_wait_result::ASYNC_IO_WAIT_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    void async_io_queue_cancel(async_io_queue& q, async_io_op_header& op) noexcept
    {
      (void)q;
      (void)op;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_cancel: no queue can exist");
    }

    void async_io_queue_wake(async_io_queue& q) noexcept
    {
      (void)q;
      OSPRIM_ASSERT(false, "osprim::async_io_queue_wake: no queue can exist");
    }

#endif

    /*****************************/
    /* BUFFER POOLS              */
    /*****************************/

    status<async_io_pool_create_result> async_io_pool_create(
        async_io_queue& q, const async_io_pool_desc& desc, async_io_pool& out,
        std::source_location loc) noexcept
    {
#if OSPRIM_OS_LINUX
      OSPRIM_ASSERT(
          desc.entries >= 1 && desc.entries <= ASYNC_IO_POOL_ENTRIES_MAX
              && (desc.entries & (desc.entries - 1)) == 0,
          "osprim::async_io_pool_create: entries not a power of two from 1 to "
          "ASYNC_IO_POOL_ENTRIES_MAX");
      OSPRIM_ASSERT(
          desc.ring_memory != nullptr
              && reinterpret_cast<uintptr_t>(desc.ring_memory) % region_granularity()
                     == 0,
          "osprim::async_io_pool_create: ring memory null or not aligned to "
          "region_granularity()");
      const status<async_io_pool_create_result> s =
          detail::platform_async_io_pool_create(q, desc, out);
      if (s.ok())
      {
        detail::track_meta m{};
        m.words[detail::POOL_META_QUEUE] = detail::platform_async_io_id(q);
        detail::track_open(
            detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(out), loc,
            &m);
  #if OSPRIM_TRACKING
        queue_pools_add(detail::platform_async_io_id(q), 1);
  #endif
      }
      return s;
#else
      (void)q;
      (void)desc;
      (void)out;
      (void)loc;
      return {
          async_io_pool_create_result::ASYNC_IO_POOL_CREATE_UNSUPPORTED,
          native_error_kind::NATIVE_ERROR_NONE, 0};
#endif
    }

    void async_io_pool_destroy(
        async_io_pool& pool, std::source_location loc) noexcept
    {
#if OSPRIM_OS_LINUX
  #if OSPRIM_TRACKING
      detail::track_meta m{};
      if (detail::track_get(
              detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(pool), &m))
      {
        OSPRIM_ASSERT(
            m.words[detail::POOL_META_IN_FLIGHT] == 0,
            "osprim::async_io_pool_destroy: operations using the pool still in "
            "flight");
        queue_pools_add(m.words[detail::POOL_META_QUEUE], -1);
      }
  #endif
      detail::track_close(
          detail::ASYNC_IO_POOL_TRACK_TYPE, detail::async_io_pool_key(pool), loc);
      detail::platform_async_io_pool_destroy(pool);
#else
      (void)pool;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::async_io_pool_destroy: no pool can exist");
#endif
    }

    void async_io_pool_provide(
        async_io_pool& pool, const async_io_pool_buffer* buffers,
        size_t count) noexcept
    {
#if OSPRIM_OS_LINUX
      OSPRIM_ASSERT(
          buffers != nullptr || count == 0,
          "osprim::async_io_pool_provide: null buffers");
      detail::platform_async_io_pool_provide(pool, buffers, count);
#else
      (void)pool;
      (void)buffers;
      (void)count;
      OSPRIM_ASSERT(false, "osprim::async_io_pool_provide: no pool can exist");
#endif
    }

    const void* async_io_pool_datagram(
        const void* buffer, uint32_t transferred, datagram_receive& out) noexcept
    {
#if OSPRIM_OS_LINUX
      OSPRIM_ASSERT(
          buffer != nullptr && transferred >= ASYNC_IO_POOL_DATAGRAM_OVERHEAD,
          "osprim::async_io_pool_datagram: not a pooled datagram");
      return detail::platform_async_io_pool_datagram(buffer, transferred, out);
#else
      (void)buffer;
      (void)transferred;
      (void)out;
      OSPRIM_ASSERT(false, "osprim::async_io_pool_datagram: no pool can exist");
      return nullptr;
#endif
    }
  } // namespace v0_1
} // namespace osprim
