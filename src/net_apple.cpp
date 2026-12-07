/*****************************************************************/ /**
 * @file   net_apple.cpp
 * @brief  Network change watches on Apple platforms (Network.framework).
 *
 * - watch: one nw_path_monitor per watch, on a serial dispatch queue of
 *   its own. The monitor reports the current path once started, then each
 *   change of path (interfaces, addresses, gateways, status). Cancelling
 *   is asynchronous: a handler can still run after
 *   net_interfaces_watch_end(), and finds its slot empty.
 * - The few functions used are declared here, with plain pointers for
 *   their objects (the C ABI of Network.framework's object types), so that
 *   no Objective-C header is compiled.
 * - Queries and name resolution are in net_posix.cpp.
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_APPLE
  #error "net_apple.cpp is for Apple platforms only"
#endif

#include <dispatch/dispatch.h>

extern "C"
{
  void* nw_path_monitor_create(void);
  void nw_path_monitor_set_queue(void* monitor, dispatch_queue_t queue);
  void nw_path_monitor_set_update_handler(
      void* monitor, void (^handler)(void* path));
  void nw_path_monitor_start(void* monitor);
  void nw_path_monitor_cancel(void* monitor);
  void nw_release(void* object);
}

namespace osprim
{
  inline namespace v0_1
  {
    namespace detail
    {
      status<net_watch_result> platform_net_watch_begin(
          net_interfaces_watch& w) noexcept
      {
        void* const monitor = ::nw_path_monitor_create();
        if (monitor == nullptr)
          return {
              net_watch_result::NET_WATCH_SYSTEM_ERROR,
              native_error_kind::NATIVE_ERROR_NONE, 0};
        const dispatch_queue_t queue = ::dispatch_queue_create(
            "osprim.net_interfaces_watch", DISPATCH_QUEUE_SERIAL);
        if (queue == nullptr)
        {
          ::nw_release(monitor);
          return {
              net_watch_result::NET_WATCH_SYSTEM_ERROR,
              native_error_kind::NATIVE_ERROR_NONE, 0};
        }

        const uint32_t slot       = w.slot;
        const uint32_t generation = w.generation;
        ::nw_path_monitor_set_queue(monitor, queue);
        // The monitor copies the block
        ::nw_path_monitor_set_update_handler(monitor, ^(void*) {
          net_watch_notify(slot, generation);
        });
        ::nw_path_monitor_start(monitor);

        w.native[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(monitor));
        w.native[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(queue));
        w.socket    = -1;
        return {};
      }

      void platform_net_watch_end(const net_interfaces_watch& w) noexcept
      {
        void* const monitor =
            reinterpret_cast<void*>(static_cast<uintptr_t>(w.native[0]));
        const auto queue =
            reinterpret_cast<dispatch_queue_t>(static_cast<uintptr_t>(w.native[1]));
        ::nw_path_monitor_cancel(monitor);
        // The monitor keeps what it still needs until its cancellation ends
        ::nw_release(monitor);
        ::dispatch_release(queue);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
