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

#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/uio.h>
#include <unistd.h>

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
#endif
#if OSPRIM_OS_APPLE
  // netinet/in.h, macOS 11 and later
  #ifndef IP_DONTFRAG
    #define IP_DONTFRAG 28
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
          detail::native_address* address, iovec* pieces) noexcept
      {
        static char empty = 0;
        m                 = msghdr{};
        m.msg_name        = &address->base;
        m.msg_namelen     = detail::endpoint_to_native(r.to, f, address);
        pieces[0]         = iovec{&empty, 0};
        for (uint32_t i = 0; i < r.buffer_count; ++i)
        {
          pieces[i].iov_base = const_cast<void*>(r.buffers[i].data);
          pieces[i].iov_len  = r.buffers[i].size;
        }
        m.msg_iov    = pieces;
        m.msg_iovlen = static_cast<decltype(m.msg_iovlen)>(pieces_of(r));
      }

      /// @brief The native header of one datagram to receive.
      void fill_receive(
          msghdr& m, const datagram_receive& r, detail::native_address* address,
          iovec* piece) noexcept
      {
        m               = msghdr{};
        m.msg_name      = &address->base;
        m.msg_namelen   = static_cast<socklen_t>(sizeof(*address));
        piece->iov_base = r.buffer;
        piece->iov_len  = r.capacity;
        m.msg_iov       = piece;
        m.msg_iovlen    = 1;
      }

      /// @brief Fills a record from a received header; `size` is the number
      /// of bytes copied.
      void finish_receive(
          const msghdr& m, const detail::native_address& address, size_t size,
          datagram_receive* r) noexcept
      {
        r->size      = static_cast<uint32_t>(size);
        r->truncated = (m.msg_flags & MSG_TRUNC) != 0;
        if (!detail::endpoint_from_native(address, &r->from))
          r->from = ip_endpoint{};
      }

      status<datagram_send_result> send_error(int e) noexcept
      {
        using R = datagram_send_result;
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
        default:
          return fail(R::DATAGRAM_SEND_SYSTEM_ERROR, e);
        }
      }

      /// @brief Applies the settings every new socket gets.
      /// @return 0 on success, else the errno
      int setup(int fd, const socket_desc& desc) noexcept
      {
#if OSPRIM_OS_APPLE
        const int flags = ::fcntl(fd, F_GETFL);
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || flags < 0
            || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
          return errno;
        if (!set_int(fd, SOL_SOCKET, SO_NOSIGPIPE, 1))
          return errno;
#endif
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
      /* DATAGRAMS                 */
      /*****************************/

      status<datagram_send_result> platform_socket_send_datagrams(
          socket_handle s, const datagram_send* records, size_t count,
          size_t* sent) noexcept
      {
        // One chunk of native bookkeeping: about 10 KiB of stack
        msghdr_entry msgs[SOCKET_BATCH_CHUNK];
        native_address addresses[SOCKET_BATCH_CHUNK];
        iovec pieces[IOV_POOL];

        size_t done = 0;
        while (done < count)
        {
          // Convert as many records as fit, stopping before a misfit
          size_t n    = 0;
          size_t used = 0;
          while (done + n < count && n < SOCKET_BATCH_CHUNK)
          {
            const datagram_send& r = records[done + n];
            if (!ip_fits_family(r.to, s.family) || used + pieces_of(r) > IOV_POOL)
              break;
            fill_send(header_of(msgs[n]), r, s.family, &addresses[n], pieces + used);
            used += pieces_of(r);
            ++n;
          }
          if (n == 0) // the next record is a misfit (a record always fits the pool)
          {
            *sent = done;
            return fail(datagram_send_result::DATAGRAM_SEND_WRONG_FAMILY);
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
              return send_error(e);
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
        msghdr_entry msgs[SOCKET_BATCH_CHUNK];
        native_address addresses[SOCKET_BATCH_CHUNK];
        iovec pieces[SOCKET_BATCH_CHUNK];

        size_t done = 0;
        while (done < count)
        {
          const size_t n =
              count - done < SOCKET_BATCH_CHUNK ? count - done : SOCKET_BATCH_CHUNK;
          for (size_t i = 0; i < n; ++i)
            fill_receive(
                header_of(msgs[i]), records[done + i], &addresses[i], &pieces[i]);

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
                msgs[got], addresses[got], static_cast<size_t>(r),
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
                msgs[i].msg_hdr, addresses[i], msgs[i].msg_len, &records[done + i]);
#endif
          done += got;
          if (got < n)
          {
            *received = done;
            if (done == 0 && e != 0 && e != EAGAIN && e != EWOULDBLOCK)
              return fail(datagram_receive_result::DATAGRAM_RECEIVE_SYSTEM_ERROR, e);
            return {};
          }
        }
        *received = done;
        return {};
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
