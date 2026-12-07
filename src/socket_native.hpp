/*****************************************************************/ /**
 * @file   socket_native.hpp
 * @brief  Internal: the native datagram bookkeeping the try-now calls
 * (socket_posix.cpp, socket_windows.cpp) and the completion queue
 * (async_io_linux.cpp, async_io_windows.cpp) share, so a queued datagram
 * is built and decoded exactly as a try-now one. Registered I/O
 * (rio_windows.cpp) uses them too.
 *********************************************************************/
#ifndef OSPRIM_SRC_SOCKET_NATIVE_HPP
#define OSPRIM_SRC_SOCKET_NATIVE_HPP

#include "socket_address.hpp"

#if OSPRIM_OS_WINDOWS
  #include <mswsock.h>
#else
  #include <sys/uio.h>
#endif

namespace osprim
{
  inline namespace v0_1
  {
    namespace detail
    {
      /// @brief Control data of one datagram, aligned for the control
      /// message header.
      template<size_t N>
      struct socket_control_room
      {
#if OSPRIM_OS_WINDOWS
        alignas(WSACMSGHDR) char bytes[N];
#else
        alignas(cmsghdr) unsigned char bytes[N];
#endif
      };

      /// @brief Receive: packet info (IPv6 is the largest), the traffic
      /// class, a timestamp and the segment size.
      using socket_receive_control = socket_control_room<160>;
      /// @brief Send: packet info, the traffic class and the segment size.
      using socket_send_control = socket_control_room<96>;

#if OSPRIM_OS_WINDOWS
      using socket_message = WSAMSG;
      using socket_piece   = WSABUF;
#else
      using socket_message = msghdr;
      using socket_piece   = iovec;
#endif

#if !OSPRIM_OS_WINDOWS
      /// @brief A socket's traffic class bytes (ECN bits cleared), read at
      /// most once per IP version while one batch is built. On Linux, the
      /// ECN control message of a datagram replaces the whole byte, so it
      /// must carry the socket's class too. Starts over when the socket
      /// changes. Apple keeps its class elsewhere (the service type): 0.
      struct socket_class_cache
      {
        int socket  = -1;
        int byte[2] = {-1, -1};

        /// @brief The byte of the IPv4 (`v4`) or IPv6 traffic of `fd`
        /// (socket_posix.cpp).
        int get(int fd, bool v4) noexcept;
      };
#endif

      /// @brief The native header of one datagram to send: destination
      /// (none for the connected peer), pieces and control data.
      /// @param pieces Room for max(1, r.buffer_count) entries (an empty
      /// datagram is sent as one zero-length piece)
      /// @param fd, classes (POSIX) The socket, and the cache of its class
      /// shared by the headers of one batch
      /// @pre datagram_fits_family(r, f)
#if OSPRIM_OS_WINDOWS
      void socket_datagram_send_header(
          socket_message& m, const datagram_send& r, socket_family f,
          native_address* address, socket_piece* pieces,
          socket_send_control* control) noexcept;
#else
      void socket_datagram_send_header(
          socket_message& m, const datagram_send& r, socket_family f,
          native_address* address, socket_piece* pieces,
          socket_send_control* control, int fd,
          socket_class_cache& classes) noexcept;
#endif

      /// @brief The native header of one datagram to receive into `r.buffer`.
      void socket_datagram_receive_header(
          socket_message& m, const datagram_receive& r, native_address* address,
          socket_piece* piece, socket_receive_control* control) noexcept;

      /// @brief Fills the out fields of `r` from a received header: `size`
      /// bytes were copied, `truncated` if the datagram was larger (POSIX
      /// also reads MSG_TRUNC from the header).
      void socket_datagram_receive_finish(
          socket_message& m, const native_address& address, size_t size,
          bool truncated, datagram_receive* r) noexcept;

#if OSPRIM_OS_WINDOWS
      /// @brief Winsock extension functions, looked up once by initialize().
      /// A null pointer comes with the lookup error.
      struct socket_extensions
      {
        LPFN_WSARECVMSG recv_msg;
        int recv_msg_error;
        LPFN_ACCEPTEX accept_ex;
        LPFN_CONNECTEX connect_ex;
        LPFN_GETACCEPTEXSOCKADDRS get_accept_ex_sockaddrs;
        int tcp_error;
        /// @brief Registered I/O; valid if `rio_error` is 0.
        RIO_EXTENSION_FUNCTION_TABLE rio;
        int rio_error;
      };

      /// @brief The functions looked up by initialize().
      const socket_extensions& socket_extensions_get() noexcept;
#endif
    } // namespace detail
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_SRC_SOCKET_NATIVE_HPP
