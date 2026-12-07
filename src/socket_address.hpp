/*****************************************************************/ /**
 * @file   socket_address.hpp
 * @brief  Internal: the socket system headers, and conversions between
 * ip_endpoint and the OS socket addresses (the structures have the same
 * fields on every platform).
 *********************************************************************/
#ifndef OSPRIM_SRC_SOCKET_ADDRESS_HPP
#define OSPRIM_SRC_SOCKET_ADDRESS_HPP

#include "internal.hpp"

#if OSPRIM_OS_WINDOWS
  #include "win32.hpp"
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
#endif

#include <string.h>

namespace osprim
{
  inline namespace v0_1
  {
    namespace detail
    {
      /// @brief A native socket address large enough for IPv4 and IPv6.
      union native_address
      {
        sockaddr base;
        sockaddr_in v4;
        sockaddr_in6 v6;
      };

      /// @brief The OS address family of a socket family.
      inline int native_family(socket_family f) noexcept
      {
        return f == socket_family::SOCKET_FAMILY_IPV4_ONLY ? AF_INET : AF_INET6;
      }

      /// @brief `ep` as the address a socket of family `f` takes.
      /// @pre ip_fits_family(ep, f)
      /// @return The size of the address written to `out`
      inline socklen_t endpoint_to_native(
          const ip_endpoint& ep, socket_family f, native_address* out) noexcept
      {
        ::memset(out, 0, sizeof(*out));
        if (f == socket_family::SOCKET_FAMILY_IPV4_ONLY)
        {
          out->v4.sin_family = AF_INET;
          out->v4.sin_port   = htons(ep.port);
#if OSPRIM_OS_APPLE
          // Calls taking an address argument fill the length in themselves;
          // an address inside a structure (group_req) must carry it
          out->v4.sin_len = sizeof(sockaddr_in);
#endif
          ::memcpy(&out->v4.sin_addr, ep.address + 12, 4);
          return static_cast<socklen_t>(sizeof(sockaddr_in));
        }
        out->v6.sin6_family = AF_INET6;
        out->v6.sin6_port   = htons(ep.port);
#if OSPRIM_OS_APPLE
        out->v6.sin6_len = sizeof(sockaddr_in6);
#endif
        ::memcpy(&out->v6.sin6_addr, ep.address, 16);
        out->v6.sin6_scope_id = ep.scope_id;
        return static_cast<socklen_t>(sizeof(sockaddr_in6));
      }

      /// @brief The MCAST_JOIN_GROUP / MCAST_LEAVE_GROUP request for `group`
      /// on interface `interface_index`. IPv4 groups use the IPv4-level
      /// option, also on dual-stack sockets (the IPv6-level one only takes
      /// IPv6 groups). @return The option level
      inline int multicast_request(
          const ip_endpoint& group, uint32_t interface_index,
          group_req* out) noexcept
      {
        ::memset(out, 0, sizeof(*out));
        out->gr_interface = interface_index;
        const bool v4     = ip_is_v4_mapped(group.address);
        native_address a;
        const socklen_t size = endpoint_to_native(
            group,
            v4 ? socket_family::SOCKET_FAMILY_IPV4_ONLY
               : socket_family::SOCKET_FAMILY_IPV6_ONLY,
            &a);
        ::memcpy(&out->gr_group, &a, static_cast<size_t>(size));
        return v4 ? IPPROTO_IP : IPPROTO_IPV6;
      }

      /// @brief True if `s` is a dual-stack socket bound to an IPv4 address:
      /// it only carries IPv4 traffic, and Windows refuses IPv6-level
      /// options on it.
      inline bool dual_bound_to_ipv4(socket_handle s) noexcept
      {
        if (s.family != socket_family::SOCKET_FAMILY_IPV6_DUAL)
          return false;
        native_address a;
        socklen_t size = static_cast<socklen_t>(sizeof(a));
#if OSPRIM_OS_WINDOWS
        if (::getsockname(static_cast<SOCKET>(s.native), &a.base, &size) != 0)
#else
        if (::getsockname(s.native, &a.base, &size) != 0)
#endif
          return false; // Windows: not bound
        if (a.base.sa_family == AF_INET)
          return true;
        if (a.base.sa_family != AF_INET6 || a.v6.sin6_port == 0)
          return false;
        uint8_t bytes[16];
        ::memcpy(bytes, &a.v6.sin6_addr, 16);
        return ip_is_v4_mapped(bytes);
      }

      /// @brief An OS address as an ip_endpoint (IPv4 becomes IPv4-mapped).
      /// @return false if the address is neither IPv4 nor IPv6
      inline bool endpoint_from_native(
          const native_address& a, ip_endpoint* out) noexcept
      {
        ::memset(out, 0, sizeof(*out));
        if (a.base.sa_family == AF_INET)
        {
          out->address[10] = 0xff;
          out->address[11] = 0xff;
          ::memcpy(out->address + 12, &a.v4.sin_addr, 4);
          out->port = ntohs(a.v4.sin_port);
          return true;
        }
        if (a.base.sa_family == AF_INET6)
        {
          ::memcpy(out->address, &a.v6.sin6_addr, 16);
          out->port     = ntohs(a.v6.sin6_port);
          out->scope_id = a.v6.sin6_scope_id;
          return true;
        }
        return false;
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_SRC_SOCKET_ADDRESS_HPP
