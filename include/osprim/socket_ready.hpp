/*****************************************************************/ /**
 * @file   socket_ready.hpp
 * @brief  Readiness queues: one thread learns which of many sockets became
 * readable or writable (epoll on Linux and Android, kqueue on Apple), then
 * calls the try-now functions of socket.hpp on them.
 *
 * Which function do I need?
 *
 * | Goal                                          | Use                            |
 * |-----------------------------------------------|--------------------------------|
 * | Know at compile time if the platform has it   | SOCKET_READY_QUEUE_AVAILABLE   |
 * | Create a queue                                | socket_ready_queue_create()    |
 * | Watch sockets, or stop watching them          | socket_ready_queue_watch(),    |
 * |                                               | socket_ready_queue_unwatch()   |
 * | Learn which sockets are ready, with a deadline| socket_ready_queue_wait()      |
 * | Wake the queue's owner from another thread    | socket_ready_queue_wake()      |
 *
 * | Platform       | SOCKET_READY_QUEUE_AVAILABLE | Backend                     |
 * |----------------|------------------------------|-----------------------------|
 * | Linux, Android | true                         | epoll                       |
 * | Apple          | true                         | kqueue                      |
 * | Windows        | false                        | none: use the completion    |
 * |                |                              | queue (async_io.hpp)        |
 *
 * Where SOCKET_READY_QUEUE_AVAILABLE is false, every function is still
 * declared (so `if constexpr` works outside templates):
 * socket_ready_queue_create() returns UNSUPPORTED without making any system
 * call, and no other function may be called, since no queue can exist.
 *
 * Rules:
 * - Edge-triggered: a socket is reported when it becomes ready, not while
 *   it stays ready. After an event, call the try-now function (receive,
 *   send, accept) until it returns WOULD_BLOCK, or the next event may never
 *   come. Watching reports the current state once.
 * - Read and write are watched together, once, and never changed: there is
 *   no call to modify a watch. Ignore the direction you do not need.
 * - Apple may report read and write of one socket as two events in one
 *   wait; merging them is left to the caller.
 * - A queue has one owner thread, the only one that watches, unwatches and
 *   waits. socket_ready_queue_wake() is the one function any thread may
 *   call.
 * - Closing a socket removes it from the queue. Events already returned by
 *   a wait may still name a socket closed since: the caller's bookkeeping
 *   decides.
 * - What READ and WRITE mean: data or the end of the stream to receive, a
 *   connection to accept (listening socket); room to send, a TCP connect
 *   that ended (call socket_connect_check()).
 * - Deadlines are on the awake clock. A timeout is never reported before
 *   the deadline, but may be reported late (see wait.hpp).
 *********************************************************************/
#ifndef OSPRIM_SOCKET_READY_HPP
#define OSPRIM_SOCKET_READY_HPP

#include <osprim/base.hpp>
#include <osprim/clock.hpp>
#include <osprim/platform.hpp>
#include <osprim/socket.hpp>

#include <stddef.h>
#include <stdint.h>

#include <source_location>

