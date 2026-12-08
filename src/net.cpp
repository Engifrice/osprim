/*****************************************************************/ /**
 * @file   net.cpp
 * @brief  Platform-independent network information code: preconditions,
 * the table of watches, tracking. The mechanisms live in the platform
 * sources.
 *
 * Watches: OS callbacks can still be running, or be about to run, when
 * their watch ends (NSNotificationCenter-like sources do not wait for
 * them, and a Linux caller may process a socket late). So no OS callback
 * holds a counter: each finds it in this table, under a lock, by slot and
 * generation. Once net_interfaces_watch_end() has cleared the slot, a late
 * callback finds nothing and the counter is no longer touched.
 *********************************************************************/
#include "internal.hpp"

#include <string.h>

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
      constexpr const char* NET_WATCH_TRACK_TYPE = "net_interfaces_watch";

      struct watch_slot
      {
        std::atomic<wait_word_t>* counter;
        uint32_t generation;
      };

      watch_slot g_watches[NET_INTERFACES_WATCH_MAX]{};
      std::atomic_flag g_watches_lock; // clear (C++20)

      /// @brief Held for a few loads and stores only: spinning is cheaper
      /// than an OS lock, and needs no initialization.
      struct watches_lock
      {
        watches_lock() noexcept
        {
          while (g_watches_lock.test_and_set(std::memory_order_acquire))
            while (g_watches_lock.test(std::memory_order_relaxed))
              yield_thread();
        }
        ~watches_lock() { g_watches_lock.clear(std::memory_order_release); }
        watches_lock(const watches_lock&)            = delete;
        watches_lock& operator=(const watches_lock&) = delete;
      };

      /// @pre The lock is held
      void count_change(watch_slot& w) noexcept
      {
        w.counter->fetch_add(1, std::memory_order_release);
        wake_all(*w.counter);
      }
    } // namespace

    namespace detail
    {
      void net_watch_notify(uint32_t slot, uint32_t generation) noexcept
      {
        if (slot >= NET_INTERFACES_WATCH_MAX)
          return;
        watches_lock lock;
        watch_slot& w = g_watches[slot];
        if (w.counter == nullptr || w.generation != generation)
          return; // ended
        count_change(w);
      }

      void net_name_copy(
          char (&out)[NET_INTERFACE_NAME_SIZE], const char* name,
          size_t size) noexcept
      {
        if (size >= NET_INTERFACE_NAME_SIZE)
        {
          size = NET_INTERFACE_NAME_SIZE - 1;
          // Back to the first byte of a character (continuation bytes are
          // 10xxxxxx)
          while (size > 0 && (static_cast<unsigned char>(name[size]) & 0xC0) == 0x80)
            --size;
        }
        ::memcpy(out, name, size);
        out[size] = '\0';
      }

      void net_address_finish(ip_endpoint& a, uint32_t interface_index) noexcept
      {
        a.port = 0;
        const bool link_local =
            a.address[0] == 0xfe && (a.address[1] & 0xc0) == 0x80;
        if (!link_local)
        {
          a.scope_id = 0;
          return;
        }
        // Zero in a link-local address (its prefix is fe80::/64); KAME
        // stacks store the interface there
        a.address[2] = 0;
        a.address[3] = 0;
        a.scope_id   = interface_index;
      }
    } // namespace detail

    /*****************************/
    /* INTERFACES                */
    /*****************************/

    status<net_interfaces_result> net_interfaces_query(
        net_interface* interfaces, size_t interface_capacity,
        size_t& interface_count, net_interface_address* addresses,
        size_t address_capacity, size_t& address_count) noexcept
    {
      OSPRIM_ASSERT(
          interfaces != nullptr || interface_capacity == 0,
          "osprim::net_interfaces_query: null interfaces with a capacity");
      OSPRIM_ASSERT(
          addresses != nullptr || address_capacity == 0,
          "osprim::net_interfaces_query: null addresses with a capacity");
      interface_count = 0;
      address_count   = 0;
      return detail::platform_net_interfaces_query(
          interfaces, interface_capacity, interface_count, addresses,
          address_capacity, address_count);
    }

    /*****************************/
    /* CHANGE NOTIFICATIONS      */
    /*****************************/

    status<net_watch_result> net_interfaces_watch_begin(
        std::atomic<wait_word_t>& counter, net_interfaces_watch& out,
        std::source_location loc) noexcept
    {
      out           = net_interfaces_watch{};
      uint32_t slot = NET_INTERFACES_WATCH_MAX;
      {
        watches_lock lock;
        for (uint32_t i = 0; i < NET_INTERFACES_WATCH_MAX; ++i)
        {
          if (g_watches[i].counter == nullptr)
          {
            slot                 = i;
            g_watches[i].counter = &counter;
            out.generation       = ++g_watches[i].generation;
            break;
          }
        }
      }
      if (slot == NET_INTERFACES_WATCH_MAX)
        return {
            net_watch_result::NET_WATCH_TOO_MANY,
            native_error_kind::NATIVE_ERROR_NONE, 0};
      out.slot     = slot;
      const auto s = detail::platform_net_watch_begin(out);
      if (!s.ok())
      {
        {
          watches_lock lock;
          g_watches[slot].counter = nullptr;
        }
        out = net_interfaces_watch{};
        return s;
      }
      out.id = detail::next_handle_id();
      detail::track_open(NET_WATCH_TRACK_TYPE, out.id, loc);
      return s;
    }

    void net_interfaces_watch_end(
        net_interfaces_watch w, std::source_location loc) noexcept
    {
      OSPRIM_ASSERT(
          w.id != 0 && w.slot < NET_INTERFACES_WATCH_MAX,
          "osprim::net_interfaces_watch_end: not a watch");
      detail::track_close(NET_WATCH_TRACK_TYPE, w.id, loc);
      detail::platform_net_watch_end(w);
      // A callback still in flight finds the slot empty, or holding a newer
      // generation
      watches_lock lock;
      if (g_watches[w.slot].generation == w.generation)
        g_watches[w.slot].counter = nullptr;
    }

    status<net_watch_result> net_interfaces_watch_process(
        net_interfaces_watch w) noexcept
    {
#if OSPRIM_OS_LINUX
      OSPRIM_ASSERT(
          w.id != 0 && w.slot < NET_INTERFACES_WATCH_MAX,
          "osprim::net_interfaces_watch_process: not a watch");
      return detail::platform_net_watch_process(w);
#else
      (void)w;
      OSPRIM_ASSERT(
          false,
          "osprim::net_interfaces_watch_process: watches have no socket here");
      return {
          net_watch_result::NET_WATCH_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
#endif
    }

    void net_interfaces_report_change() noexcept
    {
      watches_lock lock;
      for (watch_slot& w : g_watches)
        if (w.counter != nullptr)
          count_change(w);
    }

    /*****************************/
    /* NAME RESOLUTION           */
    /*****************************/

    status<net_resolve_result> net_resolve(
        const char* name, ip_endpoint* results, size_t capacity,
        size_t& count) noexcept
    {
      OSPRIM_ASSERT(name != nullptr, "osprim::net_resolve: null name");
      OSPRIM_ASSERT(
          results != nullptr || capacity == 0,
          "osprim::net_resolve: null results with a capacity");
      const size_t size = ::strnlen(name, NET_NAME_MAX + 1);
      OSPRIM_ASSERT(
          size >= 1 && size <= NET_NAME_MAX,
          "osprim::net_resolve: the name must have 1 to NET_NAME_MAX bytes");
      count = 0;
      return detail::platform_net_resolve(name, size, results, capacity, count);
    }

    /*****************************/
    /* CERTIFICATES              */
    /*****************************/

    status<net_certificate_result> net_certificate_verify(
        const net_certificate_verify_desc& desc) noexcept
    {
      OSPRIM_ASSERT(
          desc.chain != nullptr && desc.count >= 1,
          "osprim::net_certificate_verify: no certificate");
      for (size_t i = 0; i < desc.count; ++i)
        OSPRIM_ASSERT(
            desc.chain[i].der != nullptr && desc.chain[i].size > 0,
            "osprim::net_certificate_verify: empty certificate");
      OSPRIM_ASSERT(
          desc.ocsp_response.der != nullptr || desc.ocsp_response.size == 0,
          "osprim::net_certificate_verify: null OCSP response with a size");
      OSPRIM_ASSERT(
          desc.server_name != nullptr, "osprim::net_certificate_verify: null name");
      size_t size = ::strnlen(desc.server_name, NET_NAME_MAX + 1);
      OSPRIM_ASSERT(
          size >= 1 && size <= NET_NAME_MAX,
          "osprim::net_certificate_verify: the name must have 1 to NET_NAME_MAX "
          "bytes");

      void* user                       = nullptr;
      const certificate_verify_fn hook = detail::certificate_verifier(&user);
      if (hook != nullptr)
        return hook(user, desc);
      // "example.com." names the same host; certificates never end in '.'
      if (size > 1 && desc.server_name[size - 1] == '.')
        --size;
      return detail::platform_net_certificate_verify(desc, size);
    }
  } // namespace v0_1
} // namespace osprim
