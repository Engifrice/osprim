/*****************************************************************/ /**
 * @file   socket_ready.cpp
 * @brief  Readiness queues: argument checks and tracking. The backends
 * live in socket_ready_linux.cpp (epoll, Linux and Android) and
 * socket_ready_apple.cpp (kqueue). Windows has none: creating a queue
 * returns UNSUPPORTED without a system call.
 *
 * A queue is tracked as SOCKET_READY_QUEUE_TRACK_TYPE under a
 * process-unique id (next_handle_id()), kept in the backend state: never
 * destroying a queue is a leak.
 *********************************************************************/
#include "internal.hpp"

namespace osprim
{
  inline namespace v0_1
  {
#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID || OSPRIM_OS_APPLE

    status<socket_ready_queue_create_result> socket_ready_queue_create(
        socket_ready_queue& out, std::source_location loc) noexcept
    {
      const uint64_t id = detail::next_handle_id();
      const status<socket_ready_queue_create_result> s =
          detail::platform_socket_ready_create(id, out);
      if (s.ok())
        detail::track_open(detail::SOCKET_READY_QUEUE_TRACK_TYPE, id, loc);
      return s;
    }

    void socket_ready_queue_destroy(
        socket_ready_queue& q, std::source_location loc) noexcept
    {
      detail::track_close(
          detail::SOCKET_READY_QUEUE_TRACK_TYPE, detail::platform_socket_ready_id(q),
          loc);
      detail::platform_socket_ready_destroy(q);
    }

    status<socket_ready_watch_result> socket_ready_queue_watch(
        socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
        size_t& watched) noexcept
    {
      OSPRIM_ASSERT(
          watches != nullptr || count == 0,
          "osprim::socket_ready_queue_watch: null watches");
      for (size_t i = 0; i < count; ++i)
        OSPRIM_ASSERT(
            watches[i].user != SOCKET_READY_USER_RESERVED,
            "osprim::socket_ready_queue_watch: user is SOCKET_READY_USER_RESERVED");
      watched = 0;
      if (count == 0)
        return {};
      return detail::platform_socket_ready_watch(q, watches, count, &watched);
    }

    status<socket_ready_unwatch_result> socket_ready_queue_unwatch(
        socket_ready_queue& q, const socket_handle* sockets, size_t count,
        size_t& unwatched) noexcept
    {
      OSPRIM_ASSERT(
          sockets != nullptr || count == 0,
          "osprim::socket_ready_queue_unwatch: null sockets");
      unwatched = 0;
      if (count == 0)
        return {};
      return detail::platform_socket_ready_unwatch(q, sockets, count, &unwatched);
    }

    status<socket_ready_wait_result> socket_ready_queue_wait(
        socket_ready_queue& q, socket_ready_event* events, size_t capacity,
        awake_instant deadline, size_t& count) noexcept
    {
      OSPRIM_ASSERT(
          events != nullptr && capacity >= 1,
          "osprim::socket_ready_queue_wait: no room for an event");
      count = 0;
      return detail::platform_socket_ready_wait(
          q, events, capacity, deadline, &count);
    }

    void socket_ready_queue_wake(socket_ready_queue& q) noexcept
    {
      detail::platform_socket_ready_wake(q);
    }

#else // No backend: no queue can exist

    status<socket_ready_queue_create_result> socket_ready_queue_create(
        socket_ready_queue& out, std::source_location loc) noexcept
    {
      (void)out;
      (void)loc;
      return {
          socket_ready_queue_create_result::SOCKET_READY_QUEUE_CREATE_UNSUPPORTED,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    void socket_ready_queue_destroy(
        socket_ready_queue& q, std::source_location loc) noexcept
    {
      (void)q;
      (void)loc;
      OSPRIM_ASSERT(false, "osprim::socket_ready_queue_destroy: no queue can exist");
    }

    status<socket_ready_watch_result> socket_ready_queue_watch(
        socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
        size_t& watched) noexcept
    {
      (void)q;
      (void)watches;
      (void)count;
      OSPRIM_ASSERT(false, "osprim::socket_ready_queue_watch: no queue can exist");
      watched = 0;
      return {
          socket_ready_watch_result::SOCKET_READY_WATCH_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    status<socket_ready_unwatch_result> socket_ready_queue_unwatch(
        socket_ready_queue& q, const socket_handle* sockets, size_t count,
        size_t& unwatched) noexcept
    {
      (void)q;
      (void)sockets;
      (void)count;
      OSPRIM_ASSERT(false, "osprim::socket_ready_queue_unwatch: no queue can exist");
      unwatched = 0;
      return {
          socket_ready_unwatch_result::SOCKET_READY_UNWATCH_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    status<socket_ready_wait_result> socket_ready_queue_wait(
        socket_ready_queue& q, socket_ready_event* events, size_t capacity,
        awake_instant deadline, size_t& count) noexcept
    {
      (void)q;
      (void)events;
      (void)capacity;
      (void)deadline;
      OSPRIM_ASSERT(false, "osprim::socket_ready_queue_wait: no queue can exist");
      count = 0;
      return {
          socket_ready_wait_result::SOCKET_READY_WAIT_SYSTEM_ERROR,
          native_error_kind::NATIVE_ERROR_NONE, 0};
    }

    void socket_ready_queue_wake(socket_ready_queue& q) noexcept
    {
      (void)q;
      OSPRIM_ASSERT(false, "osprim::socket_ready_queue_wake: no queue can exist");
    }

#endif
  } // namespace v0_1
} // namespace osprim
