/*****************************************************************/ /**
 * @file   socket_posix.cpp
 * @brief  Sockets on Linux, Android and Apple.
 *
 * - open: SOCK_NONBLOCK | SOCK_CLOEXEC (Linux, Android); Apple has no
 *   such flags: FD_CLOEXEC and O_NONBLOCK are set right after, then
 *   SO_NOSIGPIPE. IPV6_V6ONLY is always set explicitly (the defaults
 *   differ: Linux follows net.ipv6.bindv6only, Apple is dual-stack).
 *   TCP sockets get SO_REUSEADDR.
 * - close: SO_LINGER {1, 0} first to abort (reset) a connection. close()
 *   is never retried on EINTR: the descriptor is released anyway.
 * - dont_fragment: IP_MTU_DISCOVER / IPV6_MTU_DISCOVER set to PROBE or
 *   DONT (Linux, Android); IP_DONTFRAG / IPV6_DONTFRAG (Apple). A
 *   dual-stack socket sets both the IPv4 and the IPv6 option, except on
 *   Apple, which refuses IPv4-level options on IPv6 sockets.
 * - datagrams: sendmmsg and recvmmsg (Linux, Android), sendmsg and
 *   recvmsg once per record (Apple). The native headers, addresses and
 *   gather pieces of up to SOCKET_BATCH_CHUNK records live on the stack.
 *   A send that stops partway is retried from the first unsent record, so
 *   the error returned is the one of that record.
 * - traffic class: IP_TOS and IPV6_TCLASS (Linux, Android; a datagram's
 *   ECN control message replaces the whole byte there, so it carries the
 *   socket's byte too, read once per IP version per batch);
 *   SO_NET_SERVICE_TYPE (Apple).
 * - extras: IP_PKTINFO (Linux) / IP_RECVPKTINFO (Apple) and
 *   IPV6_RECVPKTINFO; IP_RECVTOS and IPV6_RECVTCLASS; SO_TIMESTAMPNS (wall
 *   clock, Linux) / SO_TIMESTAMP_MONOTONIC (mach_absolute_time, Apple).
 *   Sends set the source with IP_PKTINFO / IPV6_PKTINFO and the ECN bits
 *   with IP_TOS / IPV6_TCLASS control messages. Apple refuses IPv4-level
 *   options on IPv6 sockets: a dual-stack socket only uses the IPv6 ones.
 * - connections: accept4 with SOCK_NONBLOCK | SOCK_CLOEXEC (Linux,
 *   Android); Apple sets FD_CLOEXEC, O_NONBLOCK and SO_NOSIGPIPE after
 *   accept. socket_connect_check polls for "writable" with a zero timeout,
 *   then reads SO_ERROR. Stream sends pass MSG_NOSIGNAL (Linux, Android).
 * - UDP connect: a connected socket reports the peer's ICMP "port
 *   unreachable" as ECONNREFUSED on its next send or receive.
 * - segmentation (Linux, Android): UDP_SEGMENT control message per send;
 *   UDP_GRO turns merged receive on, and the UDP_GRO control message
 *   gives the segment size. EIO from a segmented send means this route or
 *   device cannot segment (IPsec, no checksum offload). Apple has neither.
 *********************************************************************/
#if !defined(_GNU_SOURCE) && !defined(__APPLE__)
  #define _GNU_SOURCE 1 // recvmmsg, sendmmsg
#endif
#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
  #define __APPLE_USE_RFC_3542 1 // IPV6_DONTFRAG, IPV6_PKTINFO
#endif

#include "internal.hpp"

#if OSPRIM_OS_WINDOWS
  #error "socket_posix.cpp is for POSIX platforms only"
#endif

#include "socket_address.hpp"
#include "socket_native.hpp"

#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <netinet/udp.h>
#include <poll.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if OSPRIM_OS_APPLE
  #include <mach/mach_time.h>
#endif

#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
  // Values from the kernel's uapi headers, for older libc headers
  #ifndef TCP_NOTSENT_LOWAT
    #define TCP_NOTSENT_LOWAT 25
  #endif
  #ifndef IP_PMTUDISC_DONT
    #define IP_PMTUDISC_DONT 0
  #endif
  #ifndef IP_PMTUDISC_PROBE
    #define IP_PMTUDISC_PROBE 3
  #endif
  #ifndef IPV6_PMTUDISC_DONT
    #define IPV6_PMTUDISC_DONT 0
  #endif
  #ifndef IPV6_PMTUDISC_PROBE
    #define IPV6_PMTUDISC_PROBE 3
  #endif
  #ifndef SOL_UDP
    #define SOL_UDP 17
  #endif
  #ifndef UDP_SEGMENT
    #define UDP_SEGMENT 103
  #endif
  #ifndef UDP_GRO
    #define UDP_GRO 104
  #endif
#endif
#if OSPRIM_OS_APPLE
  // netinet/in.h, macOS 11 and later
  #ifndef IP_DONTFRAG
    #define IP_DONTFRAG 28
  #endif
  #ifndef IP_MULTICAST_IFINDEX
    #define IP_MULTICAST_IFINDEX 66
  #endif
  // sys/socket.h (outside the strict POSIX names)
  #ifndef SO_TIMESTAMP_MONOTONIC
    #define SO_TIMESTAMP_MONOTONIC 0x0800
  #endif
  #ifndef SCM_TIMESTAMP_MONOTONIC
    #define SCM_TIMESTAMP_MONOTONIC 0x04
  #endif
  #ifndef SO_NET_SERVICE_TYPE
    #define SO_NET_SERVICE_TYPE 0x1116
  #endif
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
        return {r, native_error_kind::NATIVE_ERROR_POSIX_ERRNO, err};
      }

      template<class R>
      status<R> fail(R r) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_NONE, 0};
      }

      bool set_int(int fd, int level, int name, int value) noexcept
      {
        return ::setsockopt(fd, level, name, &value, sizeof(value)) == 0;
      }

      bool get_int(int fd, int level, int name, int* value) noexcept
      {
        socklen_t size = sizeof(*value);
        return ::getsockopt(fd, level, name, value, &size) == 0;
      }

      /// @brief Sets an int option, mapping the outcome.
      status<socket_option_result> set_option(
          int fd, int level, int name, int value) noexcept
      {
        if (set_int(fd, level, name, value))
          return {};
        return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, errno);
      }

      status<socket_open_result> open_error(int e) noexcept
      {
        using R = socket_open_result;
        switch (e)
        {
        case EAFNOSUPPORT:
        case EPROTONOSUPPORT:
          return fail(R::SOCKET_OPEN_FAMILY_UNSUPPORTED, e);
        case EACCES:
        case EPERM:
          return fail(R::SOCKET_OPEN_ACCESS_DENIED, e);
        case EMFILE:
        case ENFILE:
          return fail(R::SOCKET_OPEN_TOO_MANY_OPEN, e);
        case ENOBUFS:
        case ENOMEM:
          return fail(R::SOCKET_OPEN_NO_RESOURCES, e);
        default:
          return fail(R::SOCKET_OPEN_SYSTEM_ERROR, e);
        }
      }

      /*****************************/
      /* DATAGRAM BOOKKEEPING      */
      /*****************************/

      /// @brief Gather pieces converted per chunk: a chunk ends early when
      /// its records hold more (a single record always fits).
      constexpr size_t IOV_POOL = 256;
      static_assert(SOCKET_GATHER_MAX <= IOV_POOL);

