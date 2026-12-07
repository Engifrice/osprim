/*****************************************************************/ /**
 * @file   socket_windows.cpp
 * @brief  Sockets on Windows (Winsock 2.2).
 *
 * - initialize: WSAStartup(2.2); deinitialize: WSACleanup.
 * - open: WSASocketW with WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT
 *   (and WSA_FLAG_REGISTERED_IO on request), then FIONBIO. IPV6_V6ONLY is
 *   always set explicitly (the Windows default is IPv6 only). TCP sockets
 *   get SO_EXCLUSIVEADDRUSE; UDP sockets get SIO_UDP_CONNRESET and
 *   SIO_UDP_NETRESET turned off. Registered I/O sockets refuse FIONBIO
 *   and SIO_UDP_NETRESET (WSAEOPNOTSUPP): both are skipped for them.
 * - close: SO_LINGER {1, 0} first to abort (reset) a connection.
 * - getsockname on a socket that is not bound fails with WSAEINVAL.
 * - dont_fragment: IP_DONTFRAGMENT and IPV6_DONTFRAG (dual-stack sockets
 *   take IPv4-level options for their IPv4 traffic).
 * - datagrams: one WSASendMsg or WSARecvMsg call per record (Windows has
 *   no batched call). WSARecvMsg is an extension function, looked up once
 *   by initialize(); it reports a truncated datagram as WSAEMSGSIZE, with
 *   the buffer filled.
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "socket_windows.cpp is for Windows only"
#endif

#include "socket_address.hpp"

#include <mstcpip.h>
#include <mswsock.h>

// Values from the Windows SDK, for older headers (MinGW)
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
  #define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#ifndef WSA_FLAG_REGISTERED_IO
  #define WSA_FLAG_REGISTERED_IO 0x100
#endif
#ifndef SIO_UDP_CONNRESET
  #define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
  #define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#ifndef IP_DONTFRAGMENT
  #define IP_DONTFRAGMENT 14
#endif
#ifndef IPV6_DONTFRAG
  #define IPV6_DONTFRAG 14
#endif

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

      SOCKET as_socket(native_socket_t n) noexcept
      {
        return static_cast<SOCKET>(n);
      }

      /// @brief WSARecvMsg, an extension function looked up by
      /// initialize() (null if the lookup failed; the error is kept).
      LPFN_WSARECVMSG g_recv_msg = nullptr;
      int g_recv_msg_error       = 0;

      /// @brief Looks up WSARecvMsg through a temporary UDP socket.
      void load_recv_msg() noexcept
      {
        g_recv_msg = nullptr;
        SOCKET s   = ::WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, 0);
        if (s == INVALID_SOCKET) // IPv4 disabled
          s = ::WSASocketW(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, 0);
        if (s == INVALID_SOCKET)
        {
          g_recv_msg_error = ::WSAGetLastError();
          return;
        }
        GUID id     = WSAID_WSARECVMSG;
        DWORD bytes = 0;
        if (::WSAIoctl(
                s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &g_recv_msg,
                sizeof(g_recv_msg), &bytes, nullptr, nullptr)
            != 0)
        {
          g_recv_msg       = nullptr;
          g_recv_msg_error = ::WSAGetLastError();
        }
        ::closesocket(s);
      }

      status<datagram_send_result> send_error(int e) noexcept
      {
        using R = datagram_send_result;
        switch (e)
        {
        case WSAEWOULDBLOCK:
          return fail(R::DATAGRAM_SEND_WOULD_BLOCK, e);
        case WSAEMSGSIZE:
          return fail(R::DATAGRAM_SEND_TOO_LARGE, e);
        case WSAENETUNREACH:
        case WSAEHOSTUNREACH:
        case WSAENETDOWN:
        case WSAEHOSTDOWN:
          return fail(R::DATAGRAM_SEND_UNREACHABLE, e);
        case WSAEACCES:
          return fail(R::DATAGRAM_SEND_ACCESS_DENIED, e);
        case WSAENOBUFS:
          return fail(R::DATAGRAM_SEND_NO_RESOURCES, e);
        default:
          return fail(R::DATAGRAM_SEND_SYSTEM_ERROR, e);
        }
      }

      bool set_int(SOCKET s, int level, int name, int value) noexcept
      {
        return ::setsockopt(
                   s, level, name, reinterpret_cast<const char*>(&value),
                   sizeof(value))
               == 0;
      }

      bool get_int(SOCKET s, int level, int name, int* value) noexcept
      {
        int size = sizeof(*value);
        return ::getsockopt(s, level, name, reinterpret_cast<char*>(value), &size)
               == 0;
      }

      /// @brief Sets an int option, mapping the outcome.
      status<socket_option_result> set_option(
          native_socket_t s, int level, int name, int value) noexcept
      {
        if (set_int(as_socket(s), level, name, value))
          return {};
        return fail(
            socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, ::WSAGetLastError());
      }

      /// @brief Turns a UDP control code off (SIO_UDP_CONNRESET, SIO_UDP_NETRESET).
      bool ioctl_off(SOCKET s, DWORD code) noexcept
      {
        BOOL value  = FALSE;
        DWORD bytes = 0;
        return ::WSAIoctl(
                   s, code, &value, sizeof(value), nullptr, 0, &bytes, nullptr,
                   nullptr)
               == 0;
      }

      status<socket_open_result> open_error(int e, bool registered_io) noexcept
      {
        using R = socket_open_result;
        switch (e)
        {
        case WSAEAFNOSUPPORT:
        case WSAEPROTONOSUPPORT:
        case WSAESOCKTNOSUPPORT:
          return fail(R::SOCKET_OPEN_FAMILY_UNSUPPORTED, e);
        case WSAEINVAL:
          if (registered_io) // Windows 7: no Registered I/O
            return fail(R::SOCKET_OPEN_UNSUPPORTED, e);
          return fail(R::SOCKET_OPEN_SYSTEM_ERROR, e);
        case WSAEACCES:
          return fail(R::SOCKET_OPEN_ACCESS_DENIED, e);
        case WSAEMFILE:
          return fail(R::SOCKET_OPEN_TOO_MANY_OPEN, e);
        case WSAENOBUFS:
          return fail(R::SOCKET_OPEN_NO_RESOURCES, e);
        default:
          return fail(R::SOCKET_OPEN_SYSTEM_ERROR, e);
        }
      }

      /// @brief Applies the settings every new socket gets.
      /// @return 0 on success, else the error
      int setup(SOCKET s, const socket_desc& desc) noexcept
      {
        // Registered I/O sockets refuse FIONBIO and SIO_UDP_NETRESET
        // (WSAEOPNOTSUPP): RIO requests never block anyway
        const bool rio      = desc.registered_io;
        u_long non_blocking = 1;
        if (!rio && ::ioctlsocket(s, FIONBIO, &non_blocking) != 0)
          return ::WSAGetLastError();
        if (desc.family != socket_family::SOCKET_FAMILY_IPV4_ONLY
            && !set_int(
                s, IPPROTO_IPV6, IPV6_V6ONLY,
                desc.family == socket_family::SOCKET_FAMILY_IPV6_ONLY ? 1 : 0))
          return ::WSAGetLastError();
        if (desc.kind == socket_kind::SOCKET_KIND_STREAM)
        {
          if (!set_int(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1))
            return ::WSAGetLastError();
        }
        else if (
            !ioctl_off(s, SIO_UDP_CONNRESET)
            || (!rio && !ioctl_off(s, SIO_UDP_NETRESET)))
          return ::WSAGetLastError();
        return 0;
      }
    } // namespace

    namespace detail
    {
      status<initialize_result> platform_socket_initialize() noexcept
      {
        WSADATA data{};
        const int r = ::WSAStartup(MAKEWORD(2, 2), &data);
        if (r != 0)
          return fail(initialize_result::INITIALIZE_SYSTEM_ERROR, r);
        // Not fatal: receives report the lookup error instead
        load_recv_msg();
        return {};
      }

      void platform_socket_deinitialize() noexcept
      {
        g_recv_msg = nullptr;
        ::WSACleanup();
      }

      status<socket_open_result> platform_socket_open(
          const socket_desc& desc, native_socket_t* out) noexcept
      {
        const bool stream = desc.kind == socket_kind::SOCKET_KIND_STREAM;
        DWORD flags       = WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT;
        if (desc.registered_io)
          flags |= WSA_FLAG_REGISTERED_IO;
        const SOCKET s = ::WSASocketW(
            native_family(desc.family), stream ? SOCK_STREAM : SOCK_DGRAM,
            stream ? IPPROTO_TCP : IPPROTO_UDP, nullptr, 0, flags);
        if (s == INVALID_SOCKET)
          return open_error(::WSAGetLastError(), desc.registered_io);
        const int e = setup(s, desc);
        if (e != 0)
        {
          ::closesocket(s);
          return fail(socket_open_result::SOCKET_OPEN_SYSTEM_ERROR, e);
        }
        *out = static_cast<native_socket_t>(s);
        return {};
      }

      void platform_socket_close(socket_handle s, bool abort) noexcept
      {
        if (abort)
        {
          const linger l{1, 0};
          ::setsockopt(
              as_socket(s.native), SOL_SOCKET, SO_LINGER,
              reinterpret_cast<const char*>(&l), sizeof(l));
        }
        ::closesocket(as_socket(s.native));
      }

      status<socket_bind_result> platform_socket_bind(
          socket_handle s, const ip_endpoint& ep) noexcept
      {
        using R = socket_bind_result;
        native_address a;
        const socklen_t size = endpoint_to_native(ep, s.family, &a);
        if (::bind(as_socket(s.native), &a.base, size) == 0)
          return {};
        const int e = ::WSAGetLastError();
        switch (e)
        {
        case WSAEADDRINUSE:
          return fail(R::SOCKET_BIND_ADDRESS_IN_USE, e);
        case WSAEADDRNOTAVAIL:
          return fail(R::SOCKET_BIND_ADDRESS_UNAVAILABLE, e);
        case WSAEACCES:
          return fail(R::SOCKET_BIND_ACCESS_DENIED, e);
        case WSAEAFNOSUPPORT:
          return fail(R::SOCKET_BIND_WRONG_FAMILY, e);
        default:
          return fail(R::SOCKET_BIND_SYSTEM_ERROR, e);
        }
      }

      status<socket_endpoint_result> platform_socket_endpoint(
          socket_handle s, bool remote, ip_endpoint* out) noexcept
      {
        using R = socket_endpoint_result;
        native_address a;
        int size    = sizeof(a);
        const int r = remote ? ::getpeername(as_socket(s.native), &a.base, &size)
                             : ::getsockname(as_socket(s.native), &a.base, &size);
        if (r != 0)
        {
          const int e = ::WSAGetLastError();
          if (remote ? e == WSAENOTCONN : e == WSAEINVAL)
            return fail(R::SOCKET_ENDPOINT_NONE, e);
          return fail(R::SOCKET_ENDPOINT_SYSTEM_ERROR, e);
        }
        if (!endpoint_from_native(a, out))
          return fail(R::SOCKET_ENDPOINT_SYSTEM_ERROR);
        if (!remote && out->port == 0)
          return fail(R::SOCKET_ENDPOINT_NONE);
        return {};
      }

      status<socket_option_result> platform_socket_set_buffer_sizes(
          socket_handle s, const socket_buffer_sizes& wanted,
          socket_buffer_sizes* granted) noexcept
      {
        using R           = socket_option_result;
        const SOCKET sock = as_socket(s.native);
        if (wanted.send != 0
            && !set_int(sock, SOL_SOCKET, SO_SNDBUF, static_cast<int>(wanted.send)))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, ::WSAGetLastError());
        if (wanted.receive != 0
            && !set_int(
                sock, SOL_SOCKET, SO_RCVBUF, static_cast<int>(wanted.receive)))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, ::WSAGetLastError());
        int send    = 0;
        int receive = 0;
        if (!get_int(sock, SOL_SOCKET, SO_SNDBUF, &send)
            || !get_int(sock, SOL_SOCKET, SO_RCVBUF, &receive))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, ::WSAGetLastError());
        granted->send    = static_cast<uint32_t>(send);
        granted->receive = static_cast<uint32_t>(receive);
        return {};
      }

      status<socket_option_result> platform_socket_set_no_delay(
          socket_handle s, bool on) noexcept
      {
        return set_option(s.native, IPPROTO_TCP, TCP_NODELAY, on ? 1 : 0);
      }

      status<socket_option_result> platform_socket_set_unsent_limit(
          socket_handle, uint32_t) noexcept
      {
        return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED);
      }

      status<socket_option_result> platform_socket_set_broadcast(
          socket_handle s, bool on) noexcept
      {
        return set_option(s.native, SOL_SOCKET, SO_BROADCAST, on ? 1 : 0);
      }

      status<socket_option_result> platform_socket_set_dont_fragment(
          socket_handle s, bool on) noexcept
      {
        if (s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY)
        {
          const auto r =
              set_option(s.native, IPPROTO_IPV6, IPV6_DONTFRAG, on ? 1 : 0);
          if (!r.ok())
            return r;
        }
        if (s.family != socket_family::SOCKET_FAMILY_IPV6_ONLY)
          return set_option(s.native, IPPROTO_IP, IP_DONTFRAGMENT, on ? 1 : 0);
        return {};
      }

      status<socket_option_result> platform_socket_set_load_balance_group(
          socket_handle, bool) noexcept
      {
        return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED);
      }

      status<socket_option_result> platform_socket_set_shared_port(
          socket_handle s, bool on) noexcept
      {
        return set_option(s.native, SOL_SOCKET, SO_REUSEADDR, on ? 1 : 0);
      }

      /*****************************/
      /* DATAGRAMS                 */
      /*****************************/

      status<datagram_send_result> platform_socket_send_datagrams(
          socket_handle s, const datagram_send* records, size_t count,
          size_t* sent) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        WSABUF pieces[SOCKET_GATHER_MAX];
        native_address address;
        for (size_t i = 0; i < count; ++i)
        {
          const datagram_send& r = records[i];
          if (!ip_fits_family(r.to, s.family))
          {
            *sent = i;
            return fail(datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
          }
          // An empty datagram is sent as one zero-length piece: a message
          // with no buffer at all is refused
          static char empty = 0;
          pieces[0]         = WSABUF{0, &empty};
          for (uint32_t b = 0; b < r.buffer_count; ++b)
          {
            pieces[b].len = r.buffers[b].size;
            pieces[b].buf =
                const_cast<char*>(static_cast<const char*>(r.buffers[b].data));
          }
          WSAMSG m{};
          m.name          = &address.base;
          m.namelen       = endpoint_to_native(r.to, s.family, &address);
          m.lpBuffers     = pieces;
          m.dwBufferCount = r.buffer_count == 0 ? 1 : r.buffer_count;
          DWORD bytes     = 0;
          if (::WSASendMsg(sock, &m, 0, &bytes, nullptr, nullptr) != 0)
          {
            *sent = i;
            return send_error(::WSAGetLastError());
          }
        }
        *sent = count;
        return {};
      }

      status<datagram_receive_result> platform_socket_receive_datagrams(
          socket_handle s, datagram_receive* records, size_t count,
          size_t* received) noexcept
      {
        using R = datagram_receive_result;
        if (g_recv_msg == nullptr)
          return fail(R::DATAGRAM_RECEIVE_SYSTEM_ERROR, g_recv_msg_error);
        const SOCKET sock = as_socket(s.native);
        native_address address;
        for (size_t i = 0; i < count; ++i)
        {
          datagram_receive& r = records[i];
          WSABUF piece{r.capacity, static_cast<char*>(r.buffer)};
          WSAMSG m{};
          m.name          = &address.base;
          m.namelen       = static_cast<INT>(sizeof(address));
          m.lpBuffers     = &piece;
          m.dwBufferCount = 1;
          DWORD bytes     = 0;
          if (g_recv_msg(sock, &m, &bytes, nullptr, nullptr) == 0)
          {
            r.size      = bytes;
            r.truncated = (m.dwFlags & MSG_TRUNC) != 0;
          }
          else
          {
            const int e = ::WSAGetLastError();
            if (e != WSAEMSGSIZE) // larger than the buffer: filled, rest lost
            {
              *received = i;
              if (i == 0 && e != WSAEWOULDBLOCK)
                return fail(R::DATAGRAM_RECEIVE_SYSTEM_ERROR, e);
              return {};
            }
            r.size      = r.capacity;
            r.truncated = true;
          }
          if (!endpoint_from_native(address, &r.from))
            r.from = ip_endpoint{};
        }
        *received = count;
        return {};
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
