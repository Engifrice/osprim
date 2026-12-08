/*****************************************************************/ /**
 * @file   net_posix.cpp
 * @brief  Network information on Linux, Android and Apple.
 *
 * - query: getifaddrs (allocated by the OS, freed before returning). An
 *   interface is a name; its index comes from if_nametoindex and its MTU
 *   from ioctl(SIOCGIFMTU) on a datagram socket opened for the call, both
 *   only for the interfaces written. UP is IFF_UP and IFF_RUNNING (enabled,
 *   with a link). Android 11+ refuses apps the link list, so its
 *   getifaddrs only reports interfaces that have an address.
 * - prefix length: the leading one bits of the netmask. Apple shortens
 *   netmasks (sa_len stops after the last nonzero byte).
 * - resolve: getaddrinfo with SOCK_DGRAM (one entry per address). Apple
 *   passes AI_DEFAULT, which makes the resolver synthesize IPv6 addresses
 *   on NAT64 networks, also for IPv4 literals. Errors are EAI_* values
 *   (EAI_SYSTEM: errno).
 * - watch (Linux): a non-blocking NETLINK_ROUTE socket subscribed to link,
 *   address and route changes; processing reads every pending message and
 *   counts once. ENOBUFS (messages lost when the socket overflowed) counts
 *   too. Android: no OS source (apps may not bind netlink sockets since
 *   Android 11): the engine reports changes from Java. Apple watches are
 *   in net_apple.cpp.
 * - certificates (Linux, Android): no OS verifier, UNSUPPORTED (Apple's
 *   is in net_apple.cpp).
 *********************************************************************/
#include "internal.hpp"

#if OSPRIM_OS_WINDOWS
  #error "net_posix.cpp is for Linux, Android and Apple only"
#endif

#include "socket_address.hpp"

#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#if OSPRIM_OS_LINUX
  #include <linux/netlink.h>
  #include <linux/rtnetlink.h>
