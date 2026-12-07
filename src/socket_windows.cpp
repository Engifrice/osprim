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
 *   by initialize() (with AcceptEx, ConnectEx and GetAcceptExSockaddrs,
 *   for the completion queue); it reports a truncated datagram as
 *   WSAEMSGSIZE, with the buffer filled.
 * - traffic class: qWAVE (qwave.dll, loaded at first use; one process-wide
 *   handle closed by deinitialize(), which ends its flows): one
 *   QOSAddSocketToFlow per destination of an unconnected UDP socket (none
 *   for connected sockets), non-adaptive. IP_TOS is documented as not to
 *   be used. ECN control messages (IP_ECN) only touch the ECN bits.
 * - extras: IP_PKTINFO / IPV6_PKTINFO, IP_RECVECN / IPV6_RECVECN, and
 *   SIO_TIMESTAMPING (build 20348+: the SO_TIMESTAMP control message holds
 *   QPC ticks). Sends set the source with IP_PKTINFO / IPV6_PKTINFO and
 *   the ECN bits with IP_ECN / IPV6_ECN control messages.
 * - connections: accept, then FIONBIO and no handle inheritance (set again
 *   rather than trusting what the accepted socket inherits).
 *   socket_connect_check uses select with a zero timeout: "writable" means
 *   connected, "exception" means failed (then SO_ERROR); WSAPoll missed
 *   failed connects before Windows 10 2004.
 * - UDP connect turns SIO_UDP_CONNRESET back on: the peer's ICMP "port
 *   unreachable" then fails the next receive with WSAECONNRESET.
 * - multicast: MCAST_JOIN_GROUP / MCAST_LEAVE_GROUP; IP_MULTICAST_IF takes
 *   an interface index in network byte order (an address in 0.0.0.0/8 is
 *   read as an index).
 * - segmentation (USO): UDP_SEND_MSG_SIZE control message per send.
 *   Merged receive (URO): UDP_RECV_MAX_COALESCED_SIZE turns it on, and the
 *   UDP_COALESCED_INFO control message gives the segment size. Both
 *   options answer getsockopt where the stack knows them. Loopback
 *   segments in software but never merges.
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "socket_windows.cpp is for Windows only"
#endif

#include "socket_address.hpp"
#include "socket_native.hpp"

#include <mstcpip.h>
#include <mswsock.h>

#include <atomic>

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
#ifndef IP_ECN
  #define IP_ECN 50
#endif
#ifndef IPV6_ECN
  #define IPV6_ECN 50
#endif
#ifndef IP_RECVECN
  #define IP_RECVECN 50
#endif
#ifndef IPV6_RECVECN
  #define IPV6_RECVECN 50
#endif
#ifndef SO_TIMESTAMP
  #define SO_TIMESTAMP 0x300A
#endif
#ifndef UDP_SEND_MSG_SIZE
  #define UDP_SEND_MSG_SIZE 2
#endif
#ifndef UDP_RECV_MAX_COALESCED_SIZE
  #define UDP_RECV_MAX_COALESCED_SIZE 3
#endif
#ifndef UDP_COALESCED_INFO
  #define UDP_COALESCED_INFO 3