#if OSPRIM_OS_APPLE
      /// @brief One record's native header: Apple sends one at a time.
      using msghdr_entry = msghdr;
      msghdr& header_of(msghdr& m) noexcept
      {
        return m;
      }
#else
      /// @brief One record's native header, as sendmmsg and recvmmsg take it.
      using msghdr_entry = mmsghdr;
      msghdr& header_of(mmsghdr& m) noexcept
      {
        return m.msg_hdr;
      }
#endif

      template<size_t N>
      using control_room    = detail::socket_control_room<N>;
      using receive_control = detail::socket_receive_control;
      using send_control    = detail::socket_send_control;

      /// @brief True if the IPv4-level options and control messages apply
      /// to IPv4 traffic of a socket of family `f`.
      constexpr bool ipv4_level(socket_family f) noexcept
      {
        return f == socket_family::SOCKET_FAMILY_IPV4_ONLY
               || (f == socket_family::SOCKET_FAMILY_IPV6_DUAL && !OSPRIM_OS_APPLE);
      }

      /// @brief Appends one control message at `*used`.
      template<size_t N>
      void push_control(
          control_room<N>* room, size_t* used, int level, int type, const void* data,
          size_t size) noexcept
      {
        auto* c       = reinterpret_cast<cmsghdr*>(room->bytes + *used);
        c->cmsg_len   = static_cast<decltype(c->cmsg_len)>(CMSG_LEN(size));
        c->cmsg_level = level;
        c->cmsg_type  = type;
        ::memcpy(CMSG_DATA(c), data, size);
        *used += CMSG_SPACE(size);
      }

      /// @brief The control data of one datagram to send (source address,
      /// ECN, segment size). @return Its size, 0 if the record needs none
      size_t fill_send_control(
          const datagram_send& r, socket_family f, send_control* room, int fd,
          detail::socket_class_cache& classes) noexcept
      {
        const bool local = !detail::ip_is_unspecified(r.local.address);
        if (!local && r.ecn == 0 && r.segment_size == 0)
          return 0;
        ::memset(room->bytes, 0, sizeof(room->bytes));
        // IPv4 destinations use IPv4-level messages where the socket takes them
        const bool v4 = detail::datagram_is_v4(r, f) && ipv4_level(f);
        size_t used   = 0;
        if (local && v4)
        {
          in_pktinfo p{};
          ::memcpy(&p.ipi_spec_dst, r.local.address + 12, 4);
          push_control(room, &used, IPPROTO_IP, IP_PKTINFO, &p, sizeof(p));
        }
        else if (local)
        {
          in6_pktinfo p{};
          ::memcpy(&p.ipi6_addr, r.local.address, 16);
          p.ipi6_ifindex = static_cast<decltype(p.ipi6_ifindex)>(r.local.scope_id);
          push_control(room, &used, IPPROTO_IPV6, IPV6_PKTINFO, &p, sizeof(p));
        }
        if (r.ecn != 0)
        {
          const int value = classes.get(fd, v4) | r.ecn;
          if (v4)
            push_control(room, &used, IPPROTO_IP, IP_TOS, &value, sizeof(value));
          else
            push_control(
                room, &used, IPPROTO_IPV6, IPV6_TCLASS, &value, sizeof(value));
        }
#if !OSPRIM_OS_APPLE
        if (r.segment_size != 0)
        {
          const uint16_t value = r.segment_size;
          push_control(room, &used, SOL_UDP, UDP_SEGMENT, &value, sizeof(value));
        }
#endif
        return used;
      }

      /// @brief The OS clock read once per receive call, for timestamps.
      struct receive_clock
      {
        bool read = false;
        awake_instant awake{};
        /// @brief Linux: wall nanoseconds; Apple: mach ticks
        int64_t os_now = 0;
      };

      /// @brief The awake instant of an OS timestamp.
      /// @param stamp Linux: wall nanoseconds; Apple: mach ticks
      awake_instant timestamp_to_awake(receive_clock* now, int64_t stamp) noexcept
      {
        if (!now->read)
        {
#if OSPRIM_OS_APPLE
          now->os_now = static_cast<int64_t>(::mach_absolute_time());
#else
          now->os_now = wall_now().ns;
#endif
          now->awake = awake_now();
          now->read  = true;
        }
        int64_t age = now->os_now - stamp;
#if OSPRIM_OS_APPLE
        if (age > 0)
          age = static_cast<int64_t>(
              static_cast<uint64_t>(age) * detail::g_clock.mach_numer
              / detail::g_clock.mach_denom);
#endif
        return detail::received_at_from_age(now->awake, age);
      }

      /// @brief Reads the extras of a received datagram from its control data.
      void read_control(msghdr& m, receive_clock* now, datagram_receive* r) noexcept
      {
        if (m.msg_controllen == 0)
          return;
        for (cmsghdr* c = CMSG_FIRSTHDR(&m); c != nullptr; c = CMSG_NXTHDR(&m, c))
        {
          const unsigned char* data = CMSG_DATA(c);
          if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO)
          {
            in_pktinfo p;
            ::memcpy(&p, data, sizeof(p));
            r->local             = ip_endpoint{};
            r->local.address[10] = 0xff;
            r->local.address[11] = 0xff;
            ::memcpy(r->local.address + 12, &p.ipi_addr, 4);
            r->interface_index = static_cast<uint32_t>(p.ipi_ifindex);
            r->present |= datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS;
          }
          else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO)
          {
            in6_pktinfo p;
            ::memcpy(&p, data, sizeof(p));
            r->local = ip_endpoint{};
            ::memcpy(r->local.address, &p.ipi6_addr, 16);
            r->interface_index = static_cast<uint32_t>(p.ipi6_ifindex);
            // fe80::/10: link-local, which needs the interface to reply
            if (r->local.address[0] == 0xfe && (r->local.address[1] & 0xc0) == 0x80)
              r->local.scope_id = r->interface_index;
            r->present |= datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS;
          }
