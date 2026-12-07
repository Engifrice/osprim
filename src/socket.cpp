/*****************************************************************/ /**
 * @file   socket.cpp
 * @brief  Sockets: argument checks, address family checks and tracking.
 * The OS calls live in socket_posix.cpp and socket_windows.cpp.
 *********************************************************************/
#include "internal.hpp"

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
      bool is_stream(socket_handle s) noexcept
      {
        return s.kind == socket_kind::SOCKET_KIND_STREAM;
      }
    } // namespace

    namespace detail
    {
      status<initialize_result> socket_initialize() noexcept
      {
        return platform_socket_initialize();
      }

      void socket_deinitialize() noexcept
      {
        platform_socket_deinitialize();
      }
    } // namespace detail

    /*****************************/
    /* OPENING                   */
    /*****************************/

    status<socket_open_result> socket_open(
        const socket_desc& desc, socket_handle& out,
        std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          !desc.registered_io || desc.kind == socket_kind::SOCKET_KIND_DATAGRAM,
          "osprim::socket_open: registered_io is for DATAGRAM sockets only");
      native_socket_t native{};
      const status<socket_open_result> s =
          detail::platform_socket_open(desc, &native);
      if (!s.ok())
        return s;
      out = socket_handle{native, desc.kind, desc.family};
      detail::track_open(detail::SOCKET_TRACK_TYPE, detail::socket_key(native), loc);
      return s;
    }

    void socket_close(socket_handle s, bool abort, std::source_location loc) noexcept
    {
#if OSPRIM_TRACKING
      detail::track_meta m{};
      if (detail::track_get(
              detail::SOCKET_TRACK_TYPE, detail::socket_key(s.native), &m))
        OSPRIM_ASSERT(
            m.words[detail::SOCKET_META_IN_FLIGHT] == 0,
            "osprim::socket_close: queued operations still in flight (cancel "
            "them and collect their completions first)");
      detail::rio_socket_closing(s.native);
#endif
      detail::track_close(
          detail::SOCKET_TRACK_TYPE, detail::socket_key(s.native), loc);
      detail::platform_socket_close(s, abort && is_stream(s));
    }

    /*****************************/
    /* ADDRESSES OF A SOCKET     */
    /*****************************/

    status<socket_bind_result> socket_bind(
        socket_handle s, const ip_endpoint& ep) noexcept
    {
      OSPRIM_ASSERT(ep.reserved == 0, "osprim::socket_bind: reserved must be 0");
      if (!detail::ip_fits_family(ep, s.family))
        return {
            socket_bind_result::SOCKET_BIND_WRONG_FAMILY,
            native_error_kind::NATIVE_ERROR_NONE, 0};
      return detail::platform_socket_bind(s, ep);
    }

    status<socket_endpoint_result> socket_local_endpoint(
        socket_handle s, ip_endpoint& out) noexcept
    {
      return detail::platform_socket_endpoint(s, false, &out);
    }

    status<socket_endpoint_result> socket_remote_endpoint(
        socket_handle s, ip_endpoint& out) noexcept
    {
      return detail::platform_socket_endpoint(s, true, &out);
    }

    /*****************************/
    /* OPTIONS                   */
    /*****************************/

    status<socket_option_result> socket_set_buffer_sizes(
        socket_handle s, const socket_buffer_sizes& wanted,
        socket_buffer_sizes& granted) noexcept
    {
      OSPRIM_ASSERT(
          wanted.send <= INT32_MAX && wanted.receive <= INT32_MAX,
          "osprim::socket_set_buffer_sizes: size above INT32_MAX");
      return detail::platform_socket_set_buffer_sizes(s, wanted, &granted);
    }

    status<socket_option_result> socket_set_no_delay(
        socket_handle s, bool on) noexcept
    {
      OSPRIM_ASSERT(
          is_stream(s), "osprim::socket_set_no_delay: STREAM sockets only");
      return detail::platform_socket_set_no_delay(s, on);
    }

    status<socket_option_result> socket_set_unsent_limit(
        socket_handle s, uint32_t bytes) noexcept
    {
      OSPRIM_ASSERT(
          is_stream(s), "osprim::socket_set_unsent_limit: STREAM sockets only");
      return detail::platform_socket_set_unsent_limit(s, bytes);
    }

    status<socket_option_result> socket_set_broadcast(
        socket_handle s, bool on) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_set_broadcast: DATAGRAM sockets only");
      return detail::platform_socket_set_broadcast(s, on);
    }

    status<socket_option_result> socket_set_dont_fragment(
        socket_handle s, bool on) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_set_dont_fragment: DATAGRAM sockets only");
      return detail::platform_socket_set_dont_fragment(s, on);
    }

    status<socket_option_result> socket_set_load_balance_group(
        socket_handle s, bool on) noexcept
    {
      return detail::platform_socket_set_load_balance_group(s, on);
    }

    status<socket_option_result> socket_set_shared_port(
        socket_handle s, bool on) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_set_shared_port: DATAGRAM sockets only");
      return detail::platform_socket_set_shared_port(s, on);
    }

    status<socket_option_result> socket_set_traffic_class(
        socket_handle s, traffic_class c, const ip_endpoint* destination,
        uint32_t& flow) noexcept
    {
      OSPRIM_ASSERT(
          c <= traffic_class::TRAFFIC_CLASS_VOICE,
          "osprim::socket_set_traffic_class: invalid class");
      OSPRIM_ASSERT(
          destination == nullptr
              || (!is_stream(s) && detail::ip_fits_family(*destination, s.family)),
          "osprim::socket_set_traffic_class: a destination is for DATAGRAM sockets, "
          "in the socket's family");
      flow = 0;
      return detail::platform_socket_set_traffic_class(s, c, destination, flow);
    }

    void socket_clear_traffic_class(socket_handle s, uint32_t flow) noexcept
    {
      if (flow != 0)
        detail::platform_socket_clear_traffic_class(s, flow);
    }

    /*****************************/
    /* MULTICAST                 */
    /*****************************/

    namespace
    {
      status<socket_multicast_result> multicast_membership(
          socket_handle s, const ip_endpoint& group, uint32_t interface_index,
          bool join) noexcept
      {
        OSPRIM_ASSERT(
            !is_stream(s),
            "osprim::socket_multicast_join/leave: DATAGRAM sockets only");
        OSPRIM_ASSERT(
            group.port == 0 && group.reserved == 0 && group.scope_id == 0,
            "osprim::socket_multicast_join/leave: only the group's address is used "
            "(port, reserved and scope_id must be 0)");
        // Apple refuses IPv4-level options, joins included, on IPv6 sockets
        const bool apple_dual_v4 =
            OSPRIM_OS_APPLE && s.family == socket_family::SOCKET_FAMILY_IPV6_DUAL
            && detail::ip_is_v4_mapped(group.address);
        if (!detail::ip_is_multicast(group.address)
            || !detail::ip_fits_family(group, s.family) || apple_dual_v4)
          return {
              socket_multicast_result::SOCKET_MULTICAST_WRONG_FAMILY,
              native_error_kind::NATIVE_ERROR_NONE, 0};
        return detail::platform_socket_multicast_membership(
            s, group, interface_index, join);
      }
    } // namespace

    status<socket_multicast_result> socket_multicast_join(
        socket_handle s, const ip_endpoint& group, uint32_t interface_index) noexcept
    {
      return multicast_membership(s, group, interface_index, true);
    }

    status<socket_multicast_result> socket_multicast_leave(
        socket_handle s, const ip_endpoint& group, uint32_t interface_index) noexcept
    {
      return multicast_membership(s, group, interface_index, false);
    }

    status<socket_option_result> socket_set_multicast_interface(
        socket_handle s, uint32_t interface_index) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s),
          "osprim::socket_set_multicast_interface: DATAGRAM sockets only");
      return detail::platform_socket_set_multicast_interface(s, interface_index);
    }

    status<socket_option_result> socket_set_multicast_hops(
        socket_handle s, uint8_t hops) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_set_multicast_hops: DATAGRAM sockets only");
      return detail::platform_socket_set_multicast_hops(s, hops);
    }

    /*****************************/
    /* CONNECTIONS               */
    /*****************************/

    status<socket_listen_result> socket_listen(
        socket_handle s, uint32_t backlog) noexcept
    {
      OSPRIM_ASSERT(is_stream(s), "osprim::socket_listen: STREAM sockets only");
      return detail::platform_socket_listen(s, backlog);
    }

    status<socket_accept_result> socket_accept(
        socket_handle listener, socket_handle& out, ip_endpoint& peer,
        std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          is_stream(listener), "osprim::socket_accept: STREAM sockets only");
      native_socket_t native{};
      const status<socket_accept_result> s =
          detail::platform_socket_accept(listener, &native, &peer);
      if (!s.ok())
        return s;
      out = socket_handle{native, listener.kind, listener.family};
      detail::track_open(detail::SOCKET_TRACK_TYPE, detail::socket_key(native), loc);
      return s;
    }

    status<socket_connect_result> socket_connect(
        socket_handle s, const ip_endpoint& peer) noexcept
    {
      OSPRIM_ASSERT(
          peer.reserved == 0, "osprim::socket_connect: reserved must be 0");
      if (!detail::ip_fits_family(peer, s.family))
        return {
            socket_connect_result::SOCKET_CONNECT_WRONG_FAMILY,
            native_error_kind::NATIVE_ERROR_NONE, 0};
      return detail::platform_socket_connect(s, peer);
    }

    status<socket_connect_result> socket_connect_check(socket_handle s) noexcept
    {
      OSPRIM_ASSERT(
          is_stream(s), "osprim::socket_connect_check: STREAM sockets only");
      return detail::platform_socket_connect_check(s);
    }

    status<socket_shutdown_result> socket_shutdown(
        socket_handle s, socket_direction d) noexcept
    {
      OSPRIM_ASSERT(is_stream(s), "osprim::socket_shutdown: STREAM sockets only");
      OSPRIM_ASSERT(
          static_cast<uint8_t>(d) != 0
              && (static_cast<uint8_t>(d)
                  & ~static_cast<uint8_t>(socket_direction::SOCKET_DIRECTION_BOTH))
                     == 0,
          "osprim::socket_shutdown: empty or unknown direction");
      return detail::platform_socket_shutdown(s, d);
    }

    /*****************************/
    /* DATAGRAMS                 */
    /*****************************/

    status<socket_option_result> socket_set_receive_extras(
        socket_handle s, datagram_extra wanted, datagram_extra& granted) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_set_receive_extras: DATAGRAM sockets only");
      granted = datagram_extra::DATAGRAM_EXTRA_NONE;
      return detail::platform_socket_set_receive_extras(s, wanted, &granted);
    }

    status<socket_option_result> socket_segmentation_support(
        socket_handle s, socket_segmentation& out) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s),
          "osprim::socket_segmentation_support: DATAGRAM sockets only");
      out = socket_segmentation{false, false};
      return detail::platform_socket_segmentation_support(s, &out);
    }

    status<socket_option_result> socket_set_receive_merging(
        socket_handle s, bool on) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s),
          "osprim::socket_set_receive_merging: DATAGRAM sockets only");
      return detail::platform_socket_set_receive_merging(s, on);
    }

    status<datagram_send_result> socket_send_datagrams(
        socket_handle s, const datagram_send* records, size_t count,
        size_t& sent) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_send_datagrams: DATAGRAM sockets only");
      OSPRIM_ASSERT(
          records != nullptr || count == 0,
          "osprim::socket_send_datagrams: null records");
      for (size_t i = 0; i < count; ++i)
      {
        OSPRIM_ASSERT(
            records[i].buffer_count <= SOCKET_GATHER_MAX,
            "osprim::socket_send_datagrams: more than SOCKET_GATHER_MAX buffers");
        OSPRIM_ASSERT(
            records[i].buffers != nullptr || records[i].buffer_count == 0,
            "osprim::socket_send_datagrams: null buffers");
        OSPRIM_ASSERT(
            records[i].to.reserved == 0 && records[i].local.reserved == 0,
            "osprim::socket_send_datagrams: reserved must be 0");
        OSPRIM_ASSERT(
            records[i].ecn <= 3, "osprim::socket_send_datagrams: ecn above 3");
        if (records[i].segment_size != 0)
        {
          uint64_t total = 0;
          for (uint32_t b = 0; b < records[i].buffer_count; ++b)
            total += records[i].buffers[b].size;
          OSPRIM_ASSERT(
              (total + records[i].segment_size - 1) / records[i].segment_size
                  <= SOCKET_SEGMENTS_MAX,
              "osprim::socket_send_datagrams: more than SOCKET_SEGMENTS_MAX "
              "segments");
          (void)total; // only read by OSPRIM_ASSERT, which may be compiled out
        }
      }
      sent = 0;
      if (count == 0)
        return {};
      return detail::platform_socket_send_datagrams(s, records, count, &sent);
    }

    status<datagram_receive_result> socket_receive_datagrams(
        socket_handle s, datagram_receive* records, size_t count,
        size_t& received) noexcept
    {
      OSPRIM_ASSERT(
          !is_stream(s), "osprim::socket_receive_datagrams: DATAGRAM sockets only");
      OSPRIM_ASSERT(
          records != nullptr || count == 0,
          "osprim::socket_receive_datagrams: null records");
      received = 0;
      if (count == 0)
        return {};
      return detail::platform_socket_receive_datagrams(s, records, count, &received);
    }

    /*****************************/
    /* STREAMS                   */
    /*****************************/

    status<stream_send_result> socket_send_stream(
        socket_handle s, const socket_buffer* buffers, uint32_t count,
        size_t& sent) noexcept
    {
      OSPRIM_ASSERT(is_stream(s), "osprim::socket_send_stream: STREAM sockets only");
      OSPRIM_ASSERT(
          count <= SOCKET_GATHER_MAX,
          "osprim::socket_send_stream: more than SOCKET_GATHER_MAX buffers");
      OSPRIM_ASSERT(
          buffers != nullptr || count == 0,
          "osprim::socket_send_stream: null buffers");
      sent = 0;
      if (count == 0)
        return {};
      return detail::platform_socket_send_stream(s, buffers, count, &sent);
    }

    status<stream_receive_result> socket_receive_stream(
        socket_handle s, const socket_mutable_buffer* buffers, uint32_t count,
        size_t& received) noexcept
    {
      OSPRIM_ASSERT(
          is_stream(s), "osprim::socket_receive_stream: STREAM sockets only");
      OSPRIM_ASSERT(
          count >= 1 && count <= SOCKET_GATHER_MAX,
          "osprim::socket_receive_stream: between 1 and SOCKET_GATHER_MAX buffers");
      OSPRIM_ASSERT(
          buffers != nullptr, "osprim::socket_receive_stream: null buffers");
      uint64_t room = 0;
      for (uint32_t i = 0; i < count; ++i)
        room += buffers[i].size;
      OSPRIM_ASSERT(
          room != 0,
          "osprim::socket_receive_stream: no room (0 bytes would read as the end "
          "of the stream)");
      (void)room; // only read by OSPRIM_ASSERT, which may be compiled out
      received = 0;
      return detail::platform_socket_receive_stream(s, buffers, count, &received);
    }
  } // namespace v0_1
} // namespace osprim