#endif
#if OSPRIM_OS_APPLE && !defined(AI_DEFAULT)
  // netdb.h (outside the strict POSIX names): AI_V4MAPPED_CFG | AI_ADDRCONFIG
  #define AI_DEFAULT (0x00000200 | 0x00000400)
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

      /// @brief Frees the list of getifaddrs on scope exit.
      struct interface_list
      {
        ifaddrs* list             = nullptr;
        interface_list() noexcept = default;
        ~interface_list()
        {
          if (list != nullptr)
            ::freeifaddrs(list);
        }
        interface_list(const interface_list&)            = delete;
        interface_list& operator=(const interface_list&) = delete;
      };

      /// @brief The socket the MTU is asked on, opened at first use.
      struct mtu_socket
      {
        int fd                = -1;
        bool open             = false;
        mtu_socket() noexcept = default;
        ~mtu_socket()
        {
          if (fd >= 0)
            ::close(fd);
        }
        mtu_socket(const mtu_socket&)            = delete;
        mtu_socket& operator=(const mtu_socket&) = delete;

        /// @return 0 if the OS does not tell
        uint32_t mtu_of(const char* name) noexcept
        {
          if (!open)
          {
            open = true;
            fd   = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) // IPv4 disabled
              fd = ::socket(AF_INET6, SOCK_DGRAM, 0);
          }
          if (fd < 0)
            return 0;
          ifreq request;
          ::memset(&request, 0, sizeof(request));
          ::memcpy(request.ifr_name, name, ::strnlen(name, IFNAMSIZ - 1));
          if (::ioctl(fd, SIOCGIFMTU, &request) != 0 || request.ifr_mtu <= 0)
            return 0;
          return static_cast<uint32_t>(request.ifr_mtu);
        }
      };

      bool is_ip(const sockaddr* a) noexcept
      {
        return a != nullptr && (a->sa_family == AF_INET || a->sa_family == AF_INET6);
      }

      /// @brief True if two entries name the same interface. Linux:
      /// IPv4 address labels ("eth0:1") belong to the interface before the
      /// colon.
      bool same_interface(const char* a, const char* b) noexcept
      {
#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
        for (;; ++a, ++b)
        {
          const char ca = *a == ':' ? '\0' : *a;
          const char cb = *b == ':' ? '\0' : *b;
          if (ca != cb)
            return false;
          if (ca == '\0')
            return true;
        }
#else
        return ::strcmp(a, b) == 0;
#endif
      }

      /// @brief True if no entry before `e` names its interface.
      bool first_of_interface(const ifaddrs* list, const ifaddrs* e) noexcept
      {
        for (const ifaddrs* p = list; p != e; p = p->ifa_next)
          if (p->ifa_name != nullptr && same_interface(p->ifa_name, e->ifa_name))
            return false;
        return true;
      }

      /// @brief The leading one bits of the netmask of an address of `family`.
      uint8_t prefix_length(const sockaddr* mask, int family) noexcept
      {
        if (mask == nullptr)
          return 0;
        const size_t offset = family == AF_INET ? offsetof(sockaddr_in, sin_addr)
                                                : offsetof(sockaddr_in6, sin6_addr);
        size_t size         = family == AF_INET ? 4 : 16;
#if OSPRIM_OS_APPLE
        const size_t length = mask->sa_len;
        size =
            length > offset ? (length - offset < size ? length - offset : size) : 0;
#endif
        const unsigned char* bytes =
            reinterpret_cast<const unsigned char*>(mask) + offset;
        unsigned bits = 0;
        for (size_t i = 0; i < size; ++i)
        {
          unsigned b = bytes[i];
          if (b == 0xff)
          {
            bits += 8;
            continue;
          }
          while ((b & 0x80u) != 0)
          {
            ++bits;
            b = (b << 1) & 0xffu;
          }
          break;
        }
        return static_cast<uint8_t>(bits);
      }

      void fill_address(
          const ifaddrs& e, uint32_t index, net_interface_address& out) noexcept
      {
        out = net_interface_address{};
        detail::native_address a;
        ::memset(&a, 0, sizeof(a));
        const int family = e.ifa_addr->sa_family;
        ::memcpy(
            &a, e.ifa_addr,
            family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
        detail::endpoint_from_native(a, &out.address);
        detail::net_address_finish(out.address, index);
        out.prefix_length = prefix_length(e.ifa_netmask, family);
      }

      net_interface_flag flags_of(unsigned int f) noexcept
      {
        net_interface_flag flags = net_interface_flag::NET_INTERFACE_FLAG_NONE;
        if ((f & IFF_UP) != 0 && (f & IFF_RUNNING) != 0)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_UP;
        if ((f & IFF_LOOPBACK) != 0)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_LOOPBACK;
        if ((f & IFF_MULTICAST) != 0)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_MULTICAST;
        if ((f & IFF_POINTOPOINT) != 0)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_POINT_TO_POINT;
        return flags;
      }
    } // namespace

    namespace detail
    {
      status<net_interfaces_result> platform_net_interfaces_query(
          net_interface* interfaces, size_t interface_capacity,
          size_t& interface_count, net_interface_address* addresses,
          size_t address_capacity, size_t& address_count) noexcept
      {
        using R = net_interfaces_result;
        interface_list list;
        if (::getifaddrs(&list.list) != 0)
          return fail(R::NET_INTERFACES_SYSTEM_ERROR, errno);

        mtu_socket mtu;
        size_t ni = 0;
        size_t na = 0;
        for (const ifaddrs* e = list.list; e != nullptr; e = e->ifa_next)
        {
          if (e->ifa_name == nullptr || !first_of_interface(list.list, e))
            continue;
          const bool written = ni < interface_capacity;
          const uint32_t index =
              written || na < address_capacity ? ::if_nametoindex(e->ifa_name) : 0;

          // Every entry of the name: its addresses, and the union of the
          // flags (the same on each entry, but some may lack them)
          unsigned int flags = 0;
          const size_t first = na;
          for (const ifaddrs* p = e; p != nullptr; p = p->ifa_next)
          {
            if (p->ifa_name == nullptr || !same_interface(p->ifa_name, e->ifa_name))
              continue;
            flags |= p->ifa_flags;
            if (!is_ip(p->ifa_addr))
              continue;
            if (na < address_capacity)
              fill_address(*p, index, addresses[na]);
            ++na;
          }

          if (written)
          {
            net_interface& out = interfaces[ni];
            out                = net_interface{};
            out.index          = index;
            out.mtu            = mtu.mtu_of(e->ifa_name);
            out.flags          = flags_of(flags);
            out.first_address  = static_cast<uint32_t>(first);
            out.address_count  = static_cast<uint32_t>(na - first);
            net_name_copy(out.name, e->ifa_name, ::strcspn(e->ifa_name, ":"));
          }
          ++ni;
        }

        interface_count = ni;
        address_count   = na;
        if (ni > interface_capacity || na > address_capacity)
          return {
              R::NET_INTERFACES_TOO_SMALL, native_error_kind::NATIVE_ERROR_NONE, 0};
        return {};
      }

      status<net_resolve_result> platform_net_resolve(
          const char* name, size_t, ip_endpoint* results, size_t capacity,
          size_t& count) noexcept
      {
        using R = net_resolve_result;
        addrinfo hints;
        ::memset(&hints, 0, sizeof(hints));
        hints.ai_family   = AF_UNSPEC;
        hints.ai_socktype = SOCK_DGRAM; // one entry per address
#if OSPRIM_OS_APPLE
        hints.ai_flags = AI_DEFAULT;
#endif
        addrinfo* result = nullptr;
        const int e      = ::getaddrinfo(name, nullptr, &hints, &result);
        if (e != 0)
        {
          if (e == EAI_SYSTEM)
            return fail(R::NET_RESOLVE_SYSTEM_ERROR, errno);
          R r = R::NET_RESOLVE_SYSTEM_ERROR;
          if (e == EAI_NONAME)
            r = R::NET_RESOLVE_NOT_FOUND;
#ifdef EAI_NODATA
          if (e == EAI_NODATA)
            r = R::NET_RESOLVE_NOT_FOUND;
#endif
          if (e == EAI_AGAIN)
            r = R::NET_RESOLVE_TEMPORARY_FAILURE;
          return {r, native_error_kind::NATIVE_ERROR_GETADDRINFO, e};
        }

        for (const addrinfo* p = result; p != nullptr && count < capacity;
             p                 = p->ai_next)
        {
          if (p->ai_addr == nullptr
              || static_cast<size_t>(p->ai_addrlen) > sizeof(native_address))
            continue;
          native_address a;
          ::memset(&a, 0, sizeof(a));
          ::memcpy(&a, p->ai_addr, static_cast<size_t>(p->ai_addrlen));
          if (endpoint_from_native(a, &results[count]))
          {
            results[count].port = 0;
            ++count;
          }
        }
        ::freeaddrinfo(result);
        return {};
      }

#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
      // No OS verifier: only one given to initialize() answers
      status<net_certificate_result> platform_net_certificate_verify(
          const net_certificate_verify_desc&, size_t) noexcept
      {
        return {
            net_certificate_result::NET_CERTIFICATE_UNSUPPORTED,
            native_error_kind::NATIVE_ERROR_NONE, 0};
      }
#endif

#if OSPRIM_OS_LINUX
      status<net_watch_result> platform_net_watch_begin(
          net_interfaces_watch& w) noexcept
      {
        using R      = net_watch_result;
        const int fd = ::socket(
            AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
        if (fd < 0)
          return fail(R::NET_WATCH_SYSTEM_ERROR, errno);
        sockaddr_nl a;
        ::memset(&a, 0, sizeof(a));
        a.nl_family = AF_NETLINK;
        a.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR
                      | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE;
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0)
        {
          const int err = errno;
          ::close(fd);
          return fail(R::NET_WATCH_SYSTEM_ERROR, err);
        }
        w.socket = fd;
        return {};
      }

      void platform_net_watch_end(const net_interfaces_watch& w) noexcept
      {
        ::close(w.socket);
      }

      status<net_watch_result> platform_net_watch_process(
          const net_interfaces_watch& w) noexcept
      {
        bool changed = false;
        int err      = 0;
        alignas(nlmsghdr) unsigned char buffer[8192];
        for (;;)
        {
          const ssize_t n = ::recv(w.socket, buffer, sizeof(buffer), MSG_DONTWAIT);
          if (n > 0)
          {
            changed = true;
            continue;
          }
          if (n == 0)
            break;
          if (errno == EINTR)
            continue;
          if (errno == ENOBUFS) // messages were lost: something changed
          {
            changed = true;
            continue;
          }
          if (errno != EAGAIN && errno != EWOULDBLOCK)
            err = errno;
          break;
        }
        if (changed)
          net_watch_notify(w.slot, w.generation);
        if (err != 0)
          return fail(net_watch_result::NET_WATCH_SYSTEM_ERROR, err);
        return {};
      }
#elif OSPRIM_OS_ANDROID
      status<net_watch_result> platform_net_watch_begin(
          net_interfaces_watch& w) noexcept
      {
        w.socket = -1; // only net_interfaces_report_change() counts
        return {};
      }

      void platform_net_watch_end(const net_interfaces_watch&) noexcept
      {
      }
#endif
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