#if OSPRIM_OS_APPLE
          else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVTOS)
#else
          else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS)
#endif
          {
            r->ecn = static_cast<uint8_t>(data[0] & 3u);
            r->present |= datagram_extra::DATAGRAM_EXTRA_ECN;
          }
          else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS)
          {
            int value = 0;
            ::memcpy(&value, data, sizeof(value));
            r->ecn = static_cast<uint8_t>(value & 3);
            r->present |= datagram_extra::DATAGRAM_EXTRA_ECN;
          }
#if OSPRIM_OS_APPLE
          else if (
              c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP_MONOTONIC)
          {
            uint64_t ticks = 0;
            ::memcpy(&ticks, data, sizeof(ticks));
            r->received_at = timestamp_to_awake(now, static_cast<int64_t>(ticks));
            r->present |= datagram_extra::DATAGRAM_EXTRA_TIMESTAMP;
          }
#else
          else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS)
          {
            timespec t;
            ::memcpy(&t, data, sizeof(t));
            r->received_at = timestamp_to_awake(
                now, static_cast<int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec);
            r->present |= datagram_extra::DATAGRAM_EXTRA_TIMESTAMP;
          }
          else if (c->cmsg_level == SOL_UDP && c->cmsg_type == UDP_GRO)
          {
            int value = 0;
            ::memcpy(&value, data, sizeof(value));
            r->segment_size = static_cast<uint16_t>(value);
          }
