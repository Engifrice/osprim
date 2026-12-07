/*****************************************************************/ /**
 * @file   socket.hpp
 * @brief  Sockets: UDP and TCP over IPv4 and IPv6. Opening, binding,
 * endpoints, options, multicast, connections, batched datagrams, streams.
 *
 * Which function do I need?
 *
 * | Goal                                         | Use                                     |
 * |----------------------------------------------|-----------------------------------------|
 * | Open a UDP or TCP socket                     | socket_open()                           |
 * | Choose the local address and port            | socket_bind()                           |
 * | Read the bound address or the peer's         | socket_local_endpoint(),                |
 * |                                              | socket_remote_endpoint()                |
 * | Size the OS buffers                          | socket_set_buffer_sizes()               |
 * | Send small TCP writes at once                | socket_set_no_delay()                   |
 * | Bound how much TCP data waits unsent         | socket_set_unsent_limit()               |
 * | Send UDP broadcasts                          | socket_set_broadcast()                  |
 * | Probe the path MTU                           | socket_set_dont_fragment()              |
 * | Spread a port's traffic over sockets         | socket_set_load_balance_group()         |
 * | Several programs on one UDP port             | socket_set_shared_port()                |
 * | Mark traffic as voice, video or background   | socket_set_traffic_class(),             |
 * | (Wi-Fi queues, DSCP)                         | socket_clear_traffic_class()            |
 * | Receive a multicast group                    | socket_multicast_join(),                |
 * |                                              | socket_multicast_leave()                |
 * | Choose how multicast packets leave           | socket_set_multicast_interface(),       |
 * |                                              | socket_set_multicast_hops()             |
 * | Send or receive UDP datagrams in batches     | socket_send_datagrams(),                |
 * |                                              | socket_receive_datagrams()              |
 * | Arrival address, ECN, receive timestamps     | socket_set_receive_extras()             |
 * | Send many packets as one buffer (USO, GSO)   | datagram_send::segment_size,            |
 * |                                              | socket_segmentation_support()           |
 * | Receive packets merged into one buffer       | socket_set_receive_merging()            |
 * | Accept TCP connections                       | socket_listen(), socket_accept()        |
 * | Connect to a TCP server                      | socket_connect(),                       |
 * |                                              | socket_connect_check()                  |
 * | Talk to one UDP peer only                    | socket_connect(), all-zero              |
 * |                                              | datagram_send::to                       |
 * | Send or receive on a TCP connection          | socket_send_stream(),                   |
 * |                                              | socket_receive_stream()                 |
 * | Close one direction of a TCP connection      | socket_shutdown()                       |
 * | Call a platform API on the socket            | socket_native()                         |
 *
 * Rules:
 * - A socket_handle is the native socket plus its kind and family, kept so
 *   that addresses are converted without asking the OS. It is trivially
 *   copyable; copies name the same socket. The library keeps no state for
 *   it outside handle tracking.
 * - Every socket is opened non-blocking (except registered I/O sockets,
 *   see socket_desc::registered_io) and is never inherited by child
 *   processes (Apple has no atomic close-on-exec for sockets: a fork in
 *   another thread between the two calls can still inherit it).
 * - Any number of threads may use the same socket at once. Closing a
 *   socket while another thread uses it is undefined.
 * - Applied to every socket, so every OS behaves the same:
 *   - Windows: overlapped (usable with I/O completion ports);
 *   - Windows UDP: a stray ICMP "port unreachable" or "TTL expired" does
 *     not fail later receives (SIO_UDP_CONNRESET, SIO_UDP_NETRESET off);
 *   - Apple: no SIGPIPE when writing to a closed connection
 *     (SO_NOSIGPIPE; Linux and Android pass MSG_NOSIGNAL on every send);
 *   - TCP, POSIX: SO_REUSEADDR, so a server restarts on its port while old
 *     connections are in TIME_WAIT;
 *   - TCP, Windows: SO_EXCLUSIVEADDRUSE, so no other program can bind the
 *     same port and steal connections.
 * - Options apply to one socket and can be set at any time, unless their
 *   documentation says "before socket_bind()".
 * - Windows: Winsock is started by initialize() and stopped by
 *   deinitialize(); callers never call WSAStartup.
 *********************************************************************/
#ifndef OSPRIM_SOCKET_HPP
#define OSPRIM_SOCKET_HPP

#include <osprim/base.hpp>
#include <osprim/clock.hpp>
#include <osprim/platform.hpp>

#include <stddef.h>
#include <stdint.h>

#include <source_location>

