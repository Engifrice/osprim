/*****************************************************************/ /**
 * @file   socket_ready_apple.cpp
 * @brief  Readiness queues on Apple: kqueue.
 *
 * - A socket is two kevent filters, EVFILT_READ and EVFILT_WRITE, both
 *   EV_CLEAR (edge-triggered), its `user` in udata. Watch sends a batch of
 *   changes in one kevent call with EV_RECEIPT, which reports each change's
 *   own result. On the first socket refused, the filters added for it and
 *   for every later socket of the batch are deleted again, so a socket is
 *   watched for both directions or not at all, and the ones after a
 *   refused socket are not watched.
 * - Unwatch deletes the two filters with one kevent call per socket, so a
 *   refusal leaves the later sockets untouched.
 * - Re-adding a filter replaces it: a socket watched twice keeps the
 *   second `user` (no ALREADY_WATCHED on Apple).
 * - Wakes: an EVFILT_USER event (its own filter, so no `user` value is
 *   needed for it), EV_CLEAR, triggered with NOTE_TRIGGER. Retrieving it
 *   resets it; the owner then clears the pending flag.
 * - Deadlines: kevent takes a relative timespec. A return before the awake
 *   deadline with nothing ready is an early return (OK), never TIMED_OUT.
 * - kqueue() has no close-on-exec flag: FD_CLOEXEC is set right after (a
 *   kqueue is never inherited by fork() anyway).
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_APPLE
  #error "socket_ready_apple.cpp is for Apple only"
#endif

#include <errno.h>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>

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

      struct kqueue_state
      {
        int fd;
        uint64_t id;
        /// @brief 1 while a triggered wake is not retrieved yet
        std::atomic<uint32_t> wake_pending;
      };

      kqueue_state* state(socket_ready_queue& q) noexcept
      {
        return detail::socket_ready_state<kqueue_state>(q);
      }

      /// @brief The EVFILT_USER identifier of the wake (EVFILT_USER
      /// identifiers are their own namespace, apart from descriptors).
      constexpr uintptr_t WAKE_IDENT = 0;

      /// @brief Sockets per watch batch: two changes each, on the stack.
      constexpr size_t WATCH_CHUNK = 32;

      /// @brief Native events read per wait (on the stack).
      constexpr size_t EVENTS_CHUNK = 128;

      static_assert(
          sizeof(void*) == sizeof(uint64_t), "udata carries a 64-bit user");

      void* udata_of(uint64_t user) noexcept
      {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(user));
      }

      uint64_t user_of(void* udata) noexcept
      {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(udata));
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

      /// @brief Applies `n` changes with EV_RECEIPT set, without waiting.
      /// `errors[i]` receives the errno of change i (0: applied).
      /// @return 0, or the errno of the call itself
      int apply_changes(int kq, struct kevent* changes, int n, int* errors) noexcept
      {
        struct kevent receipts[2 * WATCH_CHUNK];
        const timespec zero{};
        for (int i = 0; i < n; ++i)
          errors[i] = 0;
        const int r = ::kevent(kq, changes, n, receipts, n, &zero);
        if (r < 0)
          return errno;
        // Receipts carry the change's identifier and filter: match them
        for (int j = 0; j < r; ++j)
        {
          if ((receipts[j].flags & EV_ERROR) == 0 || receipts[j].data == 0)
            continue;
          for (int i = 0; i < n; ++i)
            if (changes[i].ident == receipts[j].ident
                && changes[i].filter == receipts[j].filter)
            {
              errors[i] = static_cast<int>(receipts[j].data);
              break;
            }
        }
        return 0;
      }
    } // namespace

    namespace detail
    {
      status<socket_ready_queue_create_result> platform_socket_ready_create(
          uint64_t id, socket_ready_queue& q) noexcept
      {
        const int fd = ::kqueue();
        if (fd < 0)
          return create_error(errno);
        struct kevent wake;
        EV_SET(&wake, WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0
            || ::kevent(fd, &wake, 1, nullptr, 0, nullptr) != 0)
        {
          const int e = errno;
          ::close(fd);
          return create_error(e);
        }
        kqueue_state* s = new (q.native) kqueue_state{};
        s->fd           = fd;
        s->id           = id;
        s->wake_pending.store(0, std::memory_order_relaxed);
        return {};
      }

      void platform_socket_ready_destroy(socket_ready_queue& q) noexcept
      {
        kqueue_state* s = state(q);
        ::close(s->fd);
        s->~kqueue_state();
      }

      uint64_t platform_socket_ready_id(socket_ready_queue& q) noexcept
      {
        return state(q)->id;
      }

      status<socket_ready_watch_result> platform_socket_ready_watch(
          socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
          size_t* watched) noexcept
      {
        using R         = socket_ready_watch_result;
        kqueue_state* s = state(q);
        struct kevent changes[2 * WATCH_CHUNK];
        int errors[2 * WATCH_CHUNK];
        size_t done = 0;
        while (done < count)
        {
          const size_t n = count - done < WATCH_CHUNK ? count - done : WATCH_CHUNK;
          for (size_t i = 0; i < n; ++i)
          {
            const socket_ready_watch& w = watches[done + i];
            const auto ident            = static_cast<uintptr_t>(w.socket.native);
            constexpr uint16_t flags    = EV_ADD | EV_CLEAR | EV_RECEIPT;
            EV_SET(
                &changes[2 * i], ident, EVFILT_READ, flags, 0, 0, udata_of(w.user));
            EV_SET(
                &changes[2 * i + 1], ident, EVFILT_WRITE, flags, 0, 0,
                udata_of(w.user));
          }
          const int e =
              apply_changes(s->fd, changes, static_cast<int>(2 * n), errors);
          if (e != 0)
          {
            *watched = done;
            return fail(R::SOCKET_READY_WATCH_SYSTEM_ERROR, e);
          }
          size_t refused = n;
          for (size_t i = 0; i < n && refused == n; ++i)
            if (errors[2 * i] != 0 || errors[2 * i + 1] != 0)
              refused = i;
          if (refused == n)
          {
            done += n;
            continue;
          }

          // Undo what was added for the refused socket and the ones after it
          int undo = 0;
          for (size_t c = 2 * refused; c < 2 * n; ++c)
            if (errors[c] == 0)
            {
              changes[undo]       = changes[c];
              changes[undo].flags = EV_DELETE;
              ++undo;
            }
          if (undo != 0)
          {
            const timespec zero{};
            (void)::kevent(s->fd, changes, undo, nullptr, 0, &zero);
          }
          const int why = errors[2 * refused] != 0 ? errors[2 * refused]
                                                   : errors[2 * refused + 1];
          *watched      = done + refused;
          if (why == ENOMEM)
            return fail(R::SOCKET_READY_WATCH_NO_RESOURCES, why);
          return fail(R::SOCKET_READY_WATCH_SYSTEM_ERROR, why);
        }
        *watched = count;
        return {};
      }

      status<socket_ready_unwatch_result> platform_socket_ready_unwatch(
          socket_ready_queue& q, const socket_handle* sockets, size_t count,
          size_t* unwatched) noexcept
      {
        using R         = socket_ready_unwatch_result;
        kqueue_state* s = state(q);
        for (size_t i = 0; i < count; ++i)
        {
          const auto ident = static_cast<uintptr_t>(sockets[i].native);
          struct kevent changes[2];
          EV_SET(
              &changes[0], ident, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0,
              nullptr);
          EV_SET(
              &changes[1], ident, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0,
              nullptr);
          int errors[2];
          const int e = apply_changes(s->fd, changes, 2, errors);
          if (e == 0 && errors[0] == 0 && errors[1] == 0)
            continue;
          *unwatched = i;
          if (e != 0)
            return fail(R::SOCKET_READY_UNWATCH_SYSTEM_ERROR, e);
          if (errors[0] == ENOENT && errors[1] == ENOENT)
            return fail(R::SOCKET_READY_UNWATCH_NOT_WATCHED, ENOENT);
          if ((errors[0] == 0 || errors[0] == ENOENT)
              && (errors[1] == 0 || errors[1] == ENOENT))
            continue; // one direction was gone already: the socket is unwatched now
          return fail(
              R::SOCKET_READY_UNWATCH_SYSTEM_ERROR,
              errors[0] != 0 && errors[0] != ENOENT ? errors[0] : errors[1]);
        }
        *unwatched = count;
        return {};
      }

      status<socket_ready_wait_result> platform_socket_ready_wait(
          socket_ready_queue& q, socket_ready_event* events, size_t capacity,
          awake_instant deadline, size_t* count) noexcept
      {
        using R         = socket_ready_wait_result;
        kqueue_state* s = state(q);
        struct kevent native[EVENTS_CHUNK];
        const int n =
            static_cast<int>(capacity < EVENTS_CHUNK ? capacity : EVENTS_CHUNK);
        timespec ts{};
        const timespec* tsp = nullptr;
        if (!deadline.is_forever())
        {
          int64_t remaining = deadline.remaining(awake_now());
          if (remaining < 0)
            remaining = 0;
          ts.tv_sec  = static_cast<time_t>(remaining / 1000000000);
          ts.tv_nsec = static_cast<long>(remaining % 1000000000);
          tsp        = &ts;
        }
        const int r = ::kevent(s->fd, nullptr, 0, native, n, tsp);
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
          const struct kevent& k = native[i];
          if (k.filter == EVFILT_USER)
          {
            // Retrieving it reset it (EV_CLEAR); a wake sent before the
            // flag is cleared finds it set and is covered by this return
            s->wake_pending.exchange(0, std::memory_order_acq_rel);
            continue;
          }
          socket_readiness ready = k.filter == EVFILT_READ
                                       ? socket_readiness::SOCKET_READINESS_READ
                                       : socket_readiness::SOCKET_READINESS_WRITE;
          if ((k.flags & EV_EOF) != 0)
          {
            ready |= socket_readiness::SOCKET_READINESS_HANGUP;
            if (k.fflags != 0) // the socket's pending error
              ready |= socket_readiness::SOCKET_READINESS_ERROR;
          }
          if ((k.flags & EV_ERROR) != 0)
            ready |= socket_readiness::SOCKET_READINESS_ERROR;
          events[got].user  = user_of(k.udata);
          events[got].ready = ready;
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
        kqueue_state* s = state(q);
        if (s->wake_pending.exchange(1, std::memory_order_acq_rel) != 0)
          return; // a wake is already pending
        struct kevent trigger;
        EV_SET(&trigger, WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        int r = 0;
        do
        {
          r = ::kevent(s->fd, &trigger, 1, nullptr, 0, nullptr);
        } while (r < 0 && errno == EINTR);
        if (r < 0)
          s->wake_pending.store(0, std::memory_order_release);
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