namespace osprim
{
  inline namespace v0_1
  {
    /*****************************/
    /* AVAILABILITY              */
    /*****************************/

    /// @brief True where the OS has a readiness queue (Linux, Android,
    /// Apple). False on Windows: there, socket_ready_queue_create() returns
    /// UNSUPPORTED without a system call.
    inline constexpr bool SOCKET_READY_QUEUE_AVAILABLE =
        OSPRIM_OS_LINUX != 0 || OSPRIM_OS_ANDROID != 0 || OSPRIM_OS_APPLE != 0;

    /*****************************/
    /* QUEUES                    */
    /*****************************/

    /// @brief Bytes of backend storage in a socket_ready_queue: the queue
    /// descriptor, the wake descriptor, the wake flag and the tracking id.
    inline constexpr size_t SOCKET_READY_QUEUE_NATIVE_SIZE = 32;

    /// @brief A queue, owned by the caller. Holds no valid value until a
    /// successful socket_ready_queue_create(). Must not be copied or moved
    /// until socket_ready_queue_destroy(): socket_ready_queue_wake() from
    /// other threads uses it in place.
    struct socket_ready_queue
    {
      alignas(8) unsigned char native[SOCKET_READY_QUEUE_NATIVE_SIZE];
    };

    /// @brief Result of socket_ready_queue_create().
    enum class socket_ready_queue_create_result : uint8_t
    {
      SOCKET_READY_QUEUE_CREATE_OK,
      SOCKET_READY_QUEUE_CREATE_UNSUPPORTED,  ///< SOCKET_READY_QUEUE_AVAILABLE is false (no system call made)
      SOCKET_READY_QUEUE_CREATE_TOO_MANY_OPEN, ///< The process or system limit on open descriptors
      SOCKET_READY_QUEUE_CREATE_NO_RESOURCES,  ///< The OS ran out of memory
      SOCKET_READY_QUEUE_CREATE_SYSTEM_ERROR,  ///< Any other refusal (see native_code)
    };

    /// @brief Creates a queue. The calling thread becomes its owner.
    OSPRIM_API status<socket_ready_queue_create_result> socket_ready_queue_create(
        socket_ready_queue& out,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Destroys the queue. Sockets still watched stay open and are
    /// simply no longer watched.
    /// @pre Created; called by the owner, with no socket_ready_queue_wake()
    /// in progress
    OSPRIM_API void socket_ready_queue_destroy(
        socket_ready_queue& q,
        std::source_location loc = std::source_location::current()) noexcept;

    /*****************************/
    /* WATCHING                  */
    /*****************************/

    /// @brief The one `user` value a watch may not carry: Linux tags the
    /// queue's own wake with it. Refused on every platform, so code stays
    /// portable.
    inline constexpr uint64_t SOCKET_READY_USER_RESERVED = UINT64_MAX;

    /// @brief One socket to watch, and the value its events carry back.
    struct socket_ready_watch
    {
      socket_handle socket;
      /// @brief Any value except SOCKET_READY_USER_RESERVED (an index, a
      /// pointer): returned unchanged in every event of this socket
      uint64_t user;
    };

    /// @brief Result of socket_ready_queue_watch().
    enum class socket_ready_watch_result : uint8_t
    {
      SOCKET_READY_WATCH_OK,
      SOCKET_READY_WATCH_ALREADY_WATCHED, ///< Linux: the socket is already in this queue (Apple replaces its `user` instead)
      SOCKET_READY_WATCH_NO_RESOURCES,    ///< The OS ran out of memory, or its limit on watches (Linux: fs.epoll.max_user_watches)
      SOCKET_READY_WATCH_SYSTEM_ERROR,    ///< Any other refusal (see native_code)
    };

    /// @brief Starts watching `count` sockets, in order, stopping at the
    /// first one refused. `watched` receives how many are watched; on
    /// failure the status describes socket `watched`, and the ones after it
    /// were not watched. A socket is watched for both directions or not at
    /// all. Linux: one system call per socket; Apple: one per batch.
    /// @pre Called by the owner; each socket open and not watched by this
    /// queue; no `user` is SOCKET_READY_USER_RESERVED
    OSPRIM_API status<socket_ready_watch_result> socket_ready_queue_watch(
        socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
        size_t& watched) noexcept;

    /// @brief Result of socket_ready_queue_unwatch().
    enum class socket_ready_unwatch_result : uint8_t
    {
      SOCKET_READY_UNWATCH_OK,
      SOCKET_READY_UNWATCH_NOT_WATCHED,  ///< The socket is not in this queue
      SOCKET_READY_UNWATCH_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Stops watching `count` sockets, in order, stopping at the
    /// first one refused. `unwatched` receives how many were removed; on
    /// failure the status describes socket `unwatched`. Not needed before
    /// closing a socket. One system call per socket.
    /// @pre Called by the owner; each socket open
    OSPRIM_API status<socket_ready_unwatch_result> socket_ready_queue_unwatch(
        socket_ready_queue& q, const socket_handle* sockets, size_t count,
        size_t& unwatched) noexcept;

    /*****************************/
    /* WAITING                   */
    /*****************************/

    /// @brief What became possible on a socket (a set of bits).
    enum class socket_readiness : uint8_t
    {
      SOCKET_READINESS_NONE = 0,
      /// @brief Something to receive or accept, or the end of the stream
      SOCKET_READINESS_READ = 1u << 0,
      /// @brief Room to send, or a TCP connect ended
      SOCKET_READINESS_WRITE = 1u << 1,
      /// @brief The peer closed its side, or the connection is gone (a
      /// receive reports how)
      SOCKET_READINESS_HANGUP = 1u << 2,
      /// @brief An error is pending (the next call on the socket reports it)
      SOCKET_READINESS_ERROR = 1u << 3,
    };

    constexpr socket_readiness operator|(socket_readiness a, socket_readiness b) noexcept
    {
      return static_cast<socket_readiness>(
          static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
    }

    constexpr socket_readiness operator&(socket_readiness a, socket_readiness b) noexcept
    {
      return static_cast<socket_readiness>(
          static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
    }

    constexpr socket_readiness& operator|=(socket_readiness& a, socket_readiness b) noexcept
    {
      return a = a | b;
    }

    /// @brief True if `set` holds every bit of `bits`.
    constexpr bool socket_readiness_has(
        socket_readiness set, socket_readiness bits) noexcept
    {
      return (set & bits) == bits;
    }

    /// @brief One ready socket.
    struct socket_ready_event
    {
      /// @brief The value given to socket_ready_queue_watch()
      uint64_t user;
      socket_readiness ready;
    };

    /// @brief Result of socket_ready_queue_wait().
    enum class socket_ready_wait_result : uint8_t
    {
      /// @brief Events collected, or an early return: a wake, an
      /// interruption, or the OS returning before the deadline. `count` may
      /// be 0: the caller re-checks its own state, as with wait().
      SOCKET_READY_WAIT_OK,
      /// @brief The awake deadline has passed with no event.
      SOCKET_READY_WAIT_TIMED_OUT,
      /// @brief The queue failed (see native_code).
      SOCKET_READY_WAIT_SYSTEM_ERROR,
    };

    /// @brief Collects up to `capacity` events into `events`, waiting until
    /// at least one, a wake, or `deadline`. A deadline already past
    /// collects what is ready without blocking. Does not loop: returns
    /// early on a wake or an interruption.
    /// @param deadline awake_instant::forever() to wait without deadline
    /// @pre Called by the owner; `capacity` >= 1
    OSPRIM_API status<socket_ready_wait_result> socket_ready_queue_wait(
        socket_ready_queue& q, socket_ready_event* events, size_t capacity,
        awake_instant deadline, size_t& count) noexcept;

    /// @brief Makes the owner's current or next socket_ready_queue_wait()
    /// return early (OK). Wakes coalesce: several before a wait make one
    /// early return. Never lost: a wake sent while the owner is not waiting
    /// makes its next wait return at once. Callable from any thread; a
    /// system call unless a wake is already pending.
    /// @pre Created, and not being destroyed
    OSPRIM_API void socket_ready_queue_wake(socket_ready_queue& q) noexcept;
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_SOCKET_READY_HPP