namespace osprim
{
  inline namespace v0_1
  {
    /*****************************/
    /* ADDRESSES                 */
    /*****************************/

    /// @brief An IPv4 or IPv6 address and port. 24 bytes with no hidden
    /// padding: compare and hash it as raw bytes.
    ///
    /// - IPv4 addresses are stored IPv4-mapped (::ffff:a.b.c.d), the form a
    ///   dual-stack socket reports for IPv4 peers. "Any IPv4 address" is
    ///   ::ffff:0.0.0.0; "any IPv6 address" is ::.
    /// - `scope_id` is the interface index of a link-local IPv6 address
    ///   (fe80::/10), needed to reply to such a peer; 0 otherwise.
    struct ip_endpoint
    {
      /// @brief Network byte order (as written: 127.0.0.1 is ...ff ff 7f 00 00 01)
      uint8_t address[16];
      /// @brief Host byte order; 0 in socket_bind(): any free port
      uint16_t port;
      /// @brief Always 0
      uint16_t reserved;
      uint32_t scope_id;

      friend constexpr bool operator==(
          const ip_endpoint&, const ip_endpoint&) noexcept = default;
    };

    /*****************************/
    /* HANDLES                   */
    /*****************************/

#if OSPRIM_OS_WINDOWS
    /// @brief Native socket: a SOCKET.
    using native_socket_t = uintptr_t;
#else
    /// @brief Native socket: a file descriptor.
    using native_socket_t = int;
#endif

    /// @brief What the socket carries.
    enum class socket_kind : uint8_t
    {
      SOCKET_KIND_DATAGRAM, ///< UDP
      SOCKET_KIND_STREAM,   ///< TCP
    };

    /// @brief Which addresses the socket uses.
    ///
    /// | family    | addresses accepted and reported                       |
    /// |-----------|-------------------------------------------------------|
    /// | IPV6_DUAL | IPv6, and IPv4 as IPv4-mapped (one socket for both)   |
    /// | IPV6_ONLY | IPv6 only (IPv4-mapped refused: WRONG_FAMILY)         |
    /// | IPV4_ONLY | IPv4-mapped only (IPv6 refused: WRONG_FAMILY)         |
    ///
    /// IPV6_DUAL and IPV6_ONLY fail with FAMILY_UNSUPPORTED on machines
    /// with IPv6 disabled: falling back to IPV4_ONLY is the caller's choice.
    enum class socket_family : uint8_t
    {
      SOCKET_FAMILY_IPV6_DUAL,
      SOCKET_FAMILY_IPV6_ONLY,
      SOCKET_FAMILY_IPV4_ONLY,
    };

    /// @brief An open socket. Holds no valid value until a successful
    /// socket_open().
    struct socket_handle
    {
      native_socket_t native;
      socket_kind kind;
      socket_family family;
    };

    /// @brief The native socket, for platform calls. Ownership stays with
    /// `s`: do not close it.
    constexpr native_socket_t socket_native(socket_handle s) noexcept
    {
      return s.native;
    }

    /*****************************/
    /* OPENING                   */
    /*****************************/

    /// @brief Parameters of socket_open().
    struct socket_desc
    {
      socket_kind kind     = socket_kind::SOCKET_KIND_DATAGRAM;
      socket_family family = socket_family::SOCKET_FAMILY_IPV6_DUAL;
      /// @brief Windows Registered I/O (WSA_FLAG_REGISTERED_IO). Refused
      /// elsewhere (UNSUPPORTED). Windows refuses non-blocking mode and
      /// SIO_UDP_NETRESET on these sockets, so they get neither: use them
      /// through Registered I/O requests only (osprim/rio.hpp), which never
      /// block. DATAGRAM sockets only (checked).
      bool registered_io = false;
    };

    /// @brief Result of socket_open().
    enum class socket_open_result : uint8_t
    {
      SOCKET_OPEN_OK,
      SOCKET_OPEN_FAMILY_UNSUPPORTED, ///< IPv6 (or IPv4) disabled on this machine
      SOCKET_OPEN_UNSUPPORTED,        ///< registered_io outside Windows
      SOCKET_OPEN_ACCESS_DENIED, ///< Android: no INTERNET permission; sandbox rules
      SOCKET_OPEN_TOO_MANY_OPEN, ///< Process or system limit on open descriptors
      SOCKET_OPEN_NO_RESOURCES,  ///< The OS is out of buffer memory
      SOCKET_OPEN_SYSTEM_ERROR,  ///< Any other refusal (see native_code)
    };

    /// @brief Opens a socket (see Rules above for what is always applied).
    OSPRIM_API status<socket_open_result> socket_open(
        const socket_desc& desc, socket_handle& out,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Closes the socket. Never blocks: unsent TCP data keeps being
    /// sent in the background, and the connection closes normally.
    /// `abort` resets a TCP connection instead (the peer sees a reset, and
    /// unsent data is dropped); ignored for UDP. Close errors are not
    /// reported.
    /// @pre Open, and no other thread using it; no completion queue
    /// operation in flight on it (cancel and collect first; checked in
    /// tracked builds)
    OSPRIM_API void socket_close(
        socket_handle s, bool abort,
        std::source_location loc = std::source_location::current()) noexcept;

    /*****************************/
    /* ADDRESSES OF A SOCKET     */
    /*****************************/

    /// @brief Result of socket_bind().
    enum class socket_bind_result : uint8_t
    {
      SOCKET_BIND_OK,
      SOCKET_BIND_WRONG_FAMILY, ///< The address does not suit the socket's family
      SOCKET_BIND_ADDRESS_IN_USE, ///< Another socket holds the port (or no free port is left)
      SOCKET_BIND_ADDRESS_UNAVAILABLE, ///< The address is not one of this machine's
      SOCKET_BIND_ACCESS_DENIED, ///< Port below 1024 without privilege (Linux, Android);
      ///< Windows: port reserved by the system or held exclusively
      SOCKET_BIND_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Gives the socket its local address and port (port 0: the OS
    /// picks a free one; read it back with socket_local_endpoint()).
    /// @pre Open, not bound yet; `ep.reserved` is 0
    OSPRIM_API status<socket_bind_result> socket_bind(
        socket_handle s, const ip_endpoint& ep) noexcept;

    /// @brief Result of socket_local_endpoint() and socket_remote_endpoint().
    enum class socket_endpoint_result : uint8_t
    {
      SOCKET_ENDPOINT_OK,
      SOCKET_ENDPOINT_NONE,         ///< Local: not bound yet. Remote: not connected.
      SOCKET_ENDPOINT_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief The local address and port (after socket_bind(), or the ones
    /// the OS chose at connect or first send).
    /// @pre Open
    OSPRIM_API status<socket_endpoint_result> socket_local_endpoint(
        socket_handle s, ip_endpoint& out) noexcept;

    /// @brief The peer's address and port (connected sockets only).
    /// @pre Open
    OSPRIM_API status<socket_endpoint_result> socket_remote_endpoint(
        socket_handle s, ip_endpoint& out) noexcept;

    /*****************************/
    /* OPTIONS                   */
    /*****************************/

    /// @brief Result of the option setters.
    enum class socket_option_result : uint8_t
    {
      SOCKET_OPTION_OK,
      SOCKET_OPTION_UNSUPPORTED,  ///< This OS has no such option
      SOCKET_OPTION_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Sizes of the OS send and receive buffers (bytes).
    struct socket_buffer_sizes
    {
      uint32_t send;
      uint32_t receive;
    };

    /// @brief Sets the OS buffer sizes; a size of 0 leaves that buffer
    /// unchanged. `granted` receives the sizes the OS reports afterwards:
    /// Linux and Android double the request (bookkeeping overhead counted)
    /// and cap it at a system limit (net.core.wmem_max, rmem_max).
    ///
    /// TCP: Linux, Android and Windows size TCP buffers automatically, up
    /// to several MiB; setting a size locks it and turns the automatic
    /// sizing off for that buffer. A fixed 256 KiB receive buffer caps a
    /// 100 ms connection at about 20 Mbit/s: leave TCP sizes alone unless
    /// measured. UDP is never sized automatically: servers receiving many
    /// packets per tick should raise the receive size.
    /// @pre Open; each size <= INT32_MAX
    OSPRIM_API status<socket_option_result> socket_set_buffer_sizes(
        socket_handle s, const socket_buffer_sizes& wanted,
        socket_buffer_sizes& granted) noexcept;

    /// @brief Turns Nagle's algorithm off (true) or on (false; the OS
    /// default): small writes leave at once instead of waiting to be merged
    /// with later ones (TCP_NODELAY). Gather sends make it cheap to keep on
    /// for latency-sensitive streams.
    /// @pre Open, STREAM
    OSPRIM_API status<socket_option_result> socket_set_no_delay(
        socket_handle s, bool on) noexcept;

    /// @brief Limits how many bytes may wait in the send buffer without
    /// having been sent yet (TCP_NOTSENT_LOWAT): sends beyond it report
    /// "would block", so fresh data is not queued behind stale data.
    /// UINT32_MAX: no limit (the default). Linux, Android, Apple;
    /// UNSUPPORTED on Windows.
    /// @pre Open, STREAM
    OSPRIM_API status<socket_option_result> socket_set_unsent_limit(
        socket_handle s, uint32_t bytes) noexcept;

    /// @brief Allows sending to broadcast addresses (SO_BROADCAST).
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_broadcast(
        socket_handle s, bool on) noexcept;

    /// @brief true: packets carry the "don't fragment" flag, and the OS
    /// sends packets larger than its cached path MTU instead of refusing
    /// them, so the path MTU can be probed (Linux, Android:
    /// IP_PMTUDISC_PROBE; Windows: IP_DONTFRAGMENT; Apple: IP_DONTFRAG).
    /// false: the OS may fragment large packets. Both IPv4 and IPv6 traffic
    /// of a dual-stack socket are set, except on Apple: it refuses the IPv4
    /// option on IPv6 sockets, so a dual-stack socket only gets
    /// IPV6_DONTFRAG (whether that also marks its IPv4 packets is not
    /// verified: use an IPV4_ONLY socket where it matters).
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_dont_fragment(
        socket_handle s, bool on) noexcept;

    /// @brief Puts the socket in a group of sockets bound to the same
    /// address and port, among which the kernel spreads incoming packets
    /// (UDP) or connections (TCP), one thread per socket (SO_REUSEPORT on
    /// Linux and Android). Every socket of the group must set it, from the
    /// same user. UNSUPPORTED elsewhere (Apple's SO_REUSEPORT does not
    /// spread traffic).
    /// @pre Open, before socket_bind()
    OSPRIM_API status<socket_option_result> socket_set_load_balance_group(
        socket_handle s, bool on) noexcept;

    /// @brief Lets several sockets bind the same UDP port, so that each
    /// receives the multicast and broadcast packets sent to it (LAN
    /// discovery run by several programs). Unicast packets reach only one
    /// of them. Every socket sharing the port must set it (SO_REUSEADDR on
    /// Linux, Android and Windows; SO_REUSEPORT on Apple).
    /// @pre Open, DATAGRAM, before socket_bind()
    OSPRIM_API status<socket_option_result> socket_set_shared_port(
        socket_handle s, bool on) noexcept;

    /// @brief What a socket's traffic is, for the network's queues. Mostly
    /// matters on Wi-Fi, whose access points pick a queue from it; most of
    /// the internet ignores it.
    enum class traffic_class : uint8_t
    {
      TRAFFIC_CLASS_BEST_EFFORT, ///< The default
      TRAFFIC_CLASS_BACKGROUND,  ///< Bulk transfers that should yield (downloads)
      TRAFFIC_CLASS_VIDEO,       ///< Interactive video, game state
      TRAFFIC_CLASS_VOICE,       ///< Voice chat
    };

    /// @brief Marks the socket's traffic with `c`. The DSCP values are the
    /// ones Windows uses (0, 8, 40, 56), so Windows, Linux and Android mark
    /// alike; datagrams sent with an ECN value keep the class.
    ///
    /// Platforms:
    /// - Linux, Android: IP_TOS and IPV6_TCLASS (both on a dual-stack
    ///   socket). `destination` is ignored; `flow` is set to 0.
    /// - Apple: SO_NET_SERVICE_TYPE (the Wi-Fi queue; the DSCP written is
    ///   the OS's choice). `destination` is ignored; `flow` is set to 0.
    /// - Windows: a qWAVE flow (qwave.dll, loaded at initialize(); absent
    ///   on Windows Server unless its feature is installed: UNSUPPORTED).
    ///   An unconnected UDP socket needs one flow per destination; a
    ///   connected or TCP socket passes no destination. `flow` receives the
    ///   flow's id, for socket_clear_traffic_class(). Refused
    ///   (SYSTEM_ERROR): a destination without a route through a real
    ///   interface (loopback, IPv6 without an IPv6 route: ERROR_NOT_FOUND),
    ///   TCP before it connects, and the IPv4 peers of dual-stack sockets
    ///   (qWAVE does not mix families: use an IPV4_ONLY socket for them).
    ///   Windows may still leave packets unmarked, as its QoS policy
    ///   decides.
    /// @param destination The peer the class applies to, on Windows for an
    /// unconnected DATAGRAM socket only (nullptr otherwise)
    /// @param flow Receives the id to pass to socket_clear_traffic_class()
    /// (0 if there is nothing to clear)
    /// @pre Open; `destination` null, or an address of the socket's family
    /// on a DATAGRAM socket; on Windows, at most one flow per destination
    /// (clear it before setting another class)
    OSPRIM_API status<socket_option_result> socket_set_traffic_class(
        socket_handle s, traffic_class c, const ip_endpoint* destination,
        uint32_t& flow) noexcept;

    /// @brief Ends the class set with `flow` (Windows: removes the socket
    /// from that flow; call it before closing the socket, or the flow
    /// lives until deinitialize()). Does nothing for flow 0, which every
    /// other platform returns: there, set TRAFFIC_CLASS_BEST_EFFORT to
    /// unmark the socket.
    OSPRIM_API void socket_clear_traffic_class(
        socket_handle s, uint32_t flow) noexcept;

    /*****************************/
    /* MULTICAST                 */
    /*****************************/

    /// @brief Result of socket_multicast_join() and socket_multicast_leave().
    enum class socket_multicast_result : uint8_t
    {
      SOCKET_MULTICAST_OK,
      SOCKET_MULTICAST_WRONG_FAMILY, ///< Not a multicast address, or an IP version the socket's family excludes (Apple: IPv4 groups on dual-stack sockets)
      SOCKET_MULTICAST_NO_INTERFACE, ///< Join: no such interface, or none can reach the group
      SOCKET_MULTICAST_NO_RESOURCES, ///< Join: the OS limit on groups per socket (Linux: 20 IPv4 groups by default)
      SOCKET_MULTICAST_SYSTEM_ERROR, ///< Any other refusal, including joining a group twice or leaving one not joined (see native_code)
    };

    /// @brief Starts receiving the packets sent to multicast group `group`
    /// on interface `interface_index` (0: the OS picks one, the interface
    /// of its default route). The packets arrive on this socket if it is
    /// bound to the group's port (bind the unspecified address, or several
    /// programs with socket_set_shared_port()). Groups are 224.0.0.0/4 and
    /// ff00::/8. Dual-stack sockets take IPv4 groups on Linux, Android and
    /// Windows; Apple refuses them (WRONG_FAMILY): use an IPV4_ONLY socket
    /// there.
    /// Mobile platforms: iOS needs Apple's multicast entitlement; Android
    /// receives Wi-Fi multicast only while the app holds a
    /// WifiManager.MulticastLock (Java).
    /// @pre Open, DATAGRAM; only `group.address` is used: its port,
    /// reserved and scope_id are 0
    OSPRIM_API status<socket_multicast_result> socket_multicast_join(
        socket_handle s, const ip_endpoint& group,
        uint32_t interface_index) noexcept;

    /// @brief Stops receiving a group joined with socket_multicast_join()
    /// (same group and interface). Closing the socket leaves every group.
    /// @pre Open, DATAGRAM; `group` as for socket_multicast_join()
    OSPRIM_API status<socket_multicast_result> socket_multicast_leave(
        socket_handle s, const ip_endpoint& group,
        uint32_t interface_index) noexcept;

    /// @brief The interface multicast packets are sent on (0: the OS picks
    /// it from its routes, the default). Unicast traffic is unaffected.
    /// Apple: once an interface was chosen for IPv6 traffic, going back to
    /// 0 is UNSUPPORTED (the OS has no way back; open a new socket).
    /// Both IPv4 and IPv6 traffic of a dual-stack socket are set, except on
    /// Apple, which refuses IPv4-level options on IPv6 sockets: there a
    /// dual-stack socket only sets its IPv6 traffic.
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_multicast_interface(
        socket_handle s, uint32_t interface_index) noexcept;

    /// @brief How many routers multicast packets may cross (IPv4 TTL, IPv6
    /// hop limit). 1, the default, keeps them on the local network; 0
    /// keeps them on this machine. Dual-stack sockets as for
    /// socket_set_multicast_interface().
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_multicast_hops(
        socket_handle s, uint8_t hops) noexcept;

    /*****************************/
    /* CONNECTIONS               */
    /*****************************/

    /// @brief Result of socket_listen().
    enum class socket_listen_result : uint8_t
    {
      SOCKET_LISTEN_OK,
      SOCKET_LISTEN_ADDRESS_IN_USE, ///< Another socket already listens on this address and port
      SOCKET_LISTEN_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Starts accepting connections on a bound TCP socket. Up to
    /// `backlog` connections wait for socket_accept(); the OS caps it
    /// (Linux: net.core.somaxconn, 4096 by default).
    /// @pre Open, STREAM, bound (Windows refuses to listen on a socket that
    /// is not bound)
    OSPRIM_API status<socket_listen_result> socket_listen(
        socket_handle s, uint32_t backlog) noexcept;

    /// @brief Result of socket_accept().
    enum class socket_accept_result : uint8_t
    {
      SOCKET_ACCEPT_OK,
      SOCKET_ACCEPT_WOULD_BLOCK, ///< No connection is waiting
      SOCKET_ACCEPT_ABORTED, ///< A waiting connection was reset by its peer: call again
      SOCKET_ACCEPT_TOO_MANY_OPEN, ///< The process or system limit on open handles
      SOCKET_ACCEPT_NO_RESOURCES,  ///< The OS ran out of memory or buffers
      SOCKET_ACCEPT_SYSTEM_ERROR,  ///< Any other refusal (see native_code)
    };

    /// @brief Takes one waiting connection, without blocking. `out` has the
    /// listener's kind and family and the settings of an opened socket
    /// (non-blocking, not inherited by child processes, no SIGPIPE), and
    /// must be closed with socket_close(). `peer` receives the remote
    /// address.
    /// @pre `listener` is open, STREAM, listening
    OSPRIM_API status<socket_accept_result> socket_accept(
        socket_handle listener, socket_handle& out, ip_endpoint& peer,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Result of socket_connect() and socket_connect_check().
    enum class socket_connect_result : uint8_t
    {
      SOCKET_CONNECT_OK,
      SOCKET_CONNECT_IN_PROGRESS, ///< TCP: still connecting (ask again with socket_connect_check())
      SOCKET_CONNECT_WRONG_FAMILY, ///< The address does not suit the socket's family
      SOCKET_CONNECT_REFUSED,      ///< Nothing listens on the peer's port
      SOCKET_CONNECT_UNREACHABLE,  ///< No route to the peer's network or host
      SOCKET_CONNECT_TIMED_OUT,    ///< The peer never answered
      SOCKET_CONNECT_ADDRESS_UNAVAILABLE, ///< No free local port, or the local address is gone
      SOCKET_CONNECT_ACCESS_DENIED, ///< Firewall rules; broadcast address without socket_set_broadcast()
      SOCKET_CONNECT_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief TCP: starts connecting to `peer`, without blocking: usually
    /// IN_PROGRESS, then socket_connect_check() tells when it is done (the
    /// socket becomes writable then). UDP: fixes the socket's peer at once
    /// (nothing is sent). Only the peer's datagrams arrive; send to it with
    /// an all-zero datagram_send::to. If the peer's port is closed, the OS
    /// reports it once, as REFUSED on the next send or receive (Windows
    /// too: connecting turns SIO_UDP_CONNRESET back on for this socket).
    /// @pre Open; TCP: not connected yet; `peer.reserved` is 0
    OSPRIM_API status<socket_connect_result> socket_connect(
        socket_handle s, const ip_endpoint& peer) noexcept;

    /// @brief Where a TCP connect started by socket_connect() stands, asked
    /// without waiting: OK once connected, IN_PROGRESS while still
    /// connecting, or why it failed (the reason is reported once).
    /// @pre Open, STREAM, socket_connect() returned IN_PROGRESS
    OSPRIM_API status<socket_connect_result> socket_connect_check(
        socket_handle s) noexcept;

    /// @brief Directions of a connection (a set of bits).
    enum class socket_direction : uint8_t
    {
      SOCKET_DIRECTION_SEND    = 1u << 0,
      SOCKET_DIRECTION_RECEIVE = 1u << 1,
      SOCKET_DIRECTION_BOTH    = SOCKET_DIRECTION_SEND | SOCKET_DIRECTION_RECEIVE,
    };

    constexpr socket_direction operator|(
        socket_direction a, socket_direction b) noexcept
    {
      return static_cast<socket_direction>(
          static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
    }

    constexpr socket_direction operator&(
        socket_direction a, socket_direction b) noexcept
    {
      return static_cast<socket_direction>(
          static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
    }

    /// @brief Result of socket_shutdown().
    enum class socket_shutdown_result : uint8_t
    {
      SOCKET_SHUTDOWN_OK,
      SOCKET_SHUTDOWN_NOT_CONNECTED, ///< The socket is not connected
      SOCKET_SHUTDOWN_SYSTEM_ERROR,  ///< Any other refusal (see native_code)
    };

    /// @brief Closes one or both directions of a TCP connection, without
    /// closing the socket. SEND: the peer receives the end of the stream
    /// after the data already sent. RECEIVE: later receives report the end
    /// of the stream.
    /// @pre Open, STREAM; `d` is not empty
    OSPRIM_API status<socket_shutdown_result> socket_shutdown(
        socket_handle s, socket_direction d) noexcept;

    /*****************************/
    /* DATAGRAMS                 */
    /*****************************/

    /// @brief Most buffers one datagram_send may gather.
    inline constexpr uint32_t SOCKET_GATHER_MAX = 64;

    /// @brief Most packets one segmented datagram_send may be cut into
    /// (older Linux kernels refuse more than 64; kernels from 2024 on, 128).
    inline constexpr uint32_t SOCKET_SEGMENTS_MAX = 64;

    /// @brief Smallest receive capacity that never truncates a merged
    /// buffer (see socket_set_receive_merging()).
    inline constexpr uint32_t SOCKET_MERGED_MAX = 65535;

    /// @brief A piece of memory to send.
    struct socket_buffer
    {
      const void* data;
      uint32_t size;
    };

    /// @brief A piece of memory to receive into.
    struct socket_mutable_buffer
    {
      void* data;
      uint32_t size;
    };

    /// @brief One datagram to send: the pieces in `buffers` leave as a
    /// single packet, in order, without being copied together first.
    struct datagram_send
    {
      /// @brief The destination. All zero (ip_endpoint{}): the socket's
      /// connected peer (see socket_connect()), accepted on every family;
      /// a socket that is not connected refuses it. On a dual-stack socket
      /// whose peer is IPv4, `local` and `ecn` with an all-zero `to` need
      /// `local` set to an IPv4 address (the IP version of the control data
      /// is taken from `to`, else from `local`, else from the family).
      ip_endpoint to;
      /// @brief `buffer_count` pieces (0: an empty datagram)
      const socket_buffer* buffers;
      uint32_t buffer_count;
      /// @brief The local address to send from (IP_PKTINFO, IPV6_PKTINFO),
      /// for servers bound to "any address" that must reply from the
      /// address a request arrived on. All zero (or ::ffff:0.0.0.0): the
      /// OS chooses. The port is ignored; for IPv6, `scope_id` names the
      /// interface to send on (0: any).
      ip_endpoint local;
      /// @brief ECN codepoint in the two low bits (1 ECT(1), 2 ECT(0),
      /// 3 CE). 0: not ECN-capable, and no control data is sent.
      uint8_t ecn;
      /// @brief 0: one packet. Otherwise the payload is cut into packets of
      /// this many bytes (the last one may be shorter), all with the same
      /// destination, source and ECN, by the kernel or the network card
      /// (Linux UDP_SEGMENT, Windows UDP_SEND_MSG_SIZE). Where the OS cannot,
      /// the record fails with SEGMENTATION_UNAVAILABLE and nothing of it is
      /// sent: send the same bytes as one record per packet instead.
      uint16_t segment_size;
    };

    /// @brief The extras a received datagram can carry (a set of bits).
    enum class datagram_extra : uint8_t
    {
      DATAGRAM_EXTRA_NONE = 0,
      /// @brief The local address and interface the datagram arrived on
      DATAGRAM_EXTRA_LOCAL_ADDRESS = 1u << 0,
      /// @brief The ECN codepoint of the datagram
      DATAGRAM_EXTRA_ECN = 1u << 1,
      /// @brief When the OS received the datagram
      DATAGRAM_EXTRA_TIMESTAMP = 1u << 2,
    };

    constexpr datagram_extra operator|(datagram_extra a, datagram_extra b) noexcept
    {
      return static_cast<datagram_extra>(
          static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
    }
    constexpr datagram_extra operator&(datagram_extra a, datagram_extra b) noexcept
    {
      return static_cast<datagram_extra>(
          static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
    }
    constexpr datagram_extra operator~(datagram_extra a) noexcept
    {
      return static_cast<datagram_extra>(
          static_cast<uint8_t>(~static_cast<uint8_t>(a)) & 0x07u);
    }
    constexpr datagram_extra& operator|=(
        datagram_extra& a, datagram_extra b) noexcept
    {
      return a = a | b;
    }
    constexpr datagram_extra& operator&=(
        datagram_extra& a, datagram_extra b) noexcept
    {
      return a = a & b;
    }
    /// @brief True if `set` holds every bit of `bits`.
    constexpr bool datagram_extra_has(
        datagram_extra set, datagram_extra bits) noexcept
    {
      return (set & bits) == bits;
    }

    /// @brief One datagram to receive.
    struct datagram_receive
    {
      /// @brief In: where the payload goes
      void* buffer;
      /// @brief In: size of `buffer`
      uint32_t capacity;
      /// @brief Out: bytes written to `buffer`
      uint32_t size;
      /// @brief Out: the sender
      ip_endpoint from;
      /// @brief Out: the datagram was larger than `capacity`; the rest is lost
      bool truncated;
      /// @brief Out: which of the fields below this datagram carried (only
      /// extras turned on with socket_set_receive_extras() can appear)
      datagram_extra present;
      /// @brief Out: the ECN codepoint (as in datagram_send::ecn)
      uint8_t ecn;
      /// @brief Out: the local address it arrived on (port 0; `scope_id`
      /// set for link-local IPv6 only)
      ip_endpoint local;
      /// @brief Out: the index of the interface it arrived on
      uint32_t interface_index;
      /// @brief Out: when the OS received it, on the awake clock, never
      /// after the receive call (see socket_set_receive_extras())
      awake_instant received_at;
      /// @brief Out: 0, or the buffer holds several packets of the same
      /// sender merged by the OS, each this many bytes but the last (see
      /// socket_set_receive_merging()). The extras describe the first one.
      uint16_t segment_size;
    };

    /// @brief Turns the receive extras in `wanted` on and the others off.
    /// `granted` receives the extras now on. OK if every wanted extra is
    /// on; UNSUPPORTED if this OS lacks some of them (the others are on
    /// anyway; native_code is the first refusal). A dual-stack socket turns
    /// them on for IPv4 and IPv6 traffic; once bound to an IPv4 address it
    /// only carries IPv4 traffic, and only gets the IPv4 options (Windows
    /// refuses the IPv6 ones then): set the extras after socket_bind() or
    /// before, either works. Apple refuses IPv4-level options on IPv6
    /// sockets: a dual-stack socket only gets the IPv6 ones there.
    ///
    /// Timestamps are taken by the OS when the datagram arrives, and
    /// reported as the awake instant that was that long before the receive
    /// call (the OS clock is read once per call):
    /// - Linux, Android: the wall clock, just after the network driver
    ///   (SO_TIMESTAMPNS). A wall clock step between arrival and receive
    ///   skews the result; it is clamped to the receive call.
    /// - Windows: QPC ticks, at the driver boundary (SIO_TIMESTAMPING).
    ///   Build 20348 or later (Windows 11, Server 2022); UNSUPPORTED on
    ///   Windows 10. The OS may omit it for some datagrams: check `present`.
    /// - Apple: mach_absolute_time, when UDP queues the datagram
    ///   (SO_TIMESTAMP_MONOTONIC).
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_receive_extras(
        socket_handle s, datagram_extra wanted, datagram_extra& granted) noexcept;

    /// @brief What a socket can do with segmentation (see socket_segmentation_support()).
    struct socket_segmentation
    {
      /// @brief datagram_send::segment_size is accepted (it can still fail
      /// for some routes: SEGMENTATION_UNAVAILABLE)
      bool send;
      /// @brief socket_set_receive_merging() is accepted
      bool receive;
    };

    /// @brief Asks the OS which segmentation options the socket takes
    /// (Linux 4.18+ for sending and 5.0+ for receiving; Windows 10 2004+
    /// for sending, receiving where the OS has the option; never on
    /// Apple). Being
    /// accepted does not mean a network card does the work: the OS cuts
    /// the packets itself when the card cannot.
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_segmentation_support(
        socket_handle s, socket_segmentation& out) noexcept;

    /// @brief Lets the OS merge consecutive packets from the same sender
    /// into one received buffer (Linux UDP_GRO, Windows
    /// UDP_RECV_MAX_COALESCED_SIZE): fewer records per packet, reported
    /// through datagram_receive::segment_size. With merging on, give every
    /// receive at least SOCKET_MERGED_MAX bytes: a merged buffer larger
    /// than the capacity is truncated, and the packets beyond it are lost.
    /// UNSUPPORTED on Apple and older systems. Whether merging happens
    /// depends on the network card and the OS (Windows does not merge on
    /// loopback).
    /// @pre Open, DATAGRAM
    OSPRIM_API status<socket_option_result> socket_set_receive_merging(
        socket_handle s, bool on) noexcept;

    /// @brief Result of socket_send_datagrams(), about the record that
    /// stopped the batch.
    enum class datagram_send_result : uint8_t
    {
      DATAGRAM_SEND_OK,
      DATAGRAM_SEND_WOULD_BLOCK, ///< The send buffer is full: retry when writable
      DATAGRAM_SEND_WRONG_FAMILY, ///< `to` or `local` does not suit the socket's family
      DATAGRAM_SEND_TOO_LARGE, ///< Larger than the protocol allows (or the path MTU with dont_fragment)
      DATAGRAM_SEND_UNREACHABLE, ///< No route to the destination's network or host
      DATAGRAM_SEND_ACCESS_DENIED, ///< Broadcast without socket_set_broadcast(); firewall rules
      DATAGRAM_SEND_NO_RESOURCES, ///< The OS ran out of buffers (Linux: the device queue is full)
      DATAGRAM_SEND_SEGMENTATION_UNAVAILABLE, ///< `segment_size` set and this OS, route or card cannot cut it (nothing of the record sent)
      DATAGRAM_SEND_REFUSED, ///< Connected socket: the peer's port was reported closed (once; the socket keeps working)
      DATAGRAM_SEND_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Sends `count` datagrams, in order, stopping at the first one
    /// refused. `sent` receives how many were sent; on failure the status
    /// describes record `sent`, and the ones after it were not tried.
    /// Linux and Android send up to 64 records per system call
    /// (sendmmsg); Windows and Apple make one call per record.
    /// A record whose `to` does not suit the socket's family, or whose
    /// `local` is set and of the other IP version than `to`, stops the
    /// batch with WRONG_FAMILY.
    /// @pre Open, DATAGRAM; each record has at most SOCKET_GATHER_MAX
    /// buffers; `to.reserved` and `local.reserved` are 0; `ecn` <= 3; a
    /// segmented record holds at most SOCKET_SEGMENTS_MAX segments
    OSPRIM_API status<datagram_send_result> socket_send_datagrams(
        socket_handle s, const datagram_send* records, size_t count,
        size_t& sent) noexcept;

    /// @brief Result of socket_receive_datagrams().
    enum class datagram_receive_result : uint8_t
    {
      DATAGRAM_RECEIVE_OK,
      DATAGRAM_RECEIVE_REFUSED, ///< Connected socket: the peer's port was reported closed (once; the socket keeps working)
      DATAGRAM_RECEIVE_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Receives up to `count` datagrams that are already waiting,
    /// without blocking: OK with `received` 0 means none were waiting.
    /// `received` records were filled, in arrival order; an error is only
    /// reported when no record was filled (the OS reports it again on the
    /// next call otherwise). Linux and Android receive up to 64 records
    /// per system call (recvmmsg); Windows and Apple make one call per
    /// record.
    /// @pre Open, DATAGRAM
    OSPRIM_API status<datagram_receive_result> socket_receive_datagrams(
        socket_handle s, datagram_receive* records, size_t count,
        size_t& received) noexcept;

    /*****************************/
    /* STREAMS                   */
    /*****************************/

    /// @brief Result of socket_send_stream().
    enum class stream_send_result : uint8_t
    {
      STREAM_SEND_OK,
      STREAM_SEND_WOULD_BLOCK, ///< The send buffer is full: retry when writable
      STREAM_SEND_CONNECTION_RESET, ///< The connection was reset or aborted (by the peer, or the OS gave up)
      STREAM_SEND_SYSTEM_ERROR, ///< Any other refusal, including a send after socket_shutdown() (see native_code)
    };

    /// @brief Sends the `count` pieces in order, without blocking. `sent`
    /// receives how many bytes were taken: fewer than asked is normal (the
    /// send buffer filled up), and the caller sends the rest later.
    /// WOULD_BLOCK means none were taken.
    /// @pre Open, STREAM, connected; `count` <= SOCKET_GATHER_MAX
    OSPRIM_API status<stream_send_result> socket_send_stream(
        socket_handle s, const socket_buffer* buffers, uint32_t count,
        size_t& sent) noexcept;

    /// @brief Result of socket_receive_stream().
    enum class stream_receive_result : uint8_t
    {
      STREAM_RECEIVE_OK,
      STREAM_RECEIVE_WOULD_BLOCK, ///< Nothing is waiting: retry when readable
      STREAM_RECEIVE_CONNECTION_RESET, ///< The connection was reset or aborted (by the peer, or the OS gave up)
      STREAM_RECEIVE_TIMED_OUT, ///< The peer stopped answering (retransmissions or keepalives timed out)
      STREAM_RECEIVE_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Receives into the `count` pieces in order (a ring buffer
    /// that wraps gives two), without blocking. `received` receives how
    /// many bytes arrived; OK with 0 means the peer closed its sending
    /// side (end of the stream).
    /// @pre Open, STREAM, connected; 1 <= `count` <= SOCKET_GATHER_MAX;
    /// the pieces have room for at least one byte
    OSPRIM_API status<stream_receive_result> socket_receive_stream(
        socket_handle s, const socket_mutable_buffer* buffers, uint32_t count,
        size_t& received) noexcept;
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_SOCKET_HPP