#endif
        }
      }

      /// @brief Gather pieces one record takes: an empty datagram is sent
      /// as one zero-length piece (Apple refuses a message with none).
      size_t pieces_of(const datagram_send& r) noexcept
      {
        return r.buffer_count == 0 ? 1 : r.buffer_count;
      }

      /// @brief The native header of one datagram to send.
      /// @param pieces Room for pieces_of(r) entries
      void fill_send(
          msghdr& m, const datagram_send& r, socket_family f,
          detail::native_address* address, iovec* pieces, send_control* control,
          int fd, detail::socket_class_cache& classes) noexcept
      {
        static char empty = 0;
        m                 = msghdr{};
        if (!detail::endpoint_is_connected_peer(
                r.to)) // else no address: the connected peer
        {
          m.msg_name    = &address->base;
          m.msg_namelen = detail::endpoint_to_native(r.to, f, address);
        }
        pieces[0] = iovec{&empty, 0};
        for (uint32_t i = 0; i < r.buffer_count; ++i)
        {
          pieces[i].iov_base = const_cast<void*>(r.buffers[i].data);
          pieces[i].iov_len  = r.buffers[i].size;
        }
        m.msg_iov    = pieces;
        m.msg_iovlen = static_cast<decltype(m.msg_iovlen)>(pieces_of(r));
        const size_t control_size = fill_send_control(r, f, control, fd, classes);
        if (control_size != 0)
        {
          m.msg_control    = control->bytes;
          m.msg_controllen = static_cast<decltype(m.msg_controllen)>(control_size);
        }
      }

      /// @brief The native header of one datagram to receive.
      void fill_receive(
          msghdr& m, const datagram_receive& r, detail::native_address* address,
          iovec* piece, receive_control* control) noexcept
      {
        m               = msghdr{};
        m.msg_name      = &address->base;
        m.msg_namelen   = static_cast<socklen_t>(sizeof(*address));
        piece->iov_base = r.buffer;
        piece->iov_len  = r.capacity;
        m.msg_iov       = piece;
        m.msg_iovlen    = 1;
        m.msg_control   = control->bytes;
        m.msg_controllen =
            static_cast<decltype(m.msg_controllen)>(sizeof(control->bytes));
      }

      /// @brief Fills a record from a received header; `size` is the number
      /// of bytes copied.
      void finish_receive(
          msghdr& m, const detail::native_address& address, size_t size,
          receive_clock* now, datagram_receive* r, bool truncated = false) noexcept
      {
        r->size            = static_cast<uint32_t>(size);
        r->truncated       = truncated || (m.msg_flags & MSG_TRUNC) != 0;
        r->present         = datagram_extra::DATAGRAM_EXTRA_NONE;
        r->ecn             = 0;
        r->local           = ip_endpoint{};
        r->interface_index = 0;
        r->received_at     = awake_instant{0};
        r->segment_size    = 0;
        if (!detail::endpoint_from_native(address, &r->from))
          r->from = ip_endpoint{};
        read_control(m, now, r);
      }

      /// @param segmented The record had a segment size
      status<datagram_send_result> send_error(int e, bool segmented) noexcept
      {
        using R = datagram_send_result;
        if (segmented && e == EIO) // this route or device cannot segment
          return fail(R::DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE, e);
        if (segmented && e == EINVAL) // a segment above the path MTU, or too many
          return fail(R::DATAGRAM_SEND_TOO_LARGE, e);
        switch (e)
        {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
          return fail(R::DATAGRAM_SEND_WOULD_BLOCK, e);
        case EMSGSIZE:
          return fail(R::DATAGRAM_SEND_TOO_LARGE, e);
        case ENETUNREACH:
        case EHOSTUNREACH:
        case ENETDOWN:
        case EHOSTDOWN:
          return fail(R::DATAGRAM_SEND_UNREACHABLE, e);
        case EACCES:
        case EPERM: // Linux: refused by a firewall rule
          return fail(R::DATAGRAM_SEND_ACCESS_DENIED, e);
        case ENOBUFS:
        case ENOMEM:
          return fail(R::DATAGRAM_SEND_NO_RESOURCES, e);
        case ECONNREFUSED: // connected socket: the peer's port is closed
          return fail(R::DATAGRAM_SEND_REFUSED, e);
        default:
          return fail(R::DATAGRAM_SEND_SYSTEM_ERROR, e);
        }
      }

      status<socket_connect_result> connect_error(int e) noexcept
      {
        using R = socket_connect_result;
        switch (e)
        {
        case EINPROGRESS:
        case EALREADY: // connect called again while connecting
        case EINTR:    // the connect goes on in the background
          return fail(R::SOCKET_CONNECT_IN_PROGRESS, e);
        case EISCONN: // connect called again once connected
          return {};
        case ECONNREFUSED:
          return fail(R::SOCKET_CONNECT_REFUSED, e);
        case ENETUNREACH:
        case EHOSTUNREACH:
        case ENETDOWN:
        case EHOSTDOWN:
          return fail(R::SOCKET_CONNECT_UNREACHABLE, e);
        case ETIMEDOUT:
          return fail(R::SOCKET_CONNECT_TIMED_OUT, e);
        case EADDRNOTAVAIL:
        case EADDRINUSE:
          return fail(R::SOCKET_CONNECT_ADDRESS_UNAVAILABLE, e);
        case EACCES:
        case EPERM:
          return fail(R::SOCKET_CONNECT_ACCESS_DENIED, e);
        case EAFNOSUPPORT:
          return fail(R::SOCKET_CONNECT_WRONG_FAMILY, e);
        default:
          return fail(R::SOCKET_CONNECT_SYSTEM_ERROR, e);
        }
      }

      /// @brief Apple: the descriptor settings Linux gets from socket() and
      /// accept4() flags (close-on-exec, non-blocking), and no SIGPIPE.
      /// @return 0 on success, else the errno
      int setup_descriptor(int fd) noexcept
      {
#if OSPRIM_OS_APPLE
        const int flags = ::fcntl(fd, F_GETFL);
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || flags < 0
            || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
          return errno;
        if (!set_int(fd, SOL_SOCKET, SO_NOSIGPIPE, 1))
          return errno;
#else
        (void)fd;
#endif
        return 0;
      }

      /// @brief Applies the settings every new socket gets.
      /// @return 0 on success, else the errno
      int setup(int fd, const socket_desc& desc) noexcept
      {
        if (const int e = setup_descriptor(fd); e != 0)
          return e;
        if (desc.family != socket_family::SOCKET_FAMILY_IPV4_ONLY
            && !set_int(
                fd, IPPROTO_IPV6, IPV6_V6ONLY,
                desc.family == socket_family::SOCKET_FAMILY_IPV6_ONLY ? 1 : 0))
          return errno;
        if (desc.kind == socket_kind::SOCKET_KIND_STREAM
            && !set_int(fd, SOL_SOCKET, SO_REUSEADDR, 1))
          return errno;
        return 0;
      }
    } // namespace

    namespace detail
    {
      status<initialize_result> platform_socket_initialize() noexcept
      {
        return {};
      }

      void platform_socket_deinitialize() noexcept
      {
      }

      status<socket_open_result> platform_socket_open(
          const socket_desc& desc, native_socket_t* out) noexcept
      {
        if (desc.registered_io)
          return fail(socket_open_result::SOCKET_OPEN_UNSUPPORTED);
        const bool stream = desc.kind == socket_kind::SOCKET_KIND_STREAM;
        int type          = stream ? SOCK_STREAM : SOCK_DGRAM;
#if !OSPRIM_OS_APPLE
        type |= SOCK_NONBLOCK | SOCK_CLOEXEC;
#endif
        const int fd = ::socket(
            native_family(desc.family), type, stream ? IPPROTO_TCP : IPPROTO_UDP);
        if (fd < 0)
          return open_error(errno);
        const int e = setup(fd, desc);
        if (e != 0)
        {
          ::close(fd);
          return fail(socket_open_result::SOCKET_OPEN_SYSTEM_ERROR, e);
        }
        *out = fd;
        return {};
      }

      void platform_socket_close(socket_handle s, bool abort) noexcept
      {
        if (abort)
        {
          const linger l{1, 0};
          ::setsockopt(s.native, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        }
        ::close(s.native);
      }

      status<socket_bind_result> platform_socket_bind(
          socket_handle s, const ip_endpoint& ep) noexcept
      {
        using R = socket_bind_result;
        native_address a;
        const socklen_t size = endpoint_to_native(ep, s.family, &a);
        if (::bind(s.native, &a.base, size) == 0)
          return {};
        const int e = errno;
        switch (e)
        {
        case EADDRINUSE:
          return fail(R::SOCKET_BIND_ADDRESS_IN_USE, e);
        case EADDRNOTAVAIL:
          return fail(R::SOCKET_BIND_ADDRESS_UNAVAILABLE, e);
        case EACCES:
        case EPERM:
          return fail(R::SOCKET_BIND_ACCESS_DENIED, e);
        case EAFNOSUPPORT:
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
        socklen_t size = sizeof(a);
        const int r    = remote ? ::getpeername(s.native, &a.base, &size)
                                : ::getsockname(s.native, &a.base, &size);
        if (r != 0)
        {
          const int e = errno;
          if (e == ENOTCONN)
            return fail(R::SOCKET_ENDPOINT_NONE, e);
          return fail(R::SOCKET_ENDPOINT_SYSTEM_ERROR, e);
        }
        if (!endpoint_from_native(a, out))
          return fail(R::SOCKET_ENDPOINT_SYSTEM_ERROR);
        // An unbound socket reports port 0: a bound one never does
        if (!remote && out->port == 0)
          return fail(R::SOCKET_ENDPOINT_NONE);
        return {};
      }

      /*****************************/
      /* CONNECTIONS               */
      /*****************************/

      status<socket_listen_result> platform_socket_listen(
          socket_handle s, uint32_t backlog) noexcept
      {
        const int n = backlog > INT32_MAX ? INT32_MAX : static_cast<int>(backlog);
        if (::listen(s.native, n) == 0)
          return {};
        const int e = errno;
        if (e == EADDRINUSE)
          return fail(socket_listen_result::SOCKET_LISTEN_ADDRESS_IN_USE, e);
        return fail(socket_listen_result::SOCKET_LISTEN_SYSTEM_ERROR, e);
      }

      status<socket_accept_result> platform_socket_accept(
          socket_handle listener, native_socket_t* out, ip_endpoint* peer) noexcept
      {
        using R = socket_accept_result;
        native_address a;
        int fd = -1;
        for (;;)
        {
          socklen_t size = sizeof(a);
#if OSPRIM_OS_APPLE
          fd = ::accept(listener.native, &a.base, &size);
#else
          fd = ::accept4(
              listener.native, &a.base, &size, SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
          if (fd >= 0 || errno != EINTR)
            break;
        }
        if (fd < 0)
        {
          const int e = errno;
          switch (e)
          {
          case EAGAIN:
#if EWOULDBLOCK != EAGAIN
          case EWOULDBLOCK:
#endif
            return fail(R::SOCKET_ACCEPT_WOULD_BLOCK, e);
          case ECONNABORTED:
          case EPROTO: // Linux: a protocol error on the waiting connection
            return fail(R::SOCKET_ACCEPT_ABORTED, e);
          case EMFILE:
          case ENFILE:
            return fail(R::SOCKET_ACCEPT_TOO_MANY_OPEN, e);
          case ENOBUFS:
          case ENOMEM:
            return fail(R::SOCKET_ACCEPT_NO_RESOURCES, e);
          default:
            return fail(R::SOCKET_ACCEPT_SYSTEM_ERROR, e);
          }
        }
        if (const int e = setup_descriptor(fd); e != 0)
        {
          ::close(fd);
          return fail(R::SOCKET_ACCEPT_SYSTEM_ERROR, e);
        }
        if (!endpoint_from_native(a, peer))
          *peer = ip_endpoint{};
        *out = fd;
        return {};
      }

      status<socket_connect_result> platform_socket_connect(
          socket_handle s, const ip_endpoint& peer) noexcept
      {
        native_address a;
        const socklen_t size = endpoint_to_native(peer, s.family, &a);
        if (::connect(s.native, &a.base, size) == 0)
          return {};
        return connect_error(errno);
      }

      status<socket_connect_result> platform_socket_connect_check(
          socket_handle s) noexcept
      {
        pollfd p{s.native, POLLOUT, 0};
        int n = 0;
        do
          n = ::poll(&p, 1, 0);
        while (n < 0 && errno == EINTR);
        if (n < 0)
          return fail(socket_connect_result::SOCKET_CONNECT_SYSTEM_ERROR, errno);
        if (n == 0)
          return fail(socket_connect_result::SOCKET_CONNECT_IN_PROGRESS);
        int error = 0;
        if (!get_int(s.native, SOL_SOCKET, SO_ERROR, &error))
          return fail(socket_connect_result::SOCKET_CONNECT_SYSTEM_ERROR, errno);
        if (error != 0)
          return connect_error(error);
        return {};
      }

      status<socket_shutdown_result> platform_socket_shutdown(
          socket_handle s, socket_direction d) noexcept
      {
        const int how = d == socket_direction::SOCKET_DIRECTION_BOTH   ? SHUT_RDWR
                        : d == socket_direction::SOCKET_DIRECTION_SEND ? SHUT_WR
                                                                       : SHUT_RD;
        if (::shutdown(s.native, how) == 0)
          return {};
        const int e = errno;
        if (e == ENOTCONN)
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
        iovec pieces[SOCKET_GATHER_MAX];
        for (uint32_t i = 0; i < count; ++i)
          pieces[i] = iovec{const_cast<void*>(buffers[i].data), buffers[i].size};
        msghdr m{};
        m.msg_iov    = pieces;
        m.msg_iovlen = static_cast<decltype(m.msg_iovlen)>(count);
#if OSPRIM_OS_APPLE
        constexpr int flags = 0; // SO_NOSIGPIPE is set on the socket
#else
        constexpr int flags = MSG_NOSIGNAL;
#endif
        ssize_t n = 0;
        do
          n = ::sendmsg(s.native, &m, flags);
        while (n < 0 && errno == EINTR);
        if (n >= 0)
        {
          *sent = static_cast<size_t>(n);
          return {};
        }
        const int e = errno;
        switch (e)
        {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
          return fail(R::STREAM_SEND_WOULD_BLOCK, e);
        case ECONNRESET:
        case EPIPE:
        case ETIMEDOUT:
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
        iovec pieces[SOCKET_GATHER_MAX];
        for (uint32_t i = 0; i < count; ++i)
          pieces[i] = iovec{buffers[i].data, buffers[i].size};
        msghdr m{};
        m.msg_iov    = pieces;
        m.msg_iovlen = static_cast<decltype(m.msg_iovlen)>(count);
        ssize_t n    = 0;
        do
          n = ::recvmsg(s.native, &m, 0);
        while (n < 0 && errno == EINTR);
        if (n >= 0)
        {
          *received = static_cast<size_t>(n);
          return {};
        }
        const int e = errno;
        switch (e)
        {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
          return fail(R::STREAM_RECEIVE_WOULD_BLOCK, e);
        case ECONNRESET:
        case EPIPE:
          return fail(R::STREAM_RECEIVE_CONNECTION_RESET, e);
        case ETIMEDOUT:
          return fail(R::STREAM_RECEIVE_TIMED_OUT, e);
        default:
          return fail(R::STREAM_RECEIVE_SYSTEM_ERROR, e);
        }
      }

      status<socket_option_result> platform_socket_set_buffer_sizes(
          socket_handle s, const socket_buffer_sizes& wanted,
          socket_buffer_sizes* granted) noexcept
      {
        using R = socket_option_result;
        if (wanted.send != 0
            && !set_int(
                s.native, SOL_SOCKET, SO_SNDBUF, static_cast<int>(wanted.send)))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, errno);
        if (wanted.receive != 0
            && !set_int(
                s.native, SOL_SOCKET, SO_RCVBUF, static_cast<int>(wanted.receive)))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, errno);
        int send    = 0;
        int receive = 0;
        if (!get_int(s.native, SOL_SOCKET, SO_SNDBUF, &send)
            || !get_int(s.native, SOL_SOCKET, SO_RCVBUF, &receive))
          return fail(R::SOCKET_OPTION_SYSTEM_ERROR, errno);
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
          socket_handle s, uint32_t bytes) noexcept
      {
        // No limit: Linux stores an unsigned value whose default is
        // UINT32_MAX (-1 as an int); Apple turns the limit off for 0
        int value = bytes > INT32_MAX ? INT32_MAX : static_cast<int>(bytes);
        if (bytes == UINT32_MAX)
          value = OSPRIM_OS_APPLE ? 0 : -1;
        return set_option(s.native, IPPROTO_TCP, TCP_NOTSENT_LOWAT, value);
      }

      status<socket_option_result> platform_socket_set_broadcast(
          socket_handle s, bool on) noexcept
      {
        return set_option(s.native, SOL_SOCKET, SO_BROADCAST, on ? 1 : 0);
      }

      status<socket_option_result> platform_socket_set_dont_fragment(
          socket_handle s, bool on) noexcept
      {
        const bool v4 = s.family != socket_family::SOCKET_FAMILY_IPV6_ONLY;
        const bool v6 = s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY;
#if OSPRIM_OS_APPLE
        if (v6)
        {
          const auto r =
              set_option(s.native, IPPROTO_IPV6, IPV6_DONTFRAG, on ? 1 : 0);
          if (!r.ok())
            return r;
        }
        // Apple refuses IPv4-level options on IPv6 sockets: a dual-stack
        // socket only gets the IPv6 option
        if (v4 && !v6)
          return set_option(s.native, IPPROTO_IP, IP_DONTFRAG, on ? 1 : 0);
#else
        if (v6)
        {
          const auto r = set_option(
              s.native, IPPROTO_IPV6, IPV6_MTU_DISCOVER,
              on ? IPV6_PMTUDISC_PROBE : IPV6_PMTUDISC_DONT);
          if (!r.ok())
            return r;
        }
        if (v4)
          return set_option(
              s.native, IPPROTO_IP, IP_MTU_DISCOVER,
              on ? IP_PMTUDISC_PROBE : IP_PMTUDISC_DONT);
#endif
        return {};
      }

      status<socket_option_result> platform_socket_set_traffic_class(
          socket_handle s, traffic_class c, const ip_endpoint*, uint32_t&) noexcept
      {
        const size_t i = static_cast<size_t>(c);
#if OSPRIM_OS_APPLE
        // NET_SERVICE_TYPE_BE, _BK, _VI, _VO
        static constexpr int SERVICE_TYPES[] = {0, 1, 3, 4};
        return set_option(
            s.native, SOL_SOCKET, SO_NET_SERVICE_TYPE, SERVICE_TYPES[i]);
#else
        // The DSCP values of Windows' traffic types, in the top six bits
        static constexpr int DSCP[] = {0, 8, 40, 56};
        const int byte              = DSCP[i] << 2;
        if (s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY)
        {
          const auto r = set_option(s.native, IPPROTO_IPV6, IPV6_TCLASS, byte);
          if (!r.ok())
            return r;
        }
        if (ipv4_level(s.family))
          return set_option(s.native, IPPROTO_IP, IP_TOS, byte);
        return {};
#endif
      }

      void platform_socket_clear_traffic_class(socket_handle, uint32_t) noexcept
      {
      }

      status<socket_option_result> platform_socket_set_load_balance_group(
          socket_handle s, bool on) noexcept
      {
#if OSPRIM_OS_APPLE
        (void)s;
        (void)on;
        return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED);
#else
        return set_option(s.native, SOL_SOCKET, SO_REUSEPORT, on ? 1 : 0);
#endif
      }

      status<socket_option_result> platform_socket_set_shared_port(
          socket_handle s, bool on) noexcept
      {
#if OSPRIM_OS_APPLE
        return set_option(s.native, SOL_SOCKET, SO_REUSEPORT, on ? 1 : 0);
#else
        return set_option(s.native, SOL_SOCKET, SO_REUSEADDR, on ? 1 : 0);
#endif
      }

      /*****************************/
      /* MULTICAST                 */
      /*****************************/

      status<socket_multicast_result> platform_socket_multicast_membership(
          socket_handle s, const ip_endpoint& group, uint32_t interface_index,
          bool join) noexcept
      {
        using R  = socket_multicast_result;
        int done = -1;
#if OSPRIM_OS_APPLE
        // Apple's MCAST_JOIN_GROUP refuses interface 0: the older requests
        // let the kernel pick the interface from its routes
        if (interface_index == 0 && ip_is_v4_mapped(group.address))
        {
          ip_mreq request{};
          ::memcpy(&request.imr_multiaddr, group.address + 12, 4);
          request.imr_interface.s_addr = htonl(INADDR_ANY);
          done                         = ::setsockopt(
              s.native, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
              &request, sizeof(request));
        }
        else if (interface_index == 0)
        {
          ipv6_mreq request{};
          ::memcpy(&request.ipv6mr_multiaddr, group.address, 16);
          request.ipv6mr_interface = 0;
          done                     = ::setsockopt(
              s.native, IPPROTO_IPV6, join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP,
              &request, sizeof(request));
        }
        else
#endif
        {
          group_req request;
          const int level = multicast_request(group, interface_index, &request);
          done            = ::setsockopt(
              s.native, level, join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &request,
              sizeof(request));
        }
        if (done == 0)
          return {};
        const int e = errno;
        switch (e)
        {
        case ENODEV:
        case ENXIO:
          return fail(R::SOCKET_MULTICAST_NO_INTERFACE, e);
        case EADDRNOTAVAIL: // join: no interface reaches the group; leave: not joined
          return fail(
              join ? R::SOCKET_MULTICAST_NO_INTERFACE
                   : R::SOCKET_MULTICAST_SYSTEM_ERROR,
              e);
        case ENOBUFS:
        case ENOMEM:
        case ETOOMANYREFS: // Apple: the per-socket group limit
          return fail(R::SOCKET_MULTICAST_NO_RESOURCES, e);
        default:
          return fail(R::SOCKET_MULTICAST_SYSTEM_ERROR, e);
        }
      }

      status<socket_option_result> platform_socket_set_multicast_interface(
          socket_handle s, uint32_t interface_index) noexcept
      {
        if (s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY)
        {
          unsigned int index = interface_index;
#if OSPRIM_OS_APPLE
          // Apple refuses 0 here and has no way back to the default once
          // an interface was chosen: 0 is only accepted while none was
          if (index == 0)
          {
            socklen_t size = sizeof(index);
            if (::getsockopt(
                    s.native, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, &size)
                != 0)
              return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, errno);
            if (index != 0)
              return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED);
          }
          else
#endif
              if (::setsockopt(
                      s.native, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index,
                      sizeof(index))
                  != 0)
            return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, errno);
        }
        if (!ipv4_level(s.family))
          return {};