#endif
#ifndef SIO_TIMESTAMPING
  #define SIO_TIMESTAMPING _WSAIOW(IOC_VENDOR, 235)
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

      /// @brief Extension functions looked up by initialize() (null if
      /// the lookup failed; the error is kept).
      detail::socket_extensions g_ext{};
      /// @brief WSARecvMsg, as the try-now receive calls it.
      LPFN_WSARECVMSG& g_recv_msg = g_ext.recv_msg;
      int& g_recv_msg_error       = g_ext.recv_msg_error;

      /// @brief A temporary socket of `type` for looking up extension
      /// functions (IPv6 if IPv4 is disabled).
      SOCKET lookup_socket(int type, int protocol) noexcept
      {
        SOCKET s = ::WSASocketW(AF_INET, type, protocol, nullptr, 0, 0);
        if (s == INVALID_SOCKET) // IPv4 disabled
          s = ::WSASocketW(AF_INET6, type, protocol, nullptr, 0, 0);
        return s;
      }

      /// @brief Looks up one extension function of the provider of `s`.
      /// @return 0, or the error
      template<class F>
      int lookup_extension(SOCKET s, GUID id, F* out) noexcept
      {
        DWORD bytes = 0;
        if (::WSAIoctl(
                s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), out,
                sizeof(*out), &bytes, nullptr, nullptr)
            == 0)
          return 0;
        *out = nullptr;
        return ::WSAGetLastError();
      }

      /// @brief Looks up the Registered I/O functions through a temporary
      /// registered UDP socket. @return 0, or the error
      int load_rio(RIO_EXTENSION_FUNCTION_TABLE* out) noexcept
      {
        constexpr DWORD flags = WSA_FLAG_REGISTERED_IO;
        SOCKET s = ::WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, flags);
        if (s == INVALID_SOCKET) // IPv4 disabled
          s = ::WSASocketW(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, flags);
        if (s == INVALID_SOCKET)
          return ::WSAGetLastError();
        GUID id     = WSAID_MULTIPLE_RIO;
        DWORD bytes = 0;
        *out        = RIO_EXTENSION_FUNCTION_TABLE{};
        out->cbSize = sizeof(*out);
        int e       = 0;
        if (::WSAIoctl(
                s, SIO_GET_MULTIPLE_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), out,
                sizeof(*out), &bytes, nullptr, nullptr)
            != 0)
          e = ::WSAGetLastError();
        ::closesocket(s);
        return e;
      }

      /// @brief Looks up WSARecvMsg through a temporary UDP socket, the
      /// TCP functions of the completion queue through a TCP one, and the
      /// Registered I/O functions.
      void load_extensions() noexcept
      {
        g_ext           = detail::socket_extensions{};
        g_ext.rio_error = load_rio(&g_ext.rio);
        SOCKET s        = lookup_socket(SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET)
          g_ext.recv_msg_error = ::WSAGetLastError();
        else
        {
          GUID recv_msg_id     = WSAID_WSARECVMSG;
          g_ext.recv_msg_error = lookup_extension(s, recv_msg_id, &g_ext.recv_msg);
          ::closesocket(s);
        }
        s = lookup_socket(SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
        {
          g_ext.tcp_error = ::WSAGetLastError();
          return;
        }
        GUID accept_id    = WSAID_ACCEPTEX;
        GUID connect_id   = WSAID_CONNECTEX;
        GUID addresses_id = WSAID_GETACCEPTEXSOCKADDRS;
        int e             = lookup_extension(s, accept_id, &g_ext.accept_ex);
        if (e == 0)
          e = lookup_extension(s, connect_id, &g_ext.connect_ex);
        if (e == 0)
          e = lookup_extension(s, addresses_id, &g_ext.get_accept_ex_sockaddrs);
        if (e != 0)
        {
          g_ext.accept_ex               = nullptr;
          g_ext.connect_ex              = nullptr;
          g_ext.get_accept_ex_sockaddrs = nullptr;
        }
        g_ext.tcp_error = e;
        ::closesocket(s);
      }

      /// @brief Ticks per second of QueryPerformanceCounter (initialize()).
      int64_t g_qpc_hz = 1;

      /// @brief SIO_TIMESTAMPING's input (TIMESTAMPING_CONFIG, mstcpip.h,
      /// recent SDKs only).
      struct timestamping_config
      {
        ULONG flags;
        USHORT tx_timestamps_buffered;
      };
      constexpr ULONG TIMESTAMPING_RX = 0x1;

      /// @brief Control data of one record (aligned for WSACMSGHDR).
      /// Receive: packet info, ECN, a timestamp and the segment size. Send:
      /// packet info, ECN and the segment size.
      template<size_t N>
      using control_room    = detail::socket_control_room<N>;
      using receive_control = detail::socket_receive_control;
      using send_control    = detail::socket_send_control;

      /// @brief Appends one control message at `*used`.
      template<size_t N>
      void push_control(
          control_room<N>* room, size_t* used, int level, int type, const void* data,
          size_t size) noexcept
      {
        auto* c       = reinterpret_cast<WSACMSGHDR*>(room->bytes + *used);
        c->cmsg_len   = WSA_CMSG_LEN(size);
        c->cmsg_level = level;
        c->cmsg_type  = type;
        ::memcpy(WSA_CMSG_DATA(c), data, size);
        *used += WSA_CMSG_SPACE(size);
      }

      /// @brief The control data of one datagram to send (source address,
      /// ECN, segment size). Dual-stack sockets take IPv4-level messages for
      /// IPv4 traffic. @return Its size, 0 if the record needs none
      size_t fill_send_control(
          const datagram_send& r, socket_family f, send_control* room) noexcept
      {
        const bool local = !detail::ip_is_unspecified(r.local.address);
        if (!local && r.ecn == 0 && r.segment_size == 0)
          return 0;
        ::memset(room->bytes, 0, sizeof(room->bytes));
        const bool v4 = detail::datagram_is_v4(r, f);
        size_t used   = 0;
        if (local && v4)
        {
          IN_PKTINFO p{};
          ::memcpy(&p.ipi_addr, r.local.address + 12, 4);
          push_control(room, &used, IPPROTO_IP, IP_PKTINFO, &p, sizeof(p));
        }
        else if (local)
        {
          IN6_PKTINFO p{};
          ::memcpy(&p.ipi6_addr, r.local.address, 16);
          p.ipi6_ifindex = r.local.scope_id;
          push_control(room, &used, IPPROTO_IPV6, IPV6_PKTINFO, &p, sizeof(p));
        }
        if (r.ecn != 0)
        {
          const INT value = r.ecn;
          if (v4)
            push_control(room, &used, IPPROTO_IP, IP_ECN, &value, sizeof(value));
          else
            push_control(room, &used, IPPROTO_IPV6, IPV6_ECN, &value, sizeof(value));
        }
        if (r.segment_size != 0)
        {
          const DWORD value = r.segment_size;
          push_control(
              room, &used, IPPROTO_UDP, UDP_SEND_MSG_SIZE, &value, sizeof(value));
        }
        return used;
      }

      /// @brief The QPC counter read once per receive call, for timestamps.
      struct receive_clock
      {
        bool read = false;
        awake_instant awake{};
        int64_t qpc = 0;
      };

      /// @brief The awake instant of a QPC timestamp.
      awake_instant timestamp_to_awake(receive_clock* now, int64_t stamp) noexcept
      {
        if (!now->read)
        {
          LARGE_INTEGER q;
          ::QueryPerformanceCounter(&q);
          now->qpc   = q.QuadPart;
          now->awake = awake_now();
          now->read  = true;
        }
        const int64_t ticks = now->qpc - stamp;
        if (ticks <= 0)
          return now->awake;
        // Split so that long ages cannot overflow
        const int64_t age = (ticks / g_qpc_hz) * 1000000000
                            + (ticks % g_qpc_hz) * 1000000000 / g_qpc_hz;
        return detail::received_at_from_age(now->awake, age);
      }

      /// @brief Reads the extras of a received datagram from its control data.
      void read_control(WSAMSG& m, receive_clock* now, datagram_receive* r) noexcept
      {
        if (m.Control.len == 0)
          return;
        for (WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(&m); c != nullptr;
             c             = WSA_CMSG_NXTHDR(&m, c))
        {
          const unsigned char* data = WSA_CMSG_DATA(c);
          if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO)
          {
            IN_PKTINFO p;
            ::memcpy(&p, data, sizeof(p));
            r->local             = ip_endpoint{};
            r->local.address[10] = 0xff;
            r->local.address[11] = 0xff;
            ::memcpy(r->local.address + 12, &p.ipi_addr, 4);
            r->interface_index = p.ipi_ifindex;
            r->present |= datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS;
          }
          else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO)
          {
            IN6_PKTINFO p;
            ::memcpy(&p, data, sizeof(p));
            r->local = ip_endpoint{};
            ::memcpy(r->local.address, &p.ipi6_addr, 16);
            r->interface_index = p.ipi6_ifindex;
            // fe80::/10: link-local, which needs the interface to reply
            if (r->local.address[0] == 0xfe && (r->local.address[1] & 0xc0) == 0x80)
              r->local.scope_id = r->interface_index;
            r->present |= datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS;
          }
          else if (
              (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_ECN)
              || (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_ECN))
          {
            INT value = 0;
            ::memcpy(&value, data, sizeof(value));
            r->ecn = static_cast<uint8_t>(value & 3);
            r->present |= datagram_extra::DATAGRAM_EXTRA_ECN;
          }
          else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMP)
          {
            UINT64 ticks = 0;
            ::memcpy(&ticks, data, sizeof(ticks));
            if (ticks == 0) // sent without a value (seen on loopback)
              continue;
            r->received_at = timestamp_to_awake(now, static_cast<int64_t>(ticks));
            r->present |= datagram_extra::DATAGRAM_EXTRA_TIMESTAMP;
          }
          else if (
              c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_COALESCED_INFO)
          {
            DWORD value = 0;
            ::memcpy(&value, data, sizeof(value));
            r->segment_size = static_cast<uint16_t>(value);
          }
        }
      }

      /// @brief Fills a record from a received header; `size` is the number
      /// of bytes copied.
      void finish_receive(
          WSAMSG& m, const detail::native_address& address, size_t size,
          bool truncated, receive_clock* now, datagram_receive* r) noexcept
      {
        r->size      = static_cast<uint32_t>(size);
        r->truncated = truncated || (m.dwFlags & MSG_TRUNC) != 0;
        if (!detail::endpoint_from_native(address, &r->from))
          r->from = ip_endpoint{};
        r->present         = datagram_extra::DATAGRAM_EXTRA_NONE;
        r->ecn             = 0;
        r->local           = ip_endpoint{};
        r->interface_index = 0;
        r->received_at     = awake_instant{0};
        r->segment_size    = 0;
        read_control(m, now, r);
      }

      /// @param segmented The record had a segment size
      status<datagram_send_result> send_error(int e, bool segmented) noexcept
      {
        using R = datagram_send_result;
        if (segmented && (e == WSAEOPNOTSUPP || e == WSAEINVAL))
          return fail(R::DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE, e);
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
        case WSAECONNRESET: // connected socket: the peer's port is closed
          return fail(R::DATAGRAM_SEND_REFUSED, e);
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

      /// @brief Turns a UDP control code on or off (SIO_UDP_CONNRESET,
      /// SIO_UDP_NETRESET).
      bool ioctl_set(SOCKET s, DWORD code, bool on) noexcept
      {
        BOOL value  = on ? TRUE : FALSE;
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

      status<socket_connect_result> connect_error(int e) noexcept
      {
        using R = socket_connect_result;
        switch (e)
        {
        case WSAEWOULDBLOCK:
        case WSAEALREADY: // connect called again while connecting
          return fail(R::SOCKET_CONNECT_IN_PROGRESS, e);
        case WSAEISCONN: // connect called again once connected
          return {};
        case WSAECONNREFUSED:
          return fail(R::SOCKET_CONNECT_REFUSED, e);
        case WSAENETUNREACH:
        case WSAEHOSTUNREACH:
        case WSAENETDOWN:
        case WSAEHOSTDOWN:
          return fail(R::SOCKET_CONNECT_UNREACHABLE, e);
        case WSAETIMEDOUT:
          return fail(R::SOCKET_CONNECT_TIMED_OUT, e);
        case WSAEADDRNOTAVAIL:
        case WSAEADDRINUSE:
          return fail(R::SOCKET_CONNECT_ADDRESS_UNAVAILABLE, e);
        case WSAEACCES:
          return fail(R::SOCKET_CONNECT_ACCESS_DENIED, e);
        case WSAEAFNOSUPPORT:
          return fail(R::SOCKET_CONNECT_WRONG_FAMILY, e);
        default:
          return fail(R::SOCKET_CONNECT_SYSTEM_ERROR, e);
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
            !ioctl_set(s, SIO_UDP_CONNRESET, false)
            || (!rio && !ioctl_set(s, SIO_UDP_NETRESET, false)))
          return ::WSAGetLastError();
        return 0;
      }

      /*****************************/
      /* TRAFFIC CLASS (qWAVE)     */
      /*****************************/

      // qos2.h, declared here: qwave.dll is loaded at first use (Windows
      // Server lacks it unless its feature is installed).
      struct qos_version
      {
        USHORT major;
        USHORT minor;
      };
      using qos_create_handle_fn = BOOL(WINAPI*)(qos_version*, HANDLE*);
      using qos_close_handle_fn  = BOOL(WINAPI*)(HANDLE);
      /// @brief The traffic type is a QOS_TRAFFIC_TYPE (an enum); the flow
      /// id a QOS_FLOWID (UINT32), 0 on input to create a flow.
      using qos_add_socket_to_flow_fn =
          BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, int, DWORD, UINT32*);
      using qos_remove_socket_from_flow_fn =
          BOOL(WINAPI*)(HANDLE, SOCKET, UINT32, DWORD);
      constexpr DWORD QOS_NON_ADAPTIVE_FLOW_FLAG = 0x00000002;

      /// @brief qWAVE, set up by the first traffic class call and released
      /// by deinitialize(). `error` is kept when it could not be set up.
      struct qos_state
      {
        bool tried;
        DWORD error;
        HMODULE dll;
        HANDLE handle;
        qos_close_handle_fn close_handle;
        qos_add_socket_to_flow_fn add_socket;
        qos_remove_socket_from_flow_fn remove_socket;
      };

      qos_state g_qos{};
      std::atomic_flag g_qos_lock; // clear (C++20)

      /// @brief Held for a few loads and stores, and once for the setup.
      struct qos_lock
      {
        qos_lock() noexcept
        {
          while (g_qos_lock.test_and_set(std::memory_order_acquire))
            while (g_qos_lock.test(std::memory_order_relaxed))
              yield_thread();
        }
        ~qos_lock() { g_qos_lock.clear(std::memory_order_release); }
        qos_lock(const qos_lock&)            = delete;
        qos_lock& operator=(const qos_lock&) = delete;
      };

      template<class F>
      F qos_function(HMODULE dll, const char* name) noexcept
      {
        // GetProcAddress returns a generic function pointer
        return reinterpret_cast<F>(
            reinterpret_cast<void*>(::GetProcAddress(dll, name)));
      }

      /// @brief Sets qWAVE up once. @pre The lock is held
      void qos_set_up() noexcept
      {
        if (g_qos.tried)
          return;
        g_qos.tried = true;
        g_qos.dll =
            ::LoadLibraryExW(L"qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (g_qos.dll == nullptr)
        {
          g_qos.error = ::GetLastError();
          return;
        }
        const auto create =
            qos_function<qos_create_handle_fn>(g_qos.dll, "QOSCreateHandle");
        g_qos.close_handle =
            qos_function<qos_close_handle_fn>(g_qos.dll, "QOSCloseHandle");
        g_qos.add_socket =
            qos_function<qos_add_socket_to_flow_fn>(g_qos.dll, "QOSAddSocketToFlow");
        g_qos.remove_socket = qos_function<qos_remove_socket_from_flow_fn>(
            g_qos.dll, "QOSRemoveSocketFromFlow");
        qos_version version{1, 0};
        if (create == nullptr || g_qos.close_handle == nullptr
            || g_qos.add_socket == nullptr || g_qos.remove_socket == nullptr)
          g_qos.error = ERROR_PROC_NOT_FOUND;
        else if (!create(&version, &g_qos.handle))
          g_qos.error = ::GetLastError();
        if (g_qos.error != 0)
        {
          g_qos.handle = nullptr;
          ::FreeLibrary(g_qos.dll);
          g_qos.dll = nullptr;
        }
      }

      /// @brief Closes the handle (ending its flows) and unloads qWAVE.
      void qos_release() noexcept
      {
        qos_lock lock;
        if (g_qos.handle != nullptr)
          g_qos.close_handle(g_qos.handle);
        if (g_qos.dll != nullptr)
          ::FreeLibrary(g_qos.dll);
        g_qos = qos_state{};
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
        // Not fatal: receives (and the completion queue's TCP operations)
        // report the lookup error instead
        load_extensions();
        LARGE_INTEGER hz;
        ::QueryPerformanceFrequency(&hz);
        g_qpc_hz = hz.QuadPart;
        return {};
      }

      void platform_socket_deinitialize() noexcept
      {
        qos_release();
        g_ext = detail::socket_extensions{};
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

      /*****************************/
      /* CONNECTIONS               */
      /*****************************/

      status<socket_listen_result> platform_socket_listen(
          socket_handle s, uint32_t backlog) noexcept
      {
        const int n = backlog > INT32_MAX ? INT32_MAX : static_cast<int>(backlog);
        if (::listen(as_socket(s.native), n) == 0)
          return {};
        const int e = ::WSAGetLastError();
        if (e == WSAEADDRINUSE)
          return fail(socket_listen_result::SOCKET_LISTEN_ADDRESS_IN_USE, e);
        return fail(socket_listen_result::SOCKET_LISTEN_SYSTEM_ERROR, e);
      }

      status<socket_accept_result> platform_socket_accept(
          socket_handle listener, native_socket_t* out, ip_endpoint* peer) noexcept
      {
        using R = socket_accept_result;
        native_address a;
        int size        = static_cast<int>(sizeof(a));
        const SOCKET as = ::accept(as_socket(listener.native), &a.base, &size);
        if (as == INVALID_SOCKET)
        {
          const int e = ::WSAGetLastError();
          switch (e)
          {
          case WSAEWOULDBLOCK:
            return fail(R::SOCKET_ACCEPT_WOULD_BLOCK, e);
          case WSAECONNRESET: // the peer reset the connection while it waited
            return fail(R::SOCKET_ACCEPT_ABORTED, e);
          case WSAEMFILE:
            return fail(R::SOCKET_ACCEPT_TOO_MANY_OPEN, e);
          case WSAENOBUFS:
            return fail(R::SOCKET_ACCEPT_NO_RESOURCES, e);
          default:
            return fail(R::SOCKET_ACCEPT_SYSTEM_ERROR, e);
          }
        }
        u_long non_blocking = 1;
        if (::ioctlsocket(as, FIONBIO, &non_blocking) != 0)
        {
          const int e = ::WSAGetLastError();
          ::closesocket(as);
          return fail(R::SOCKET_ACCEPT_SYSTEM_ERROR, e);
        }
        if (!::SetHandleInformation(
                reinterpret_cast<HANDLE>(as), HANDLE_FLAG_INHERIT, 0))
        {
          const int e = static_cast<int>(::GetLastError());
          ::closesocket(as);
          return fail(R::SOCKET_ACCEPT_SYSTEM_ERROR, e);
        }
        if (!endpoint_from_native(a, peer))
          *peer = ip_endpoint{};
        *out = static_cast<native_socket_t>(as);
        return {};
      }

      status<socket_connect_result> platform_socket_connect(
          socket_handle s, const ip_endpoint& peer) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        native_address a;
        const socklen_t size = endpoint_to_native(peer, s.family, &a);
        if (::connect(sock, &a.base, size) != 0)
          return connect_error(::WSAGetLastError());
        // A connected UDP socket hears about its one peer only: let its
        // "port unreachable" through
        if (s.kind == socket_kind::SOCKET_KIND_DATAGRAM
            && !ioctl_set(sock, SIO_UDP_CONNRESET, true))
          return fail(
              socket_connect_result::SOCKET_CONNECT_SYSTEM_ERROR,
              ::WSAGetLastError());
        return {};
      }

      status<socket_connect_result> platform_socket_connect_check(
          socket_handle s) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        // Winsock's fd_set is a counted array: one socket in each
        fd_set writable{};
        fd_set failed{};
        writable.fd_count    = 1;
        writable.fd_array[0] = sock;
        failed.fd_count      = 1;
        failed.fd_array[0]   = sock;
        timeval none{0, 0};
        if (::select(0, nullptr, &writable, &failed, &none) == SOCKET_ERROR)
          return fail(
              socket_connect_result::SOCKET_CONNECT_SYSTEM_ERROR,
              ::WSAGetLastError());
        if (failed.fd_count != 0)
        {
          int error = 0;
          if (!get_int(sock, SOL_SOCKET, SO_ERROR, &error))
            return fail(
                socket_connect_result::SOCKET_CONNECT_SYSTEM_ERROR,
                ::WSAGetLastError());
          return connect_error(error != 0 ? error : WSAECONNREFUSED);
        }
        if (writable.fd_count != 0)
          return {};
        return fail(socket_connect_result::SOCKET_CONNECT_IN_PROGRESS);
      }

      status<socket_shutdown_result> platform_socket_shutdown(
          socket_handle s, socket_direction d) noexcept
      {
        const int how = d == socket_direction::SOCKET_DIRECTION_BOTH   ? SD_BOTH
                        : d == socket_direction::SOCKET_DIRECTION_SEND ? SD_SEND
                                                                       : SD_RECEIVE;
        if (::shutdown(as_socket(s.native), how) == 0)
          return {};
        const int e = ::WSAGetLastError();
        if (e == WSAENOTCONN)
          return fail(socket_shutdown_result::SOCKET_SHUTDOWN_NOT_CONNECTED, e);
        return fail(socket_shutdown_result::SOCKET_SHUTDOWN_SYSTEM_ERROR, e);
      }

      /*****************************/
      /* STREAMS                   */
      /*****************************/

      status<stream_send_result> platform_socket_send_stream(
          socket_handle s, const socket_buffer* buffers, uint32_t count,
          size_t* sent) noexcept
      {
        using R = stream_send_result;
        WSABUF pieces[SOCKET_GATHER_MAX];
        for (uint32_t i = 0; i < count; ++i)
          pieces[i] = WSABUF{
              buffers[i].size,
              const_cast<char*>(static_cast<const char*>(buffers[i].data))};
        DWORD bytes = 0;
        if (::WSASend(
                as_socket(s.native), pieces, count, &bytes, 0, nullptr, nullptr)
            == 0)
        {
          *sent = bytes;
          return {};
        }
        const int e = ::WSAGetLastError();
        switch (e)
        {
        case WSAEWOULDBLOCK:
          return fail(R::STREAM_SEND_WOULD_BLOCK, e);
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAENETRESET:
        case WSAETIMEDOUT:
          return fail(R::STREAM_SEND_CONNECTION_RESET, e);
        default:
          return fail(R::STREAM_SEND_SYSTEM_ERROR, e);
        }
      }

      status<stream_receive_result> platform_socket_receive_stream(
          socket_handle s, const socket_mutable_buffer* buffers, uint32_t count,
          size_t* received) noexcept
      {
        using R = stream_receive_result;
        WSABUF pieces[SOCKET_GATHER_MAX];
        for (uint32_t i = 0; i < count; ++i)
          pieces[i] = WSABUF{buffers[i].size, static_cast<char*>(buffers[i].data)};
        DWORD bytes = 0;
        DWORD flags = 0;
        if (::WSARecv(
                as_socket(s.native), pieces, count, &bytes, &flags, nullptr, nullptr)
            == 0)
        {
          *received = bytes;
          return {};
        }
        const int e = ::WSAGetLastError();
        switch (e)
        {
        case WSAEWOULDBLOCK:
          return fail(R::STREAM_RECEIVE_WOULD_BLOCK, e);
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAENETRESET:
          return fail(R::STREAM_RECEIVE_CONNECTION_RESET, e);
        case WSAETIMEDOUT:
          return fail(R::STREAM_RECEIVE_TIMED_OUT, e);
        default:
          return fail(R::STREAM_RECEIVE_SYSTEM_ERROR, e);
        }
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

      status<socket_option_result> platform_socket_set_traffic_class(
          socket_handle s, traffic_class c, const ip_endpoint* destination,
          uint32_t& flow) noexcept
      {
        HANDLE handle                        = nullptr;
        qos_add_socket_to_flow_fn add_socket = nullptr;
        {
          qos_lock lock;
          qos_set_up();
          if (g_qos.handle == nullptr)
            return fail(
                socket_option_result::SOCKET_OPTION_UNSUPPORTED,
                static_cast<int>(g_qos.error));
          handle     = g_qos.handle;
          add_socket = g_qos.add_socket;
        }
        // QOSTrafficTypeBestEffort, Background, AudioVideo, Voice
        static constexpr int TRAFFIC_TYPES[] = {0, 1, 3, 4};
        native_address a;
        sockaddr* to = nullptr;
        if (destination != nullptr)
        {
          endpoint_to_native(*destination, s.family, &a);
          to = &a.base;
        }
        UINT32 id = 0;
        // Non-adaptive: no probing of the network, and several sockets may
        // share a flow
        if (!add_socket(
                handle, as_socket(s.native), to,
                TRAFFIC_TYPES[static_cast<size_t>(c)], QOS_NON_ADAPTIVE_FLOW_FLAG,
                &id))
          return fail(
              socket_option_result::SOCKET_OPTION_SYSTEM_ERROR,
              static_cast<int>(::GetLastError()));
        flow = id;
        return {};
      }

      void platform_socket_clear_traffic_class(
          socket_handle s, uint32_t flow) noexcept
      {
        HANDLE handle                                = nullptr;
        qos_remove_socket_from_flow_fn remove_socket = nullptr;
        {
          qos_lock lock;
          handle        = g_qos.handle;
          remove_socket = g_qos.remove_socket;
        }
        if (handle != nullptr)
          remove_socket(handle, as_socket(s.native), flow, 0);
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
      /* MULTICAST                 */
      /*****************************/

      status<socket_multicast_result> platform_socket_multicast_membership(
          socket_handle s, const ip_endpoint& group, uint32_t interface_index,
          bool join) noexcept
      {
        using R = socket_multicast_result;
        group_req request;
        const int level = multicast_request(group, interface_index, &request);
        if (::setsockopt(
                as_socket(s.native), level,
                join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP,
                reinterpret_cast<const char*>(&request), sizeof(request))
            == 0)
          return {};
        const int e = ::WSAGetLastError();
        switch (e)
        {
        case WSAEADDRNOTAVAIL: // join: no such interface, or none reaches the group; leave: not joined
          return fail(
              join ? R::SOCKET_MULTICAST_NO_INTERFACE
                   : R::SOCKET_MULTICAST_SYSTEM_ERROR,
              e);
        case WSAENOBUFS:
          return fail(R::SOCKET_MULTICAST_NO_RESOURCES, e);
        default:
          return fail(R::SOCKET_MULTICAST_SYSTEM_ERROR, e);
        }
      }

      /// @brief Which IP levels the multicast options are set at: a
      /// dual-stack socket bound to an IPv4 address refuses IPv6-level
      /// options (it only carries IPv4 traffic).
      struct multicast_levels
      {
        bool v4;
        bool v6;
      };
      multicast_levels multicast_levels_of(socket_handle s) noexcept
      {
        const bool v4_bound = dual_bound_to_ipv4(s);
        return {
            s.family != socket_family::SOCKET_FAMILY_IPV6_ONLY,
            s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY && !v4_bound};
      }

      status<socket_option_result> platform_socket_set_multicast_interface(
          socket_handle s, uint32_t interface_index) noexcept
      {
        const multicast_levels l = multicast_levels_of(s);
        if (l.v6)
        {
          const auto r = set_option(
              s.native, IPPROTO_IPV6, IPV6_MULTICAST_IF,
              static_cast<int>(interface_index));
          if (!r.ok())
            return r;
        }
        if (l.v4)
          return set_option(
              s.native, IPPROTO_IP, IP_MULTICAST_IF,
              static_cast<int>(::htonl(interface_index)));
        return {};
      }

      status<socket_option_result> platform_socket_set_multicast_hops(
          socket_handle s, uint8_t hops) noexcept
      {
        const multicast_levels l = multicast_levels_of(s);
        if (l.v6)
        {
          const auto r =
              set_option(s.native, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, hops);
          if (!r.ok())
            return r;
        }
        if (l.v4)
          return set_option(s.native, IPPROTO_IP, IP_MULTICAST_TTL, hops);
        return {};
      }

      /*****************************/
      /* DATAGRAMS                 */
      /*****************************/

      status<socket_option_result> platform_socket_set_receive_extras(
          socket_handle s, datagram_extra wanted, datagram_extra* granted) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        // A dual-stack socket bound to an IPv4 address refuses IPv6-level
        // options (WSAEINVAL): it only carries IPv4 traffic
        const bool v4_bound = dual_bound_to_ipv4(s);
        const bool v4       = s.family != socket_family::SOCKET_FAMILY_IPV6_ONLY;
        const bool v6 =
            s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY && !v4_bound;
        int first_error = 0;
        const auto note = [&](bool ok, bool* all) noexcept
        {
          if (!ok)
          {
            *all        = false;
            first_error = first_error != 0 ? first_error : ::WSAGetLastError();
          }
        };

        struct ip_extra
        {
          datagram_extra extra;
          int v4_name;
          int v6_name;
        };
        const ip_extra table[2] = {
            {datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS, IP_PKTINFO, IPV6_PKTINFO},
            {datagram_extra::DATAGRAM_EXTRA_ECN, IP_RECVECN, IPV6_RECVECN},
        };
        for (const ip_extra& e : table)
        {
          const bool on = datagram_extra_has(wanted, e.extra);
          bool ok       = true;
          if (v4)
            note(set_int(sock, IPPROTO_IP, e.v4_name, on ? 1 : 0), &ok);
          if (v6)
            note(set_int(sock, IPPROTO_IPV6, e.v6_name, on ? 1 : 0), &ok);
          if (on && ok)
            *granted |= e.extra;
        }

        // Timestamps: one socket-level control code
        const bool on =
            datagram_extra_has(wanted, datagram_extra::DATAGRAM_EXTRA_TIMESTAMP);
        timestamping_config config{on ? TIMESTAMPING_RX : 0, 0};
        DWORD bytes = 0;
        bool ok     = true;
        note(
            ::WSAIoctl(
                sock, SIO_TIMESTAMPING, &config, sizeof(config), nullptr, 0, &bytes,
                nullptr, nullptr)
                == 0,
            &ok);
        if (on && ok)
          *granted |= datagram_extra::DATAGRAM_EXTRA_TIMESTAMP;

        if (*granted != wanted)
          return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED, first_error);
        return {};
      }

      status<socket_option_result> platform_socket_segmentation_support(
          socket_handle s, socket_segmentation* out) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        int value         = 0;
        out->send         = get_int(sock, IPPROTO_UDP, UDP_SEND_MSG_SIZE, &value);
        out->receive =
            get_int(sock, IPPROTO_UDP, UDP_RECV_MAX_COALESCED_SIZE, &value);
        return {};
      }

      status<socket_option_result> platform_socket_set_receive_merging(
          socket_handle s, bool on) noexcept
      {
        // The largest merged payload: the most a UDP datagram can carry
        constexpr int MERGED_MAX = 65527;
        if (set_int(
                as_socket(s.native), IPPROTO_UDP, UDP_RECV_MAX_COALESCED_SIZE,
                on ? MERGED_MAX : 0))
          return {};
        const int e = ::WSAGetLastError();
        if (e == WSAENOPROTOOPT || e == WSAEINVAL) // the stack has no merging
          return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED, e);
        return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, e);
      }

      status<datagram_send_result> platform_socket_send_datagrams(
          socket_handle s, const datagram_send* records, size_t count,
          size_t* sent) noexcept
      {
        const SOCKET sock = as_socket(s.native);
        WSABUF pieces[SOCKET_GATHER_MAX];
        native_address address;
        send_control control;
        for (size_t i = 0; i < count; ++i)
        {
          const datagram_send& r = records[i];
          if (!datagram_fits_family(r, s.family))
          {
            *sent = i;
            return fail(datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
          }
          WSAMSG m{};
          socket_datagram_send_header(m, r, s.family, &address, pieces, &control);
          DWORD bytes = 0;
          if (::WSASendMsg(sock, &m, 0, &bytes, nullptr, nullptr) != 0)
          {
            *sent = i;
            return send_error(::WSAGetLastError(), r.segment_size != 0);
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
        receive_control control;
        receive_clock now;
        for (size_t i = 0; i < count; ++i)
        {
          datagram_receive& r = records[i];
          WSABUF piece{};
          WSAMSG m{};
          socket_datagram_receive_header(m, r, &address, &piece, &control);
          DWORD bytes = 0;
          if (g_recv_msg(sock, &m, &bytes, nullptr, nullptr) == 0)
            finish_receive(m, address, bytes, false, &now, &r);
          else
          {
            const int e = ::WSAGetLastError();
            if (e != WSAEMSGSIZE) // larger than the buffer: filled, rest lost
            {
              *received = i;
              if (i == 0
                  && e == WSAECONNRESET) // connected socket: the peer's port is closed
                return fail(R::DATAGRAM_RECEIVE_REFUSED, e);
              if (i == 0 && e != WSAEWOULDBLOCK)
                return fail(R::DATAGRAM_RECEIVE_SYSTEM_ERROR, e);
              return {};
            }
            finish_receive(m, address, r.capacity, true, &now, &r);
          }
        }
        *received = count;
        return {};
      }

      /*****************************/
      /* SHARED WITH ASYNC I/O     */
      /*****************************/

      void socket_datagram_send_header(
          WSAMSG& m, const datagram_send& r, socket_family f,
          native_address* address, WSABUF* pieces,
          socket_send_control* control) noexcept
      {
        // An empty datagram is sent as one zero-length piece: a message
        // with no buffer at all is refused
        static char empty = 0;
        m                 = WSAMSG{};
        pieces[0]         = WSABUF{0, &empty};
        for (uint32_t b = 0; b < r.buffer_count; ++b)
        {
          pieces[b].len = r.buffers[b].size;
          pieces[b].buf =
              const_cast<char*>(static_cast<const char*>(r.buffers[b].data));
        }
        if (!endpoint_is_connected_peer(r.to)) // else no address: the connected peer
        {
          m.name    = &address->base;
          m.namelen = endpoint_to_native(r.to, f, address);
        }
        m.lpBuffers               = pieces;
        m.dwBufferCount           = r.buffer_count == 0 ? 1 : r.buffer_count;
        const size_t control_size = fill_send_control(r, f, control);
        if (control_size != 0)
          m.Control = WSABUF{static_cast<ULONG>(control_size), control->bytes};
      }

      void socket_datagram_receive_header(
          WSAMSG& m, const datagram_receive& r, native_address* address,
          WSABUF* piece, socket_receive_control* control) noexcept
      {
        *piece          = WSABUF{r.capacity, static_cast<char*>(r.buffer)};
        m               = WSAMSG{};
        m.name          = &address->base;
        m.namelen       = static_cast<INT>(sizeof(*address));
        m.lpBuffers     = piece;
        m.dwBufferCount = 1;
        m.Control =
            WSABUF{static_cast<ULONG>(sizeof(control->bytes)), control->bytes};
      }

      void socket_datagram_receive_finish(
          WSAMSG& m, const native_address& address, size_t size, bool truncated,
          datagram_receive* r) noexcept
      {
        receive_clock now;
        finish_receive(m, address, size, truncated, &now, r);
      }

      const socket_extensions& socket_extensions_get() noexcept
      {
        return g_ext;
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
