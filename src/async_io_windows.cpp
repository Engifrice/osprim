/*****************************************************************/ /**
 * @file   async_io_windows.cpp
 * @brief  Async I/O on Windows: an I/O completion port per queue.
 *
 * - Attaching binds the file or socket to the port (CreateIoCompletionPort,
 *   key KEY_IO). The blocking calls of file_windows.cpp keep working on a
 *   file: their events carry the low bit, so no packet reaches the port.
 *   The try-now calls of socket_windows.cpp are not overlapped: they queue
 *   no packet either.
 * - An operation's OVERLAPPED lives in async_io_op_header::native, with no event:
 *   the kernel queues a packet when it completes. Successes during
 *   submission queue one too (FILE_SKIP_COMPLETION_PORT_ON_SUCCESS is never
 *   set: it would change the file object for every user).
 * - Failures during submission queue nothing: the library posts the packet
 *   itself (KEY_FAILED, the Win32 error in OVERLAPPED::Internal), so every
 *   operation completes through the port. An operation osprim refuses
 *   before any system call (WRONG_FAMILY) is posted with KEY_REJECTED, the
 *   result in OVERLAPPED::Internal and no native code.
 * - Results come from GetOverlappedResult for files and
 *   WSAGetOverlappedResult for sockets (no system call: they read the
 *   OVERLAPPED), which map the NTSTATUS to the Win32 or Winsock error the
 *   blocking calls report. End of file is OK with 0 bytes,
 *   ERROR_OPERATION_ABORTED is CANCELED.
 * - Sockets: WSASend, WSARecv (their buffer arrays are copied during the
 *   call: they live on submit's stack), WSASendMsg and WSARecvMsg (the
 *   WSAMSG, address and control data in the operation's native area: the
 *   receive writes them back), ConnectEx and AcceptEx (extension functions
 *   looked up by initialize()). Overlapped calls ignore the sockets'
 *   non-blocking mode.
 * - Connect: ConnectEx refuses an unbound socket (WSAEINVAL); osprim then
 *   binds it to the family's wildcard address, port 0, and calls again.
 *   The wait sets SO_UPDATE_CONNECT_CONTEXT, without which
 *   getpeername and shutdown fail.
 * - Accept: submission creates the new socket (the listener's family,
 *   overlapped, not inherited); the wait sets SO_UPDATE_ACCEPT_CONTEXT and
 *   FIONBIO, reads the peer with GetAcceptExSockaddrs, and closes the
 *   socket when the accept failed.
 * - Wakes are packets with KEY_WAKE, coalesced by a pending flag cleared
 *   by the owner after it takes the packet: a wake sent in between finds
 *   the flag still set and is covered by the wait that is returning.
 * - An armed RIO completion queue posts one packet with ASYNC_IO_KEY_RIO
 *   (rio_windows.cpp): an early return like a wake, with no flag (RIO
 *   posts once per arming) and no operation behind it.
 * - GetQueuedCompletionStatusEx takes milliseconds: the remaining time is
 *   rounded up, and a timeout is reported only once the awake clock has
 *   reached the deadline, after one last poll without waiting (packets
 *   already queued are collected). The wait can end a little early (timer ticks):
 *   the remaining time is then waited again, so an early timer is never an
 *   early return.
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "async_io_windows.cpp is for Windows only"
#endif

#include "nt.hpp"
#include "socket_native.hpp"
#include "win32.hpp"

#include <atomic>
#include <new>

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
      template<class R>
      status<R> fail(R r, DWORD err) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_WIN32, static_cast<int32_t>(err)};
      }

      template<class R>
      status<R> fail(R r) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_NONE, 0};
      }

      /// @brief Packets from the kernel, for attached files.
      constexpr ULONG_PTR KEY_IO = 0;
      /// @brief Posted by submission: the operation failed to start, the
      /// Win32 error is in OVERLAPPED::Internal.
      constexpr ULONG_PTR KEY_FAILED = 1;
      /// @brief Posted by async_io_queue_wake().
      constexpr ULONG_PTR KEY_WAKE = 2;
      /// @brief Posted by submission: osprim refused the operation, the
      /// async_io_result in OVERLAPPED::Internal.
      constexpr ULONG_PTR KEY_REJECTED = 3;
      static_assert(
          detail::ASYNC_IO_KEY_RIO > KEY_REJECTED,
          "the RIO notification key (rio_windows.cpp) must differ from these");

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
  #define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif

      /// @brief Room AcceptEx needs per address (the largest address plus
      /// 16 bytes).
      constexpr DWORD ACCEPT_ADDRESS_SIZE = sizeof(sockaddr_in6) + 16;

      /// @brief A datagram send's native area (the pieces are on submit's
      /// stack: WSASendMsg copies them).
      struct datagram_send_native
      {
        WSAMSG m;
        detail::native_address address;
        detail::socket_send_control control;
      };
      /// @brief A datagram receive's native area.
      struct datagram_receive_native
      {
        WSAMSG m;
        WSABUF piece;
        detail::native_address address;
        detail::socket_receive_control control;
      };
      /// @brief An accept's native area, after the submission location.
      struct accept_native
      {
        SOCKET socket;
        char addresses[2 * ACCEPT_ADDRESS_SIZE];
      };

      static_assert(
          sizeof(datagram_send_native) <= ASYNC_IO_DATAGRAM_SEND_NATIVE_SIZE);
      static_assert(
          sizeof(datagram_receive_native) <= ASYNC_IO_DATAGRAM_RECEIVE_NATIVE_SIZE);
      static_assert(
          detail::ASYNC_IO_ACCEPT_LOC_SIZE + sizeof(accept_native)
          <= ASYNC_IO_ACCEPT_NATIVE_SIZE);

      template<class T>
      T* native_of(unsigned char* native) noexcept
      {
        return std::launder(reinterpret_cast<T*>(native));
      }

      accept_native* accept_native_of(async_io_accept_op& op) noexcept
      {
        return native_of<accept_native>(
            op.native + detail::ASYNC_IO_ACCEPT_LOC_SIZE);
      }

      SOCKET as_socket(native_socket_t n) noexcept
      {
        return static_cast<SOCKET>(n);
      }

      /// @brief FileModeInformation flag of handles opened for synchronous
      /// I/O, alongside NT_FILE_SYNCHRONOUS_IO_NONALERT.
      constexpr ULONG NT_FILE_SYNCHRONOUS_IO_ALERT = 0x00000010;

      /// @brief Packets taken per GetQueuedCompletionStatusEx call.
      constexpr ULONG ENTRY_BATCH = 64;

      /// @brief The backend state in async_io_queue::native.
      struct iocp_queue
      {
        HANDLE port;
        uint64_t id;
        uint32_t capacity;
        /// @brief Submitted and not yet returned by a wait (owner only)
        uint32_t in_flight;
        /// @brief 1 while a KEY_WAKE packet is queued
        std::atomic<uint32_t> wake_pending;
      };

      static_assert(sizeof(OVERLAPPED) <= ASYNC_IO_OP_NATIVE_SIZE);
      static_assert(alignof(OVERLAPPED) <= 8);

      iocp_queue* state(async_io_queue& q) noexcept
      {
        return detail::async_io_state<iocp_queue>(q);
      }

      OVERLAPPED* overlapped_of(async_io_op_header& op) noexcept
      {
        return std::launder(reinterpret_cast<OVERLAPPED*>(op.native));
      }

      HANDLE as_handle(native_file_t n) noexcept
      {
        return static_cast<HANDLE>(n);
      }

      bool is_io_error(DWORD e) noexcept
      {
        return e == ERROR_CRC || e == ERROR_IO_DEVICE || e == ERROR_READ_FAULT
               || e == ERROR_WRITE_FAULT || e == ERROR_GEN_FAILURE
               || e == ERROR_SECTOR_NOT_FOUND || e == ERROR_DEVICE_HARDWARE_ERROR
               || e == ERROR_NOT_READY;
      }

      bool is_no_space(DWORD e) noexcept
      {
        return e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL
               || e == ERROR_DISK_QUOTA_EXCEEDED;
      }

      bool is_reset(DWORD e) noexcept
      {
        return e == WSAECONNRESET || e == WSAECONNABORTED || e == WSAENETRESET
               || e == ERROR_NETNAME_DELETED || e == ERROR_CONNECTION_ABORTED;
      }

      bool is_unreachable(DWORD e) noexcept
      {
        return e == WSAENETUNREACH || e == WSAEHOSTUNREACH || e == WSAENETDOWN
               || e == WSAEHOSTDOWN || e == ERROR_NETWORK_UNREACHABLE
               || e == ERROR_HOST_UNREACHABLE;
      }

      bool is_timeout(DWORD e) noexcept
      {
        return e == WSAETIMEDOUT || e == ERROR_SEM_TIMEOUT;
      }

      /// @brief The result of an operation that failed with `e`, mapped as
      /// the matching blocking or try-now call maps it.
      status<async_io_result> op_error(async_io_op_header& h, DWORD e) noexcept
      {
        using R = async_io_result;
        using K = async_io_op_kind;
        if (e == ERROR_OPERATION_ABORTED)
          return fail(R::ASYNC_IO_CANCELED, e);
        switch (h.kind)
        {
        case K::ASYNC_IO_OP_READ:
        case K::ASYNC_IO_OP_WRITE:
          if (is_no_space(e))
            return fail(R::ASYNC_IO_NO_SPACE, e);
          if (e == ERROR_FILE_TOO_LARGE)
            return fail(R::ASYNC_IO_FILE_TOO_LARGE, e);
          if (is_io_error(e))
            return fail(R::ASYNC_IO_IO_ERROR, e);
          if (e == ERROR_INVALID_PARAMETER)
            return fail(R::ASYNC_IO_MISALIGNED, e);
          break;
        case K::ASYNC_IO_OP_SEND_STREAM:
          if (is_reset(e) || is_timeout(e))
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          break;
        case K::ASYNC_IO_OP_RECEIVE_STREAM:
        case K::ASYNC_IO_OP_READABLE:
          if (is_reset(e))
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          if (is_timeout(e))
            return fail(R::ASYNC_IO_TIMED_OUT, e);
          break;
        case K::ASYNC_IO_OP_SEND_DATAGRAM:
        {
          const bool segmented = detail::async_io_op_as<async_io_datagram_send_op>(h)
                                     .datagram.segment_size
                                 != 0;
          if (segmented && (e == WSAEOPNOTSUPP || e == WSAEINVAL))
            return fail(R::ASYNC_IO_SEGMENTATION_UNAVAILABLE, e);
          if (e == WSAEMSGSIZE)
            return fail(R::ASYNC_IO_DATAGRAM_TOO_LARGE, e);
          if (is_unreachable(e))
            return fail(R::ASYNC_IO_UNREACHABLE, e);
          if (e == WSAEACCES)
            return fail(R::ASYNC_IO_ACCESS_DENIED, e);
          if (e == WSAENOBUFS)
            return fail(R::ASYNC_IO_NO_RESOURCES, e);
          if (e == WSAECONNRESET || e == ERROR_PORT_UNREACHABLE)
            return fail(
                R::ASYNC_IO_REFUSED, e); // connected: the peer's port is closed
          break;
        }
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
          if (e == WSAECONNRESET || e == ERROR_PORT_UNREACHABLE)
            return fail(
                R::ASYNC_IO_REFUSED, e); // connected: the peer's port is closed
          break;
        case K::ASYNC_IO_OP_CONNECT:
          if (e == WSAECONNREFUSED || e == ERROR_CONNECTION_REFUSED)
            return fail(R::ASYNC_IO_REFUSED, e);
          if (is_unreachable(e))
            return fail(R::ASYNC_IO_UNREACHABLE, e);
          if (is_timeout(e))
            return fail(R::ASYNC_IO_TIMED_OUT, e);
          if (e == WSAEADDRNOTAVAIL || e == WSAEADDRINUSE)
            return fail(R::ASYNC_IO_ADDRESS_UNAVAILABLE, e);
          if (e == WSAEACCES)
            return fail(R::ASYNC_IO_ACCESS_DENIED, e);
          if (e == WSAEAFNOSUPPORT)
            return fail(R::ASYNC_IO_WRONG_FAMILY, e);
          break;
        case K::ASYNC_IO_OP_ACCEPT:
          if (is_reset(e))
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          if (e == WSAEMFILE)
            return fail(R::ASYNC_IO_TOO_MANY_OPEN, e);
          if (e == WSAENOBUFS)
            return fail(R::ASYNC_IO_NO_RESOURCES, e);
          break;
        case K::ASYNC_IO_OP_RECEIVE_STREAM_POOL:
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL:
          break; // no pool exists on Windows: never submitted
        }
        return fail(R::ASYNC_IO_SYSTEM_ERROR, e);
      }

      /// @brief The handle an operation was issued on (the listener for an
      /// accept).
      HANDLE target_of(async_io_op_header& op) noexcept
      {
        if (detail::async_io_is_socket_kind(op.kind))
          return reinterpret_cast<HANDLE>(
              as_socket(detail::async_io_socket_of(op).native));
        return as_handle(detail::async_io_file_op_of(op).file.native);
      }

      /// @brief Finishes a socket operation the kernel completed with `e`
      /// (0: success) and `n` bytes, into `c`.
      void finish_socket(
          async_io_completion& c, async_io_op_header& op, DWORD e, DWORD n) noexcept
      {
        using K = async_io_op_kind;
        switch (op.kind)
        {
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
        {
          auto& d = detail::async_io_op_as<async_io_datagram_receive_op>(op);
          auto* r = native_of<datagram_receive_native>(d.native);
          if (e == 0
              || e == WSAEMSGSIZE) // larger than the buffer: filled, rest lost
          {
            const size_t size = e == 0 ? n : d.datagram.capacity;
            detail::socket_datagram_receive_finish(
                r->m, r->address, size, e != 0, &d.datagram);
            c.transferred = static_cast<uint32_t>(size);
            return;
          }
          break;
        }
        case K::ASYNC_IO_OP_CONNECT:
        {
          auto& cn = detail::async_io_op_as<async_io_connect_op>(op);
          if (e == WSAEISCONN)
            return; // connected already: OK, as for socket_connect()
          if (e == 0
              && ::setsockopt(
                     as_socket(cn.socket.native), SOL_SOCKET,
                     SO_UPDATE_CONNECT_CONTEXT, nullptr, 0)
                     != 0)
            e = static_cast<DWORD>(::WSAGetLastError());
          if (e == 0)
            return;
          break;
        }
        case K::ASYNC_IO_OP_ACCEPT:
        {
          auto& a               = detail::async_io_op_as<async_io_accept_op>(op);
          accept_native* x      = accept_native_of(a);
          const SOCKET listener = as_socket(a.listener.native);
          u_long non_blocking   = 1;
          if (e == 0
              && ::setsockopt(
                     x->socket, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                     reinterpret_cast<const char*>(&listener), sizeof(listener))
                     != 0)
            e = static_cast<DWORD>(::WSAGetLastError());
          if (e == 0 && ::ioctlsocket(x->socket, FIONBIO, &non_blocking) != 0)
            e = static_cast<DWORD>(::WSAGetLastError());
          if (e != 0)
          {
            if (x->socket != INVALID_SOCKET)
              ::closesocket(x->socket);
            break;
          }
          sockaddr* local  = nullptr;
          sockaddr* remote = nullptr;
          INT local_size   = 0;
          INT remote_size  = 0;
          detail::socket_extensions_get().get_accept_ex_sockaddrs(
              x->addresses, 0, ACCEPT_ADDRESS_SIZE, ACCEPT_ADDRESS_SIZE, &local,
              &local_size, &remote, &remote_size);
          detail::native_address peer{};
          if (remote != nullptr && remote_size > 0
              && static_cast<size_t>(remote_size) <= sizeof(peer))
            ::memcpy(&peer, remote, static_cast<size_t>(remote_size));
          if (!detail::endpoint_from_native(peer, &a.peer))
            a.peer = ip_endpoint{};
          c.accepted = static_cast<native_socket_t>(x->socket);
          return;
        }
        default:
          if (e == 0)
          {
            c.transferred = n;
            return;
          }
          c.transferred = n; // what a cancelled or failed transfer moved
          break;
        }
        c.result = op_error(op, e);
      }

      /// @brief The completion of an operation taken from the port.
      async_io_completion complete(
          async_io_op_header& op, ULONG_PTR key, DWORD bytes) noexcept
      {
        async_io_completion c{};
        c.op           = &op;
        OVERLAPPED* ov = overlapped_of(op);
        if (key == KEY_REJECTED)
        {
          c.result = fail(static_cast<async_io_result>(ov->Internal));
          return c;
        }
        if (detail::async_io_is_socket_kind(op.kind))
        {
          DWORD e = 0;
          DWORD n = 0;
          if (key == KEY_FAILED)
            e = static_cast<DWORD>(ov->Internal);
          else
          {
            DWORD flags = 0;
            if (!::WSAGetOverlappedResult(
                    as_socket(detail::async_io_socket_of(op).native), ov, &n, FALSE,
                    &flags))
              e = static_cast<DWORD>(::WSAGetLastError());
          }
          finish_socket(c, op, e, n);
          return c;
        }
        DWORD e = 0;
        if (key == KEY_FAILED)
          e = static_cast<DWORD>(ov->Internal);
        else
        {
          const async_io_file_op& f = detail::async_io_file_op_of(op);
          DWORD n                   = 0;
          if (::GetOverlappedResult(as_handle(f.file.native), ov, &n, FALSE))
          {
            c.transferred = n;
            return c;
          }
          e             = ::GetLastError();
          c.transferred = bytes; // what a cancelled transfer moved
        }
        if (e == ERROR_HANDLE_EOF)
        {
          c.transferred = 0; // reading at or past the end: OK, 0 bytes
          return c;
        }
        c.result = op_error(op, e);
        return c;
      }

      /// @return 0 if a Winsock call returning `r` started (or finished)
      /// its operation: the kernel queues a packet. Else the error.
      DWORD started(int r) noexcept
      {
        if (r == 0)
          return 0;
        const int e = ::WSAGetLastError();
        return e == WSA_IO_PENDING ? 0 : static_cast<DWORD>(e);
      }

      /// @return 0 if a BOOL extension call returning `ok` started (or
      /// finished) its operation. Else the error.
      DWORD started_bool(BOOL ok) noexcept
      {
        return started(ok ? 0 : SOCKET_ERROR);
      }

      /// @brief Starts one operation on `ov` (fresh).
      /// @return 0 if the kernel will queue its packet, else the error of a
      /// start that failed (no packet queued)
      DWORD start(async_io_op_header& h, OVERLAPPED* ov) noexcept
      {
        using K                            = async_io_op_kind;
        const detail::socket_extensions& x = detail::socket_extensions_get();
        switch (h.kind)
        {
        case K::ASYNC_IO_OP_READ:
        case K::ASYNC_IO_OP_WRITE:
        {
          async_io_file_op& op = detail::async_io_file_op_of(h);
          ov->Offset           = static_cast<DWORD>(op.offset);
          ov->OffsetHigh       = static_cast<DWORD>(op.offset >> 32);
          const HANDLE f       = as_handle(op.file.native);
          const BOOL ok = h.kind == K::ASYNC_IO_OP_READ
                              ? ::ReadFile(f, op.buffer, op.size, nullptr, ov)
                              : ::WriteFile(f, op.buffer, op.size, nullptr, ov);
          if (ok)
            return 0;
          const DWORD e = ::GetLastError();
          return e == ERROR_IO_PENDING ? 0 : e;
        }
        case K::ASYNC_IO_OP_SEND_STREAM:
        {
          auto& op = detail::async_io_op_as<async_io_stream_send_op>(h);
          WSABUF pieces[SOCKET_GATHER_MAX];
          for (uint32_t b = 0; b < op.count; ++b)
            pieces[b] = WSABUF{
                op.buffers[b].size,
                const_cast<char*>(static_cast<const char*>(op.buffers[b].data))};
          return started(
              ::WSASend(
                  as_socket(op.socket.native), pieces, op.count, nullptr, 0, ov,
                  nullptr));
        }
        case K::ASYNC_IO_OP_RECEIVE_STREAM:
        {
          auto& op = detail::async_io_op_as<async_io_stream_receive_op>(h);
          WSABUF pieces[SOCKET_GATHER_MAX];
          for (uint32_t b = 0; b < op.count; ++b)
            pieces[b] =
                WSABUF{op.buffers[b].size, static_cast<char*>(op.buffers[b].data)};
          DWORD flags = 0;
          return started(
              ::WSARecv(
                  as_socket(op.socket.native), pieces, op.count, nullptr, &flags, ov,
                  nullptr));
        }
        case K::ASYNC_IO_OP_READABLE:
        {
          // A zero-byte receive: completes once data, the end of the stream
          // or an error is waiting, and copies nothing
          auto& op    = detail::async_io_op_as<async_io_readable_op>(h);
          WSABUF none = {0, nullptr};
          DWORD flags = 0;
          return started(
              ::WSARecv(
                  as_socket(op.socket.native), &none, 1, nullptr, &flags, ov,
                  nullptr));
        }
        case K::ASYNC_IO_OP_SEND_DATAGRAM:
        {
          auto& op = detail::async_io_op_as<async_io_datagram_send_op>(h);
          auto* n  = new (op.native) datagram_send_native{};
          WSABUF pieces[SOCKET_GATHER_MAX];
          detail::socket_datagram_send_header(
              n->m, op.datagram, op.socket.family, &n->address, pieces, &n->control);
          return started(
              ::WSASendMsg(
                  as_socket(op.socket.native), &n->m, 0, nullptr, ov, nullptr));
        }
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
        {
          auto& op = detail::async_io_op_as<async_io_datagram_receive_op>(h);
          if (x.recv_msg == nullptr)
            return static_cast<DWORD>(x.recv_msg_error);
          auto* n = new (op.native) datagram_receive_native{};
          detail::socket_datagram_receive_header(
              n->m, op.datagram, &n->address, &n->piece, &n->control);
          return started(
              x.recv_msg(as_socket(op.socket.native), &n->m, nullptr, ov, nullptr));
        }
        case K::ASYNC_IO_OP_CONNECT:
        {
          auto& op = detail::async_io_op_as<async_io_connect_op>(h);
          if (x.connect_ex == nullptr)
            return static_cast<DWORD>(x.tcp_error);
          const SOCKET sock = as_socket(op.socket.native);
          detail::native_address a;
          const int size = detail::endpoint_to_native(op.peer, op.socket.family, &a);
          DWORD e        = started_bool(
              x.connect_ex(sock, &a.base, size, nullptr, 0, nullptr, ov));
          if (e != WSAEINVAL)
            return e;
          // Unbound (connect binds implicitly elsewhere): the wildcard
          // address of the family, any port, then once more
          ip_endpoint any{};
          if (op.socket.family == socket_family::SOCKET_FAMILY_IPV4_ONLY)
          {
            any.address[10] = 0xff;
            any.address[11] = 0xff;
          }
          detail::native_address b;
          const int bsize = detail::endpoint_to_native(any, op.socket.family, &b);
          if (::bind(sock, &b.base, bsize) != 0)
            return e; // bound already: WSAEINVAL meant something else
          return started_bool(
              x.connect_ex(sock, &a.base, size, nullptr, 0, nullptr, ov));
        }
        case K::ASYNC_IO_OP_ACCEPT:
        {
          auto& op = detail::async_io_op_as<async_io_accept_op>(h);
          auto* n =
              new (op.native + detail::ASYNC_IO_ACCEPT_LOC_SIZE) accept_native{};
          n->socket = INVALID_SOCKET;
          if (x.accept_ex == nullptr)
            return static_cast<DWORD>(x.tcp_error);
          n->socket = ::WSASocketW(
              detail::native_family(op.listener.family), SOCK_STREAM, IPPROTO_TCP,
              nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
          if (n->socket == INVALID_SOCKET)
            return static_cast<DWORD>(::WSAGetLastError());
          DWORD unused  = 0;
          const DWORD e = started_bool(x.accept_ex(
              as_socket(op.listener.native), n->socket, n->addresses, 0,
              ACCEPT_ADDRESS_SIZE, ACCEPT_ADDRESS_SIZE, &unused, ov));
          if (e != 0)
          {
            ::closesocket(n->socket);
            n->socket = INVALID_SOCKET;
          }
          return e;
        }
        case K::ASYNC_IO_OP_RECEIVE_STREAM_POOL:
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL:
          break; // no pool exists on Windows: never submitted
        }
        return ERROR_INVALID_PARAMETER;
      }

      /// @brief Milliseconds from now until `deadline`, rounded up.
      /// @return false if the deadline has passed
      bool timeout_ms(awake_instant deadline, DWORD* out) noexcept
      {
        if (deadline.is_forever())
        {
          *out = INFINITE;
          return true;
        }
        const awake_instant now = awake_now();
        if (now >= deadline)
          return false;
        const int64_t remaining = deadline.ns - now.ns; // > 0, no overflow
        const int64_t ms = remaining / 1000000 + (remaining % 1000000 != 0 ? 1 : 0);
        // INFINITE is 0xFFFFFFFF: stay just below (about 49.7 days)
        *out = ms >= static_cast<int64_t>(INFINITE) ? INFINITE - 1
                                                    : static_cast<DWORD>(ms);
        return true;
      }
    } // namespace

    namespace detail
    {
      status<async_io_queue_create_result> platform_async_io_create(
          uint32_t capacity, uint64_t id, async_io_queue& q) noexcept
      {
        const HANDLE port =
            ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (port == nullptr)
          return fail(
              async_io_queue_create_result::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR,
              ::GetLastError());
        iocp_queue* s = new (q.native) iocp_queue();
        s->port       = port;
        s->id         = id;
        s->capacity   = capacity;
        s->in_flight  = 0;
        s->wake_pending.store(0, std::memory_order_relaxed);
        return {};
      }

      void platform_async_io_destroy(async_io_queue& q) noexcept
      {
        iocp_queue* s = state(q);
        ::CloseHandle(s->port); // a queued wake packet goes with it
        s->~iocp_queue();
      }

      uint64_t platform_async_io_id(async_io_queue& q) noexcept
      {
        return state(q)->id;
      }

      void* platform_async_io_port(async_io_queue& q) noexcept
      {
        return state(q)->port;
      }

      uint32_t platform_async_io_in_flight(async_io_queue& q) noexcept
      {
        return state(q)->in_flight;
      }

      status<async_io_attach_result> platform_async_io_attach(
          async_io_queue& q, native_file_t file) noexcept
      {
        using R        = async_io_attach_result;
        const HANDLE h = as_handle(file);
        if (g_nt.query_information_file != nullptr)
        {
          ULONG mode = 0;
          nt_io_status_block iosb{};
          if (g_nt.query_information_file(
                  h, &iosb, &mode, sizeof(mode), NT_FILE_MODE_INFORMATION)
                  >= 0
              && (mode
                  & (NT_FILE_SYNCHRONOUS_IO_ALERT | NT_FILE_SYNCHRONOUS_IO_NONALERT))
                     != 0)
            return fail(R::ASYNC_IO_ATTACH_NOT_OVERLAPPED);
        }
        if (::CreateIoCompletionPort(h, state(q)->port, KEY_IO, 0) == nullptr)
          return fail(R::ASYNC_IO_ATTACH_SYSTEM_ERROR, ::GetLastError());
        return {};
      }

      status<async_io_attach_result> platform_async_io_attach_socket(
          async_io_queue& q, socket_handle socket) noexcept
      {
        const HANDLE h = reinterpret_cast<HANDLE>(as_socket(socket.native));
        if (::CreateIoCompletionPort(h, state(q)->port, KEY_IO, 0) == nullptr)
          return fail(
              async_io_attach_result::ASYNC_IO_ATTACH_SYSTEM_ERROR,
              ::GetLastError());
        return {};
      }

      /// @brief How a refused completion post is reported: for now (the
      /// system is short of memory or quota, the port still works), or for
      /// good
      async_io_submit_result submit_failure(DWORD e) noexcept
      {
        switch (e)
        {
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_NO_SYSTEM_RESOURCES:
        case ERROR_NONPAGED_SYSTEM_RESOURCES:
        case ERROR_PAGED_SYSTEM_RESOURCES:
        case ERROR_WORKING_SET_QUOTA:
        case ERROR_PAGEFILE_QUOTA:
        case ERROR_COMMITMENT_LIMIT:
        case ERROR_NOT_ENOUGH_QUOTA:
          return async_io_submit_result::ASYNC_IO_SUBMIT_NO_RESOURCES;
        default:
          return async_io_submit_result::ASYNC_IO_SUBMIT_SYSTEM_ERROR;
        }
      }

      status<async_io_submit_result> platform_async_io_submit(
          async_io_queue& q, async_io_op_header* const* ops, size_t count,
          size_t* submitted) noexcept
      {
        iocp_queue* s = state(q);
        size_t i      = 0;
        for (; i < count && s->in_flight < s->capacity; ++i)
        {
          async_io_op_header& hd         = *ops[i];
          OVERLAPPED* ov                 = new (hd.native) OVERLAPPED{};
          ULONG_PTR key                  = KEY_IO;
          const async_io_result rejected = detail::async_io_rejection(hd);
          if (rejected != async_io_result::ASYNC_IO_OK)
          {
            ov->Internal = static_cast<ULONG_PTR>(rejected);
            key          = KEY_REJECTED;
          }
          else if (const DWORD e = start(hd, ov); e != 0)
          {
            // Failed before starting: no packet was queued
            ov->Internal = e;
            key          = KEY_FAILED;
          }
          if (key != KEY_IO && !::PostQueuedCompletionStatus(s->port, 0, key, ov))
          {
            *submitted = i;
            const DWORD e = ::GetLastError();
            return fail(submit_failure(e), e);
          }
          ++s->in_flight;
        }
        *submitted = i;
        return {};
      }

      status<async_io_wait_result> platform_async_io_wait(
          async_io_queue& q, async_io_completion* out, size_t capacity,
          size_t min_count, awake_instant deadline, size_t* count) noexcept
      {
        using R       = async_io_wait_result;
        iocp_queue* s = state(q);
        OVERLAPPED_ENTRY entries[ENTRY_BATCH];
        size_t n   = 0;
        bool woken = false;
        for (;;)
        {
          const bool need_more = n < min_count && !woken;
          DWORD wait_ms        = 0;
          // Past the deadline: what is ready is still collected (without
          // waiting) before TIMED_OUT is reported
          const bool expired = need_more && !timeout_ms(deadline, &wait_ms);
          if (expired)
            wait_ms = 0;
          const size_t room = capacity - n;
          if (room == 0)
            break;
          const ULONG ask =
              room > ENTRY_BATCH ? ENTRY_BATCH : static_cast<ULONG>(room);
          ULONG removed = 0;
          if (!::GetQueuedCompletionStatusEx(
                  s->port, entries, ask, &removed, wait_ms, FALSE))
          {
            const DWORD e = ::GetLastError();
            if (e != WAIT_TIMEOUT)
            {
              *count = n;
              return fail(R::ASYNC_IO_WAIT_SYSTEM_ERROR, e);
            }
            if (!need_more)
              break; // nothing more ready
            if (expired)
            {
              *count = n;
              return {
                  R::ASYNC_IO_WAIT_TIMED_OUT, native_error_kind::NATIVE_ERROR_NONE,
                  0};
            }
            // The wait can end a little before the deadline: the top of
            // the loop finds it expired if it has passed, else waits again
            continue;
          }
          for (ULONG k = 0; k < removed; ++k)
          {
            const OVERLAPPED_ENTRY& entry = entries[k];
            if (entry.lpCompletionKey == KEY_WAKE)
            {
              // Acquire: a wake merged into this one (it found the flag
              // set) happened before, and its caller's stores are visible
              s->wake_pending.exchange(0, std::memory_order_acq_rel);
              woken = true;
              continue;
            }
            if (entry.lpCompletionKey == detail::ASYNC_IO_KEY_RIO)
            {
              // An armed RIO completion queue has completions: the caller
              // dequeues it (one packet per arming, nothing to clear)
              woken = true;
              continue;
            }
            async_io_op_header* op = async_io_op_from_native(entry.lpOverlapped);
            out[n++]               = complete(
                *op, entry.lpCompletionKey, entry.dwNumberOfBytesTransferred);
            --s->in_flight;
          }
          // Satisfied: keep collecting only while full batches say more is ready
          if ((n >= min_count || woken) && removed < ask)
            break;
          // Past the deadline and still short: a partial batch means nothing
          // more is ready (a full one is followed by another poll)
          if (expired && removed < ask)
          {
            *count = n;
            return {
                R::ASYNC_IO_WAIT_TIMED_OUT, native_error_kind::NATIVE_ERROR_NONE, 0};
          }
        }
        *count = n;
        return {};
      }

      void platform_async_io_cancel(
          async_io_queue& q, async_io_op_header& op) noexcept
      {
        (void)q;
        // FALSE with ERROR_NOT_FOUND: already finished, its packet is queued
        ::CancelIoEx(target_of(op), overlapped_of(op));
      }

      void platform_async_io_wake(async_io_queue& q) noexcept
      {
        iocp_queue* s = state(q);
        if (s->wake_pending.exchange(1, std::memory_order_acq_rel) != 0)
          return; // a wake is already queued
        if (!::PostQueuedCompletionStatus(s->port, 0, KEY_WAKE, nullptr))
          s->wake_pending.store(0, std::memory_order_release);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
