/*****************************************************************/ /**
 * @file   net.hpp
 * @brief  Network information: the interfaces and their addresses, change
 * notifications, and name resolution.
 *
 * Which function do I need?
 *
 * | Goal                                          | Use                                  |
 * |-----------------------------------------------|--------------------------------------|
 * | List the interfaces and their addresses       | net_interfaces_query()               |
 * | Learn that the network changed (Wi-Fi to      | net_interfaces_watch_begin(),        |
 * | cellular, cable out, VPN up)                  | net_interfaces_watch_end()           |
 * | Linux: let the watch read its socket          | net_interfaces_watch_process()       |
 * | Android, tests: tell watches of a change      | net_interfaces_report_change()       |
 * | Resolve a host name to addresses (blocking)   | net_resolve()                        |
 * | Ask the OS whether to trust a TLS server's    | net_certificate_verify()             |
 * | certificates (blocking)                       |                                      |
 *
 * Watches:
 *
 * | Platform | Source of changes                                           |
 * |----------|-------------------------------------------------------------|
 * | Windows  | interface, address and route notifications (OS threads)     |
 * | Linux    | a netlink socket: watch it in a readiness queue, then call  |
 * |          | net_interfaces_watch_process() when it is readable          |
 * | Apple    | a path monitor (Network.framework), on a private queue      |
 * | Android  | none: apps may not bind netlink sockets (Android 11+). The  |
 * |          | engine's Java code calls net_interfaces_report_change()     |
 * |          | from a ConnectivityManager.NetworkCallback                  |
 *
 * Rules:
 * - Nothing is allocated by osprim; the OS allocates inside some calls
 *   (getifaddrs, interface tables, getaddrinfo) and osprim frees before
 *   returning.
 * - A watch only counts changes: it increments the caller's counter and
 *   wakes its waiters, and the caller queries again. No OS callback runs
 *   caller code. Bursts of changes may count once or several times.
 *********************************************************************/
#ifndef OSPRIM_NET_HPP
#define OSPRIM_NET_HPP

#include <osprim/base.hpp>
#include <osprim/clock.hpp>
#include <osprim/platform.hpp>
#include <osprim/socket.hpp>
#include <osprim/wait.hpp>

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <source_location>

