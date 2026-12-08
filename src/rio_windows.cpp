/*****************************************************************/ /**
 * @file   rio_windows.cpp
 * @brief  Registered I/O on Windows: the function table looked up by
 * socket initialization (socket_windows.cpp), RIO calls, and the meta
 * buffer of each request.
 *
 * - Meta layout (offsets from the meta buffer's start): the peer's address
 *   at 0 (a SOCKADDR_INET: 28 bytes, room for 32), the local address area
 *   at 32 (reserved: the arrival address comes as packet info in the
 *   control data, as for try-now receives), the flags at 64 (a DWORD,
 *   room for 8), the control data at 72 (RIO_CMSG_BUFFER: its 8-byte
 *   header, then up to 160 bytes of messages). Offsets are 8-byte aligned,
 *   as control messages need, since the meta buffer is.
 * - RIOSendEx / RIOReceiveEx take the payload, the addresses, the control
 *   data and the flags as separate buffers: the payload is the request's
 *   `data`, the others are slices of its `meta`, possibly in another
 *   region.
 * - Sends build their address and control data exactly as try-now sends
 *   (socket_datagram_send_header, then copied into the meta buffer); the
 *   source address goes as IP_PKTINFO / IPV6_PKTINFO (RIOSendEx refuses a
 *   local address: WSAEINVAL). Receives are decoded by
 *   socket_datagram_receive_finish, from a WSAMSG pointing at the meta
 *   buffer.
 * - Posting: every request is deferred (RIO_MSG_DEFER), then one commit
 *   (RIO_MSG_COMMIT_ONLY) per batch, also when the batch stopped early.
 *   WSAENOBUFS from a post means the request queue is full (measured,
 *   deferred or not): the batch stops there, OK.
 * - Results: a completion does not say whether it was a send or a
 *   receive. WSAEMSGSIZE with bytes is a truncated receive (it stores its
 *   whole capacity, at least one byte); without bytes it is a send larger
 *   than the protocol allows (measured). WSAEOPNOTSUPP is a segmentation
 *   refusal; WSAEINVAL stays SYSTEM_ERROR, since malformed control data
 *   and a missing destination give it too (measured).
 * - Wake: a completion queue created with a wake queue notifies its I/O
 *   completion port (RIO_IOCP_COMPLETION, key ASYNC_IO_KEY_RIO, the
 *   OVERLAPPED in the completion queue's state). RIONotify posts once per
 *   call, at once if completions are already queued; calling it again
 *   before that gives WSAEALREADY, counted as success.
 * - Request queue creation: WSAENOBUFS is reported as COMPLETION_QUEUE_FULL
 *   (Windows refuses a request queue whose maximum requests exceed the
 *   room left in its completion queues that way; room comes back once a
 *   socket is closed and its aborted requests are dequeued, asynchronously:
 *   within a millisecond of the close when nothing was in flight, measured).
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "rio_windows.cpp is for Windows only"
#endif

#include "socket_native.hpp"

#include <string.h>

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
      template<class R>
      status<R> fail(R r, int err) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_WIN32, static_cast<int32_t>(err)};
      }

      template<class R>
      status<R> fail(R r) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_NONE, 0};
      }

      constexpr uint32_t PEER_OFFSET    = 0;
      constexpr uint32_t FLAGS_OFFSET   = 64;
      constexpr uint32_t CONTROL_OFFSET = 72;
      constexpr uint32_t CONTROL_SIZE   = 168;
      constexpr uint32_t ADDRESS_SIZE   = sizeof(SOCKADDR_INET);
      constexpr uint32_t FLAGS_SIZE     = sizeof(DWORD);
      constexpr ULONG CONTROL_BASE      = RIO_CMSG_BASE_SIZE;

      static_assert(CONTROL_OFFSET + CONTROL_SIZE == RIO_DATAGRAM_OVERHEAD);
      static_assert(sizeof(SOCKADDR_INET) <= 32);
      static_assert(sizeof(detail::native_address) == sizeof(SOCKADDR_INET));
      static_assert(
          RIO_CMSG_BASE_SIZE + sizeof(detail::socket_receive_control)
          <= CONTROL_SIZE);
      static_assert(
          RIO_CMSG_BASE_SIZE + sizeof(detail::socket_send_control) <= CONTROL_SIZE);
      static_assert(CONTROL_OFFSET % alignof(WSACMSGHDR) == 0);
      static_assert(RIO_CMSG_BASE_SIZE % alignof(WSACMSGHDR) == 0);
      static_assert(RIO_MAX_CQ_SIZE == RIO_COMPLETION_QUEUE_CAPACITY_MAX);
      static_assert(
          sizeof(OVERLAPPED) <= sizeof(detail::rio_completion_queue_state::notify));

      using region_state = detail::rio_region_state;
      using cq_state     = detail::rio_completion_queue_state;
      using rq_state     = detail::rio_request_queue_state;

      /// @brief The RIO functions, null if the lookup failed (or osprim is
      /// not initialized: the table is then all zero).
      const RIO_EXTENSION_FUNCTION_TABLE* table() noexcept
      {
        const detail::socket_extensions& e = detail::socket_extensions_get();
        return e.rio_error == 0 && e.rio.RIOReceiveEx != nullptr ? &e.rio : nullptr;
      }

      int table_error() noexcept
      {
        return detail::socket_extensions_get().rio_error;
      }

      RIO_CQ cq_of(const rio_completion_queue& cq) noexcept
      {
        return static_cast<RIO_CQ>(detail::rio_state<cq_state>(cq)->cq);
      }

      RIO_BUF slice(const region_state* r, uint32_t offset, uint32_t size) noexcept
      {
        RIO_BUF b;
        b.BufferId = static_cast<RIO_BUFFERID>(r->id);
        b.Offset   = offset;
        b.Length   = size;
        return b;
      }

      PVOID context_of(uint64_t user) noexcept
      {
        OSPRIM_ASSERT(
            user <= UINTPTR_MAX,
            "osprim::rio_request_queue: user above 32 bits on 32-bit Windows");
        return reinterpret_cast<PVOID>(static_cast<uintptr_t>(user));
      }

      bool is_out_of_memory(int e) noexcept
      {
        return e == WSAENOBUFS || e == WSA_NOT_ENOUGH_MEMORY
               || e == ERROR_NO_SYSTEM_RESOURCES || e == ERROR_WORKING_SET_QUOTA
               || e == ERROR_NOT_ENOUGH_QUOTA || e == ERROR_COMMITMENT_LIMIT;
      }

      bool is_unreachable(LONG e) noexcept
      {
        return e == WSAENETUNREACH || e == WSAEHOSTUNREACH || e == WSAENETDOWN
               || e == WSAEHOSTDOWN || e == ERROR_NETWORK_UNREACHABLE
               || e == ERROR_HOST_UNREACHABLE;
      }

      /// @brief The result of a finished request.
      status<async_io_result> result_of(LONG e, ULONG bytes) noexcept
      {
        using R = async_io_result;
        if (e == 0)
          return {};
        if (e == WSAEMSGSIZE)
        {
          if (bytes != 0)
            return {}; // a truncated receive: MSG_TRUNC is in its flags
          return fail(R::ASYNC_IO_DATAGRAM_TOO_LARGE, e);
        }
        if (e == WSA_OPERATION_ABORTED)
          return fail(R::ASYNC_IO_CANCELED, e);
        if (e == WSAECONNRESET || e == ERROR_PORT_UNREACHABLE)
          return fail(
              R::ASYNC_IO_REFUSED, e); // connected: the peer's port is closed
        if (is_unreachable(e))
          return fail(R::ASYNC_IO_UNREACHABLE, e);
        if (e == WSAEACCES)
          return fail(R::ASYNC_IO_ACCESS_DENIED, e);
        if (e == WSAENOBUFS)
          return fail(R::ASYNC_IO_NO_RESOURCES, e);
        if (e == WSAEOPNOTSUPP)
          return fail(R::ASYNC_IO_SEGMENTATION_UNAVAILABLE, e);
        return fail(R::ASYNC_IO_SYSTEM_ERROR, e);
      }
    } // namespace

    namespace detail
    {
      /*****************************/
      /* REGIONS                   */
      /*****************************/

      status<rio_region_register_result> platform_rio_region_register(
          void* memory, uint32_t size, rio_region& out) noexcept
      {
        using R                               = rio_region_register_result;
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        if (t == nullptr)
          return fail(R::RIO_REGION_REGISTER_UNSUPPORTED, table_error());
        const RIO_BUFFERID id = t->RIORegisterBuffer(
            static_cast<PCHAR>(memory), static_cast<DWORD>(size));
        if (id == RIO_INVALID_BUFFERID)
        {
          const int e = ::WSAGetLastError();
          if (is_out_of_memory(e))
            return fail(R::RIO_REGION_REGISTER_OUT_OF_MEMORY, e);
          return fail(R::RIO_REGION_REGISTER_SYSTEM_ERROR, e);
        }
        region_state* s = rio_state<region_state>(out);
        s->start        = static_cast<unsigned char*>(memory);
        s->id           = id;
        s->size         = size;
        return {};
      }

      void platform_rio_region_deregister(rio_region& region) noexcept
      {
        table()->RIODeregisterBuffer(
            static_cast<RIO_BUFFERID>(rio_state<region_state>(region)->id));
      }

      /*****************************/
      /* COMPLETION QUEUES         */
      /*****************************/

      status<rio_completion_queue_create_result> platform_rio_completion_queue_create(
          const rio_completion_queue_desc& desc, rio_completion_queue& out) noexcept
      {
        using R                               = rio_completion_queue_create_result;
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        if (t == nullptr)
          return fail(R::RIO_COMPLETION_QUEUE_CREATE_UNSUPPORTED, table_error());
        cq_state* s = rio_state<cq_state>(out);
        ::memset(s, 0, sizeof(*s));
        s->wake = desc.wake != nullptr;
        RIO_NOTIFICATION_COMPLETION notify{};
        if (s->wake)
        {
          notify.Type            = RIO_IOCP_COMPLETION;
          notify.Iocp.IocpHandle = platform_async_io_port(*desc.wake);
          notify.Iocp.CompletionKey =
              reinterpret_cast<PVOID>(static_cast<uintptr_t>(ASYNC_IO_KEY_RIO));
          notify.Iocp.Overlapped = reinterpret_cast<OVERLAPPED*>(s->notify);
        }
        const RIO_CQ cq = t->RIOCreateCompletionQueue(
            static_cast<DWORD>(desc.capacity), s->wake ? &notify : nullptr);
        if (cq == RIO_INVALID_CQ)
        {
          const int e = ::WSAGetLastError();
          if (is_out_of_memory(e))
            return fail(R::RIO_COMPLETION_QUEUE_CREATE_NO_RESOURCES, e);
          return fail(R::RIO_COMPLETION_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
        s->cq = cq;
        return {};
      }

      void platform_rio_completion_queue_destroy(rio_completion_queue& cq) noexcept
      {
        // A notification already posted stays in the port: the wait never
        // reads its OVERLAPPED
        table()->RIOCloseCompletionQueue(cq_of(cq));
      }

      status<rio_arm_result> platform_rio_completion_queue_arm(
          rio_completion_queue& cq) noexcept
      {
        const INT e = table()->RIONotify(cq_of(cq));
        if (e == 0 || e == WSAEALREADY) // already armed: one packet will come
          return {};
        return fail(rio_arm_result::RIO_ARM_SYSTEM_ERROR, e);
      }

      size_t platform_rio_completion_queue_dequeue(
          rio_completion_queue& cq, rio_completion* out, size_t capacity) noexcept
      {
        constexpr ULONG BATCH = 64;
        RIORESULT results[BATCH];
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        const RIO_CQ q                        = cq_of(cq);
        size_t n                              = 0;
        while (n < capacity)
        {
          const size_t room = capacity - n;
          const ULONG ask   = room > BATCH ? BATCH : static_cast<ULONG>(room);
          const ULONG got   = t->RIODequeueCompletion(q, results, ask);
          if (got == RIO_CORRUPT_CQ)
          {
            OSPRIM_ASSERT(
                false,
                "osprim::rio_completion_queue_dequeue: corrupted queue (used by "
                "two threads at once, or overflowed)");
            return n;
          }
          for (ULONG i = 0; i < got; ++i)
          {
            const RIORESULT& r = results[i];
            out[n++]           = rio_completion{
                r.RequestContext, result_of(r.Status, r.BytesTransferred),
                static_cast<uint32_t>(r.BytesTransferred)};
          }
          if (got < ask)
            break;
        }
        return n;
      }

      /*****************************/
      /* REQUEST QUEUES            */
      /*****************************/

      status<rio_request_queue_create_result> platform_rio_request_queue_create(
          const rio_request_queue_desc& desc, rio_request_queue& out) noexcept
      {
        using R                               = rio_request_queue_create_result;
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        if (t == nullptr)
          return fail(R::RIO_REQUEST_QUEUE_CREATE_UNSUPPORTED, table_error());
        // One data buffer per request (the payload); the addresses and
        // control data are separate buffers of the same call
        const RIO_RQ rq = t->RIOCreateRequestQueue(
            static_cast<SOCKET>(desc.socket.native), desc.max_receives, 1,
            desc.max_sends, 1, cq_of(*desc.receive_queue), cq_of(*desc.send_queue),
            nullptr);
        if (rq == RIO_INVALID_RQ)
        {
          const int e = ::WSAGetLastError();
          if (e == WSAENOBUFS)
            return fail(R::RIO_REQUEST_QUEUE_CREATE_COMPLETION_QUEUE_FULL, e);
          if (is_out_of_memory(e))
            return fail(R::RIO_REQUEST_QUEUE_CREATE_NO_RESOURCES, e);
          return fail(R::RIO_REQUEST_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
        rq_state* s      = rio_state<rq_state>(out);
        s->rq            = rq;
        s->receive_queue = desc.receive_queue;
        s->send_queue    = desc.send_queue;
        s->socket        = desc.socket.native;
        s->family        = desc.socket.family;
        return {};
      }

      status<rio_post_result> platform_rio_request_queue_send(
          rio_request_queue& rq, const rio_datagram_send* records, size_t count,
          size_t* posted) noexcept
      {
        using R                               = rio_post_result;
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        const rq_state* s                     = rio_state<rq_state>(rq);
        const RIO_RQ q                        = static_cast<RIO_RQ>(s->rq);
        status<R> result{};
        size_t i = 0;
        for (; i < count; ++i)
        {
          const rio_datagram_send& r = records[i];
          datagram_send d{};
          d.to           = r.to;
          d.local        = r.local;
          d.ecn          = r.ecn;
          d.segment_size = r.segment_size;
          if (!datagram_fits_family(d, s->family))
          {
            result = fail(R::RIO_POST_WRONG_FAMILY);
            break;
          }
          // Built as a try-now send, then copied into the meta buffer
          WSAMSG m{};
          native_address address;
          WSABUF piece[1];
          socket_send_control control;
          socket_datagram_send_header(m, d, s->family, &address, piece, &control);
          const auto* meta     = rio_state<region_state>(*r.meta.region);
          unsigned char* start = meta->start + r.meta.offset;
          RIO_BUF to{};
          if (m.name != nullptr)
          {
            ::memcpy(start + PEER_OFFSET, &address, sizeof(address));
            to = slice(meta, r.meta.offset + PEER_OFFSET, ADDRESS_SIZE);
          }
          RIO_BUF ctl{};
          if (m.Control.len != 0)
          {
            const ULONG total = CONTROL_BASE + m.Control.len;
            RIO_CMSG_BUFFER head{};
            head.TotalLength = total;
            ::memcpy(start + CONTROL_OFFSET, &head, sizeof(head));
            ::memcpy(
                start + CONTROL_OFFSET + CONTROL_BASE, m.Control.buf, m.Control.len);
            ctl = slice(meta, r.meta.offset + CONTROL_OFFSET, total);
          }
          // An empty datagram goes without a data buffer (pData NULL, count
          // 0), the form RIO documents for UDP sockets
          RIO_BUF data{};
          const bool has_data = r.data.size != 0;
          if (has_data)
            data = slice(
                rio_state<region_state>(*r.data.region), r.data.offset, r.data.size);
          if (!t->RIOSendEx(
                  q, has_data ? &data : nullptr, has_data ? 1 : 0, nullptr,
                  m.name != nullptr ? &to : nullptr,
                  m.Control.len != 0 ? &ctl : nullptr, nullptr, RIO_MSG_DEFER,
                  context_of(r.user)))
          {
            const int e = ::WSAGetLastError();
            if (e != WSAENOBUFS) // full: stop here, OK
              result = fail(R::RIO_POST_SYSTEM_ERROR, e);
            break;
          }
        }
        *posted = i;
        if (i != 0 && !t->RIOSend(q, nullptr, 0, RIO_MSG_COMMIT_ONLY, nullptr)
            && result.ok())
          result = fail(R::RIO_POST_SYSTEM_ERROR, ::WSAGetLastError());
        return result;
      }

      status<rio_post_result> platform_rio_request_queue_receive(
          rio_request_queue& rq, const rio_datagram_receive* records, size_t count,
          size_t* posted) noexcept
      {
        using R                               = rio_post_result;
        const RIO_EXTENSION_FUNCTION_TABLE* t = table();
        const RIO_RQ q = static_cast<RIO_RQ>(rio_state<rq_state>(rq)->rq);
        status<R> result{};
        size_t i = 0;
        for (; i < count; ++i)
        {
          const rio_datagram_receive& r = records[i];
          const auto* meta              = rio_state<region_state>(*r.meta.region);
          unsigned char* start          = meta->start + r.meta.offset;
          // Cleared so that a field the OS leaves alone decodes as empty
          ::memset(start + PEER_OFFSET, 0, sizeof(ADDRESS_FAMILY));
          ::memset(start + FLAGS_OFFSET, 0, sizeof(DWORD));
          ::memset(start + CONTROL_OFFSET, 0, sizeof(RIO_CMSG_BUFFER));
          RIO_BUF remote = slice(meta, r.meta.offset + PEER_OFFSET, ADDRESS_SIZE);
          RIO_BUF ctl    = slice(meta, r.meta.offset + CONTROL_OFFSET, CONTROL_SIZE);
          RIO_BUF flags  = slice(meta, r.meta.offset + FLAGS_OFFSET, FLAGS_SIZE);
          RIO_BUF data   = slice(
              rio_state<region_state>(*r.data.region), r.data.offset, r.data.size);
          if (!t->RIOReceiveEx(
                  q, &data, 1, nullptr, &remote, &ctl, &flags, RIO_MSG_DEFER,
                  context_of(r.user)))
          {
            const int e = ::WSAGetLastError();
            if (e != WSAENOBUFS) // full: stop here, OK
              result = fail(R::RIO_POST_SYSTEM_ERROR, e);
            break;
          }
        }
        *posted = i;
        if (i != 0 && !t->RIOReceive(q, nullptr, 0, RIO_MSG_COMMIT_ONLY, nullptr)
            && result.ok())
          result = fail(R::RIO_POST_SYSTEM_ERROR, ::WSAGetLastError());
        return result;
      }

      void platform_rio_datagram(
          const rio_buffer& meta, const rio_completion& c,
          datagram_receive& out) noexcept
      {
        unsigned char* start =
            rio_state<region_state>(*meta.region)->start + meta.offset;
        native_address address;
        ::memcpy(&address, start + PEER_OFFSET, sizeof(address));
        WSAMSG m{};
        DWORD flags = 0;
        ::memcpy(&flags, start + FLAGS_OFFSET, sizeof(flags));
        m.dwFlags = flags;
        RIO_CMSG_BUFFER head;
        ::memcpy(&head, start + CONTROL_OFFSET, sizeof(head));
        if (head.TotalLength > CONTROL_BASE && head.TotalLength <= CONTROL_SIZE)
          m.Control = WSABUF{
              head.TotalLength - CONTROL_BASE,
              reinterpret_cast<char*>(start + CONTROL_OFFSET + CONTROL_BASE)};
        socket_datagram_receive_finish(m, address, c.transferred, false, &out);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