#if OSPRIM_OS_APPLE
        return set_option(
            s.native, IPPROTO_IP, IP_MULTICAST_IFINDEX,
            static_cast<int>(interface_index));
#else
        ip_mreqn request{};
        request.imr_ifindex = static_cast<int>(interface_index);
        if (::setsockopt(
                s.native, IPPROTO_IP, IP_MULTICAST_IF, &request, sizeof(request))
            == 0)
          return {};
        return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, errno);
#endif
      }

      status<socket_option_result> platform_socket_set_multicast_hops(
          socket_handle s, uint8_t hops) noexcept
      {
        if (s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY)
        {
          const auto r =
              set_option(s.native, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, hops);
          if (!r.ok())
            return r;
        }
        if (!ipv4_level(s.family))
          return {};
#if OSPRIM_OS_APPLE
        // The BSDs take one byte for this option
        const unsigned char value = hops;
        if (::setsockopt(
                s.native, IPPROTO_IP, IP_MULTICAST_TTL, &value, sizeof(value))
            == 0)
          return {};
        return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, errno);
#else
        return set_option(s.native, IPPROTO_IP, IP_MULTICAST_TTL, hops);
#endif
      }

      /*****************************/
      /* DATAGRAMS                 */
      /*****************************/

      status<socket_option_result> platform_socket_set_receive_extras(
          socket_handle s, datagram_extra wanted, datagram_extra* granted) noexcept
      {
        struct option
        {
          int level;
          int name;
        };
        struct extra_options
        {
          datagram_extra extra;
          option v4; ///< level 0: none
          option v6;
        };
#if OSPRIM_OS_APPLE
        constexpr int V4_PKTINFO = IP_RECVPKTINFO;
        const option timestamp   = {SOL_SOCKET, SO_TIMESTAMP_MONOTONIC};
#else
        constexpr int V4_PKTINFO = IP_PKTINFO;
        const option timestamp   = {SOL_SOCKET, SO_TIMESTAMPNS};
#endif
        const extra_options table[3] = {
            {datagram_extra::DATAGRAM_EXTRA_LOCAL_ADDRESS,
             {IPPROTO_IP, V4_PKTINFO},
             {IPPROTO_IPV6, IPV6_RECVPKTINFO}},
            {datagram_extra::DATAGRAM_EXTRA_ECN,
             {IPPROTO_IP, IP_RECVTOS},
             {IPPROTO_IPV6, IPV6_RECVTCLASS}},
            // Socket level: one option covers both IP versions
            {datagram_extra::DATAGRAM_EXTRA_TIMESTAMP, timestamp, {0, 0}},
        };
        // A dual-stack socket bound to an IPv4 address only carries IPv4
        // traffic: IPv4-level options only. Not on Apple, which refuses
        // IPv4-level options on every IPv6 socket (EINVAL)
        const bool v4_bound = !OSPRIM_OS_APPLE && dual_bound_to_ipv4(s);
        const bool v4       = ipv4_level(s.family) || v4_bound;
        const bool v6 =
            s.family != socket_family::SOCKET_FAMILY_IPV4_ONLY && !v4_bound;
        int first_error = 0;
        for (const extra_options& e : table)
        {
          const bool on           = datagram_extra_has(wanted, e.extra);
          bool ok                 = true;
          const bool socket_level = e.v4.level == SOL_SOCKET;
          if ((v4 || socket_level)
              && !set_int(s.native, e.v4.level, e.v4.name, on ? 1 : 0))
          {
            ok          = false;
            first_error = first_error != 0 ? first_error : errno;
          }
          if (v6 && !socket_level
              && !set_int(s.native, e.v6.level, e.v6.name, on ? 1 : 0))
          {
            ok          = false;
            first_error = first_error != 0 ? first_error : errno;
          }
          if (on && ok)
            *granted |= e.extra;
        }
        if (*granted != wanted)
          return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED, first_error);
        return {};
      }

      status<socket_option_result> platform_socket_segmentation_support(
          socket_handle s, socket_segmentation* out) noexcept
      {
#if OSPRIM_OS_APPLE
        (void)s;
        (void)out;
#else
        int value    = 0;
        out->send    = get_int(s.native, SOL_UDP, UDP_SEGMENT, &value);
        out->receive = get_int(s.native, SOL_UDP, UDP_GRO, &value);
#endif
        return {};
      }

      status<socket_option_result> platform_socket_set_receive_merging(
          socket_handle s, bool on) noexcept
      {
#if OSPRIM_OS_APPLE
        (void)s;
        (void)on;
        return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED);