namespace osprim
{
  inline namespace v0_1
  {
    /*****************************/
    /* INTERFACES                */
    /*****************************/

    /// @brief What an interface is and can do (a set of bits).
    enum class net_interface_flag : uint32_t
    {
      NET_INTERFACE_FLAG_NONE = 0,
      /// @brief Up and connected: enabled and with a link (Windows: operational
      /// status up; POSIX: IFF_UP and IFF_RUNNING)
      NET_INTERFACE_FLAG_UP = 1u << 0,
      /// @brief The loopback interface
      NET_INTERFACE_FLAG_LOOPBACK = 1u << 1,
      /// @brief Multicast can be sent and received (Windows: broadcast or
      /// loopback access type)
      NET_INTERFACE_FLAG_MULTICAST = 1u << 2,
      /// @brief A link to a single peer (VPN tunnels, cellular, PPP)
      NET_INTERFACE_FLAG_POINT_TO_POINT = 1u << 3,
    };

    constexpr net_interface_flag operator|(
        net_interface_flag a, net_interface_flag b) noexcept
    {
      return static_cast<net_interface_flag>(
          static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
    }
    constexpr net_interface_flag operator&(
        net_interface_flag a, net_interface_flag b) noexcept
    {
      return static_cast<net_interface_flag>(
          static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
    }
    constexpr net_interface_flag& operator|=(
        net_interface_flag& a, net_interface_flag b) noexcept
    {
      return a = a | b;
    }
    /// @brief True if `set` holds every bit of `bits`.
    constexpr bool net_interface_flag_has(
        net_interface_flag set, net_interface_flag bits) noexcept
    {
      return (set & bits) == bits;
    }

    /// @brief Bytes of net_interface::name, its terminating zero included.
    inline constexpr size_t NET_INTERFACE_NAME_SIZE = 64;

    /// @brief One interface.
    struct net_interface
    {
      /// @brief The interface's identifier: the scope id of its link-local
      /// addresses, the interface of the multicast calls
      uint32_t index;
      /// @brief The largest IP packet it carries, in bytes (Windows: the
      /// smallest MTU of its IP families); 0 if the OS did not tell or
      /// set no limit (Windows loopback)
      uint32_t mtu;
      net_interface_flag flags;
      /// @brief Its addresses: `address_count` entries of the address array
      /// from this index
      uint32_t first_address;
      uint32_t address_count;
      /// @brief UTF-8, zero-terminated, cut at a character boundary if
      /// longer (Windows: the name shown to users, "Wi-Fi"; POSIX: "eth0").
      /// For display and logs only: `index` identifies the interface
      char name[NET_INTERFACE_NAME_SIZE];
    };

    /// @brief One address of an interface.
    struct net_interface_address
    {
      /// @brief Port 0; `scope_id` is the interface index for link-local
      /// IPv6 (fe80::/10), 0 otherwise
      ip_endpoint address;
      /// @brief Length of the network prefix in bits (24 for a /24)
      uint8_t prefix_length;
    };

    /// @brief Result of net_interfaces_query().
    enum class net_interfaces_result : uint8_t
    {
      NET_INTERFACES_OK,
      NET_INTERFACES_TOO_SMALL, ///< An array was too small: the counts are the sizes needed (they can grow before the next call)
      NET_INTERFACES_SYSTEM_ERROR, ///< The OS refused (see native_code)
    };

    /// @brief Lists the interfaces and their unicast addresses, each
    /// interface's addresses next to each other. `interface_count` and
    /// `address_count` receive the totals, whether or not they fit; the
    /// arrays' contents are valid only on OK. Query with capacities 0 to
    /// learn the sizes.
    ///
    /// Which interfaces: Windows: those with IP enabled, with or without an
    /// address (addresses still being checked for duplicates, or found
    /// duplicate, are left out). Linux, Apple: every interface, with or
    /// without an address. Android: only interfaces with an address (apps
    /// may not list links since Android 11).
    ///
    /// Platforms: Windows: GetIpInterfaceTable, GetUnicastIpAddressTable,
    /// GetIfEntry2. POSIX: getifaddrs, and one ioctl per interface for its
    /// MTU.
    OSPRIM_API status<net_interfaces_result> net_interfaces_query(
        net_interface* interfaces, size_t interface_capacity,
        size_t& interface_count, net_interface_address* addresses,
        size_t address_capacity, size_t& address_count) noexcept;

    /*****************************/
    /* CHANGE NOTIFICATIONS      */
    /*****************************/

    /// @brief Most watches active at once in the process.
    inline constexpr size_t NET_INTERFACES_WATCH_MAX = 16;

    /// @brief True where a watch has a socket the caller must watch and
    /// process (Linux).
    inline constexpr bool NET_INTERFACES_WATCH_HAS_SOCKET = OSPRIM_OS_LINUX != 0;

    /// @brief A watch. Trivial, ended by net_interfaces_watch_end().
    struct net_interfaces_watch
    {
      uint64_t id;
      uint64_t native[3];
      /// @brief Linux: the netlink socket to watch for reading (for a
      /// readiness queue: socket_handle{socket, SOCKET_KIND_DATAGRAM, any
      /// family}). Not a socket elsewhere
      native_socket_t socket;
      uint32_t slot;
      uint32_t generation;
    };

    /// @brief Result of the watch functions.
    enum class net_watch_result : uint8_t
    {
      NET_WATCH_OK,
      NET_WATCH_TOO_MANY,     ///< NET_INTERFACES_WATCH_MAX watches are active
      NET_WATCH_SYSTEM_ERROR, ///< The OS refused (see native_code)
    };

    /// @brief Increments `counter` and wakes its waiters (wake_all) when an
    /// interface, an address or a route changes, until
    /// net_interfaces_watch_end(). Wait on it, then call
    /// net_interfaces_query() again. Apple counts once when the watch
    /// begins (the monitor reports the current path). Linux: nothing is
    /// counted until net_interfaces_watch_process() reads the socket.
    /// @pre `counter` outlives the watch
    OSPRIM_API status<net_watch_result> net_interfaces_watch_begin(
        std::atomic<wait_word_t>& counter, net_interfaces_watch& out,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Ends a watch: once it returns, its counter is no longer
    /// touched (Linux: the socket is closed; remove it from any readiness
    /// queue first).
    OSPRIM_API void net_interfaces_watch_end(
        net_interfaces_watch w,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Linux: reads every pending message of the watch's socket,
    /// without blocking, and counts once if there was any (a lost message,
    /// when the socket overflowed, counts too).
    /// @pre NET_INTERFACES_WATCH_HAS_SOCKET; one thread at a time per watch
    OSPRIM_API status<net_watch_result> net_interfaces_watch_process(
        net_interfaces_watch w) noexcept;

    /// @brief Counts a change on every active watch, from any thread: for
    /// changes the OS does not report to native code (Android), and tests.
    OSPRIM_API void net_interfaces_report_change() noexcept;

    /*****************************/
    /* NAME RESOLUTION           */
    /*****************************/

    /// @brief Longest name net_resolve() takes, in bytes (a DNS name).
    inline constexpr size_t NET_NAME_MAX = 255;

    /// @brief Result of net_resolve().
    enum class net_resolve_result : uint8_t
    {
      NET_RESOLVE_OK,
      NET_RESOLVE_NOT_FOUND, ///< The name does not exist, or has no address
      NET_RESOLVE_TEMPORARY_FAILURE, ///< No answer now (no network, server not answering): try again later
      NET_RESOLVE_SYSTEM_ERROR, ///< Any other failure (see native_code)
    };

    /// @brief Resolves a host name, or an address literal, to addresses,
    /// blocking until the OS resolver answers (run it on a thread of its
    /// own). Writes up to `capacity` addresses (port 0) in the order the OS
    /// prefers them, and their number to `count`: with a small capacity,
    /// the least preferred are left out.
    ///
    /// Uses the OS resolver, so the hosts file, VPN split DNS, private DNS
    /// and NAT64 behave as for other programs: Apple synthesizes IPv6
    /// addresses for IPv4 names and literals on IPv6-only networks (pass
    /// IPv4 literals through here too). Windows: GetAddrInfoExW, which also
    /// encodes international names; elsewhere getaddrinfo: pass such names
    /// already encoded ("xn--...").
    /// @pre `name` not null, UTF-8, 1 to NET_NAME_MAX bytes; `results` not
    /// null if `capacity` > 0
    OSPRIM_API status<net_resolve_result> net_resolve(
        const char* name, ip_endpoint* results, size_t capacity,
        size_t& count) noexcept;

    /*****************************/
    /* CERTIFICATES              */
    /*****************************/

    /// @brief One DER-encoded X.509 certificate.
    struct net_certificate
    {
      const void* der;
      size_t size;
    };

    /// @brief What net_certificate_verify() checks.
    struct net_certificate_verify_desc
    {
      /// @brief The certificates the server sent, its own first, then the
      /// intermediates (any order; extra ones are ignored)
      const net_certificate* chain;
      size_t count;
      /// @brief The name dialed: a host name ("api.example.com", a final
      /// '.' is ignored) or an IP literal ("203.0.113.7", "2001:db8::1"),
      /// matched against the certificate's names or IP addresses
      const char* server_name;
      /// @brief The OCSP response the server stapled ({nullptr, 0}: none).
      /// Lets the OS settle revocation without asking the network
      net_certificate ocsp_response;
      /// @brief The time to verify at; 0 (ns): now. For tests with fixed
      /// certificates
      wall_instant at;
      /// @brief No network request at all: revocation only from the stapled
      /// response or the OS cache, missing intermediates not fetched (the
      /// call never waits on the network; a server that left an
      /// intermediate out is then UNTRUSTED)
      bool offline;
    };

    /// @brief Result of net_certificate_verify().
    enum class net_certificate_result : uint8_t
    {
      NET_CERTIFICATE_OK,
      NET_CERTIFICATE_UNTRUSTED, ///< No path to a trusted root (unknown issuer, self-signed, missing intermediate)
      NET_CERTIFICATE_EXPIRED, ///< Expired, or not yet valid, at `at` (often a wrong clock)
      NET_CERTIFICATE_NAME_MISMATCH, ///< Not issued for server_name
      NET_CERTIFICATE_REVOKED,
      NET_CERTIFICATE_WRONG_USAGE,  ///< Not allowed for TLS servers
      NET_CERTIFICATE_BAD_ENCODING, ///< A certificate is not DER-encoded X.509
      NET_CERTIFICATE_UNSUPPORTED, ///< No OS verifier and none given to initialize() (Android, Linux)
      NET_CERTIFICATE_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Asks whether a TLS server's certificates can be trusted for
    /// `server_name`, as the OS decides for its own programs: its root
    /// store, enterprise and user trust settings. Blocks (with network
    /// requests unless `offline`: run it on a thread of its own). Only
    /// servers are verified; a game's own certificate authority and pinning
    /// are for the TLS library.
    ///
    /// The verifier given to initialize() replaces the OS's, on every
    /// platform. Otherwise:
    /// - Windows: CertGetCertificateChain (the chain's certificates in a
    ///   memory store, server authentication usage) and
    ///   CertVerifyCertificateChainPolicy (SSL policy, server name). Native
    ///   codes: HRESULT (CERT_E_*).
    /// - Apple: SecTrustEvaluateWithError with an SSL policy for the name.
    ///   Native codes: OSStatus (errSec*).
    /// - Android, Linux: UNSUPPORTED.
    ///
    /// Revocation: only the server's own certificate, and an unknown status
    /// is accepted (as browsers do). Windows: network requests time out
    /// after 10 s in total. Apple: the OS's own revocation policy.
    /// @pre `chain` holds `count` >= 1 certificates, each with `der` not
    /// null and `size` > 0; `server_name` not null, UTF-8, 1 to
    /// NET_NAME_MAX bytes; `ocsp_response.der` not null if its size > 0
    OSPRIM_API status<net_certificate_result> net_certificate_verify(
        const net_certificate_verify_desc& desc) noexcept;
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_NET_HPP
