/*****************************************************************/ /**
 * @file   socket_ready_linux.cpp
 * @brief  Readiness queues on Linux and Android: epoll.
 *
 * - Sockets are added with EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, their
 *   `user` in the entry's 64-bit data. One epoll_ctl per socket (epoll has
 *   no batched form).
 * - Wakes: an eventfd in the same epoll, level-triggered, tagged with
 *   SOCKET_READY_USER_RESERVED (the one value a watch may not use). The
 *   owner empties it, then clears the pending flag, as async_io does.
 * - Deadlines: epoll_pwait2 (nanoseconds, Linux 5.11) when the probe at
 *   create finds it; otherwise epoll_wait with milliseconds rounded up.
 *   Android never calls epoll_pwait2: the app seccomp filter kills the
 *   process on system calls it does not allow. epoll waits on
 *   CLOCK_MONOTONIC, the awake clock; a return before the deadline with
 *   nothing ready is an early return (OK), never TIMED_OUT.
 *********************************************************************/
#include "internal.hpp"

#if !(OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID)
  #error "socket_ready_linux.cpp is for Linux and Android only"
#endif

#include <errno.h>
#include <limits.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>

#ifndef EPOLLRDHUP
  #define EPOLLRDHUP 0x2000
#endif
#if OSPRIM_OS_LINUX && !defined(SYS_epoll_pwait2)
  #define SYS_epoll_pwait2 441 // the same number on every architecture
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

      struct epoll_queue
      {
        int fd;
        int wake_fd;
        uint64_t id;
        /// @brief 1 while the eventfd holds an unconsumed wake
        std::atomic<uint32_t> wake_pending;
        /// @brief epoll_pwait2 is available (Linux only)
        bool pwait2;
      };

      epoll_queue* state(socket_ready_queue& q) noexcept
      {
        return detail::socket_ready_state<epoll_queue>(q);
      }

      constexpr uint64_t WAKE_TAG = SOCKET_READY_USER_RESERVED;

      /// @brief Native events read per wait (on the stack).
      constexpr size_t EVENTS_CHUNK = 128;

      socket_readiness readiness_of(uint32_t e) noexcept
      {
        socket_readiness r = socket_readiness::SOCKET_READINESS_NONE;
        if ((e & EPOLLIN) != 0)
          r |= socket_readiness::SOCKET_READINESS_READ;
        if ((e & EPOLLOUT) != 0)
          r |= socket_readiness::SOCKET_READINESS_WRITE;
        if ((e & (EPOLLHUP | EPOLLRDHUP)) != 0)
          r |= socket_readiness::SOCKET_READINESS_HANGUP;
        if ((e & EPOLLERR) != 0)
          r |= socket_readiness::SOCKET_READINESS_ERROR;
        return r;
      }

      status<socket_ready_queue_create_result> create_error(int e) noexcept
      {
        using R = socket_ready_queue_create_result;
        switch (e)
        {
        case EMFILE:
        case ENFILE:
          return fail(R::SOCKET_READY_QUEUE_CREATE_TOO_MANY_OPEN, e);
        case ENOMEM:
          return fail(R::SOCKET_READY_QUEUE_CREATE_NO_RESOURCES, e);
        default:
          return fail(R::SOCKET_READY_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
      }

      /// @brief Waits for up to `n` native events until `deadline`.
      /// @return The epoll result (-1 with errno on failure)
      int wait_native(
          epoll_queue* s, epoll_event* events, int n,
          awake_instant deadline) noexcept
      {
        if (deadline.is_forever())
          return ::epoll_wait(s->fd, events, n, -1);
        int64_t remaining = deadline.remaining(awake_now());
        if (remaining < 0)
          remaining = 0;
#if OSPRIM_OS_LINUX
        if (s->pwait2)
        {
          timespec ts{};
          ts.tv_sec  = static_cast<time_t>(remaining / 1000000000);
          ts.tv_nsec = static_cast<long>(remaining % 1000000000);
          return static_cast<int>(
              ::syscall(SYS_epoll_pwait2, s->fd, events, n, &ts, nullptr, 0));
        }
#endif
        // Rounded up: a timeout is never reported early
        const int64_t ms = remaining / 1000000 + (remaining % 1000000 != 0 ? 1 : 0);
        return ::epoll_wait(
            s->fd, events, n, ms > INT_MAX ? INT_MAX : static_cast<int>(ms));
      }
    } // namespace

    namespace detail
    {
      status<socket_ready_queue_create_result> platform_socket_ready_create(
          uint64_t id, socket_ready_queue& q) noexcept
      {
        const int fd = ::epoll_create1(EPOLL_CLOEXEC);
        if (fd < 0)
          return create_error(errno);
        const int wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (wake_fd < 0)
        {
          const int e = errno;
          ::close(fd);
          return create_error(e);
        }
        epoll_event ev{};
        ev.events   = EPOLLIN;
        ev.data.u64 = WAKE_TAG;
        if (::epoll_ctl(fd, EPOLL_CTL_ADD, wake_fd, &ev) != 0)
        {
          const int e = errno;
          ::close(wake_fd);
          ::close(fd);
          return create_error(e);
        }
        bool pwait2 = false;
#if OSPRIM_OS_LINUX
        // Nothing is ready yet: returns 0 at once where the call exists
        // (ENOSYS before 5.11, EPERM under some container filters)
        epoll_event probe{};
        timespec zero{};
        pwait2 = ::syscall(SYS_epoll_pwait2, fd, &probe, 1, &zero, nullptr, 0) >= 0;
#endif
        epoll_queue* s = new (q.native) epoll_queue{};
        s->fd          = fd;
        s->wake_fd     = wake_fd;
        s->id          = id;
        s->wake_pending.store(0, std::memory_order_relaxed);
        s->pwait2 = pwait2;
        return {};
      }

      void platform_socket_ready_destroy(socket_ready_queue& q) noexcept
      {
        epoll_queue* s = state(q);
        ::close(s->wake_fd);
        ::close(s->fd);
        s->~epoll_queue();
      }

      uint64_t platform_socket_ready_id(socket_ready_queue& q) noexcept
      {
        return state(q)->id;
      }

      status<socket_ready_watch_result> platform_socket_ready_watch(
          socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
          size_t* watched) noexcept
      {
        using R        = socket_ready_watch_result;
        epoll_queue* s = state(q);
        for (size_t i = 0; i < count; ++i)
        {
          epoll_event ev{};
          ev.events   = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
          ev.data.u64 = watches[i].user;
          if (::epoll_ctl(s->fd, EPOLL_CTL_ADD, watches[i].socket.native, &ev) == 0)
            continue;
          const int e = errno;
          *watched    = i;
          switch (e)
          {
          case EEXIST:
            return fail(R::SOCKET_READY_WATCH_ALREADY_WATCHED, e);
          case ENOMEM:
          case ENOSPC: // fs.epoll.max_user_watches
            return fail(R::SOCKET_READY_WATCH_NO_RESOURCES, e);
          default:
            return fail(R::SOCKET_READY_WATCH_SYSTEM_ERROR, e);
          }
        }
        *watched = count;
        return {};
      }

      status<socket_ready_unwatch_result> platform_socket_ready_unwatch(
          socket_ready_queue& q, const socket_handle* sockets, size_t count,
          size_t* unwatched) noexcept
      {
        using R        = socket_ready_unwatch_result;
        epoll_queue* s = state(q);
        for (size_t i = 0; i < count; ++i)
        {
          epoll_event unused{}; // kernels before 2.6.9 require one
          if (::epoll_ctl(s->fd, EPOLL_CTL_DEL, sockets[i].native, &unused) == 0)
            continue;
          const int e = errno;
          *unwatched  = i;
          if (e == ENOENT)
            return fail(R::SOCKET_READY_UNWATCH_NOT_WATCHED, e);
          return fail(R::SOCKET_READY_UNWATCH_SYSTEM_ERROR, e);
        }
        *unwatched = count;
        return {};
      }

      status<socket_ready_wait_result> platform_socket_ready_wait(
          socket_ready_queue& q, socket_ready_event* events, size_t capacity,
          awake_instant deadline, size_t* count) noexcept
      {
        using R        = socket_ready_wait_result;
        epoll_queue* s = state(q);
        epoll_event native[EVENTS_CHUNK];
        const int n =
            static_cast<int>(capacity < EVENTS_CHUNK ? capacity : EVENTS_CHUNK);
        const int r = wait_native(s, native, n, deadline);
        if (r < 0)
        {
          const int e = errno;
          if (e == EINTR)
            return {}; // an early return
          return fail(R::SOCKET_READY_WAIT_SYSTEM_ERROR, e);
        }
        size_t got = 0;
        for (int i = 0; i < r; ++i)
        {
          if (native[i].data.u64 == WAKE_TAG)
          {
            // Empty the eventfd, then clear the flag: a wake sent in
            // between finds it still set and is covered by this return
            uint64_t value = 0;
            (void)!::read(s->wake_fd, &value, sizeof(value));
            s->wake_pending.exchange(0, std::memory_order_acq_rel);
            continue;
          }
          events[got].user  = native[i].data.u64;
          events[got].ready = readiness_of(native[i].events);
          ++got;
        }
        *count = got;
        if (r == 0 && !deadline.is_forever() && awake_now() >= deadline)
          return {
              R::SOCKET_READY_WAIT_TIMED_OUT, native_error_kind::NATIVE_ERROR_NONE,
              0};
        return {};
      }

      void platform_socket_ready_wake(socket_ready_queue& q) noexcept
      {
        epoll_queue* s = state(q);
        if (s->wake_pending.exchange(1, std::memory_order_acq_rel) != 0)
          return; // a wake is already pending
        const uint64_t one = 1;
        ssize_t r          = 0;
        do
        {
          r = ::write(s->wake_fd, &one, sizeof(one));
        } while (r < 0 && errno == EINTR);
        if (r < 0)
          s->wake_pending.store(0, std::memory_order_release);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