#else
        if (set_int(s.native, SOL_UDP, UDP_GRO, on ? 1 : 0))
          return {};
        const int e = errno;
        if (e == ENOPROTOOPT) // before Linux 5.0
          return fail(socket_option_result::SOCKET_OPTION_UNSUPPORTED, e);
        return fail(socket_option_result::SOCKET_OPTION_SYSTEM_ERROR, e);
#endif
      }

      status<datagram_send_result> platform_socket_send_datagrams(
          socket_handle s, const datagram_send* records, size_t count,
          size_t* sent) noexcept
      {
        // One chunk of native bookkeeping: about 16 KiB of stack
        msghdr_entry msgs[SOCKET_BATCH_CHUNK];
        native_address addresses[SOCKET_BATCH_CHUNK];
        iovec pieces[IOV_POOL];
        send_control controls[SOCKET_BATCH_CHUNK];
        socket_class_cache classes;

        size_t done = 0;
        while (done < count)
        {
          // Convert as many records as fit, stopping before a misfit
          size_t n    = 0;
          size_t used = 0;
          while (done + n < count && n < SOCKET_BATCH_CHUNK)
          {
            const datagram_send& r = records[done + n];
            if (!datagram_fits_family(r, s.family) || used + pieces_of(r) > IOV_POOL
                || (OSPRIM_OS_APPLE && r.segment_size != 0))
              break;
            fill_send(
                header_of(msgs[n]), r, s.family, &addresses[n], pieces + used,
                &controls[n], s.native, classes);
            used += pieces_of(r);
            ++n;
          }
          if (n == 0) // the next record is refused (a record always fits the pool)
          {
            *sent = done;
            if (!datagram_fits_family(records[done], s.family))
              return fail(datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
            return fail(
                datagram_send_result::DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE);
          }

          size_t k = 0;
          while (k < n)
          {
#if OSPRIM_OS_APPLE
            const ssize_t r = ::sendmsg(s.native, &msgs[k], 0);
#else
            const int r = ::sendmmsg(
                s.native, msgs + k, static_cast<unsigned>(n - k), MSG_NOSIGNAL);
#endif
            if (r < 0)
            {
              const int e = errno;
              if (e == EINTR)
                continue;
              *sent = done + k;
              return send_error(e, records[done + k].segment_size != 0);
            }
#if OSPRIM_OS_APPLE
            k += 1;
#else
            k += static_cast<size_t>(r);
#endif
          }
          done += n;
        }
        *sent = done;
        return {};
      }

      status<datagram_receive_result> platform_socket_receive_datagrams(
          socket_handle s, datagram_receive* records, size_t count,
          size_t* received) noexcept
      {
        // One chunk of native bookkeeping: about 14 KiB of stack
        msghdr_entry msgs[SOCKET_BATCH_CHUNK];
        native_address addresses[SOCKET_BATCH_CHUNK];
        iovec pieces[SOCKET_BATCH_CHUNK];
        receive_control controls[SOCKET_BATCH_CHUNK];
        receive_clock now;

        size_t done = 0;
        while (done < count)
        {
          const size_t n =
              count - done < SOCKET_BATCH_CHUNK ? count - done : SOCKET_BATCH_CHUNK;
          for (size_t i = 0; i < n; ++i)
            fill_receive(
                header_of(msgs[i]), records[done + i], &addresses[i], &pieces[i],
                &controls[i]);

          size_t got = 0;
          int e      = 0;
#if OSPRIM_OS_APPLE
          // One call per record; stop at the first that finds nothing
          while (got < n)
          {
            const ssize_t r = ::recvmsg(s.native, &msgs[got], MSG_DONTWAIT);
            if (r < 0)
            {
              if (errno == EINTR)
                continue;
              e = errno;
              break;
            }
            finish_receive(
                msgs[got], addresses[got], static_cast<size_t>(r), &now,
                &records[done + got]);
            ++got;
          }
#else
          for (;;)
          {
            const int r = ::recvmmsg(
                s.native, msgs, static_cast<unsigned>(n), MSG_DONTWAIT, nullptr);
            if (r >= 0)
            {
              got = static_cast<size_t>(r);
              break;
            }
            if (errno != EINTR)
            {
              e = errno;
              break;
            }
          }
          for (size_t i = 0; i < got; ++i)
            finish_receive(
                msgs[i].msg_hdr, addresses[i], msgs[i].msg_len, &now,
                &records[done + i]);
#endif
          done += got;
          if (got < n)
          {
            *received = done;
            if (done == 0
                && e == ECONNREFUSED) // connected socket: the peer's port is closed
              return fail(datagram_receive_result::DATAGRAM_RECEIVE_REFUSED, e);
            if (done == 0 && e != 0 && e != EAGAIN && e != EWOULDBLOCK)
              return fail(datagram_receive_result::DATAGRAM_RECEIVE_SYSTEM_ERROR, e);
            return {};
          }
        }
        *received = done;
        return {};
      }

      /*****************************/
      /* SHARED WITH ASYNC I/O     */
      /*****************************/

      void socket_datagram_send_header(
          msghdr& m, const datagram_send& r, socket_family f,
          native_address* address, iovec* pieces, socket_send_control* control,
          int fd, socket_class_cache& classes) noexcept
      {
        fill_send(m, r, f, address, pieces, control, fd, classes);
      }

      int socket_class_cache::get(int fd, bool v4) noexcept
      {
#if OSPRIM_OS_APPLE
        (void)fd;
        (void)v4;
        return 0;
#else
        if (fd != socket)
        {
          socket  = fd;
          byte[0] = -1;
          byte[1] = -1;
        }
        int& b = byte[v4 ? 0 : 1];
        if (b < 0)
        {
          int value      = 0;
          socklen_t size = static_cast<socklen_t>(sizeof(value));
          const int r =
              v4 ? ::getsockopt(fd, IPPROTO_IP, IP_TOS, &value, &size)
                 : ::getsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &value, &size);
          if (r != 0)
            value = 0; // unknown: ECN alone, as without a class
          b = value & 0xfc;
        }
        return b;
#endif
      }

      void socket_datagram_receive_header(
          msghdr& m, const datagram_receive& r, native_address* address,
          iovec* piece, socket_receive_control* control) noexcept
      {
        fill_receive(m, r, address, piece, control);
      }

      void socket_datagram_receive_finish(
          msghdr& m, const native_address& address, size_t size, bool truncated,
          datagram_receive* r) noexcept
      {
        receive_clock now;
        finish_receive(m, address, size, &now, r, truncated);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
