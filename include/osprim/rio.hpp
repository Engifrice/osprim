/*****************************************************************/ /**
 * @file   rio.hpp
 * @brief  Windows Registered I/O (RIO): UDP sends and receives through
 * queues in user memory, with batches posted in one system call and
 * completions read without any.
 *
 * Which function do I need?
 *
 * | Goal                                          | Use                                 |
 * |-----------------------------------------------|-------------------------------------|
 * | Know at compile time if the platform has it   | RIO_AVAILABLE                       |
 * | Lock memory for requests                      | rio_region_register()               |
 * | Create a queue of completions                 | rio_completion_queue_create()       |
 * | Give a socket its requests                    | rio_request_queue_create()          |
 * | Send datagrams                                | rio_request_queue_send()            |
 * | Receive datagrams                             | rio_request_queue_receive()         |
 * | Collect finished requests, without blocking   | rio_completion_queue_dequeue()      |
 * | Sleep until requests finish                   | rio_completion_queue_arm(), then    |
 * |                                               | async_io_queue_wait()               |
 * | Read a received datagram's sender and extras  | rio_datagram()                      |
 *
 * | Platform  | RIO_AVAILABLE | Can still fail at run time              |
 * |-----------|---------------|-----------------------------------------|
 * | Windows   | true          | the provider lacks RIO (UNSUPPORTED)    |
 * | others    | false         | -                                       |
 *
 * Where RIO_AVAILABLE is false, every function is still declared: the
 * create and register functions return UNSUPPORTED without a system call,
 * and no other function may be called, since nothing can exist.
 *
 * Rules:
 * - Sockets: DATAGRAM sockets opened with socket_desc::registered_io. Such
 *   a socket sends and receives through its request queue only (Windows
 *   refuses the try-now calls and the completion queue on it); options,
 *   binding, connecting and closing work as usual. One request queue per
 *   socket, living as long as the socket.
 * - Memory: requests name memory by region and offset. A region is caller
 *   memory locked by the OS until rio_region_deregister(). Each request
 *   names two buffers: `data`, the payload only, anywhere in a region, and
 *   `meta`, RIO_DATAGRAM_OVERHEAD bytes osprim and the OS use for the
 *   addresses, flags and control data, in the same region or another one.
 *   Both belong to the OS from posting until the completion is dequeued.
 * - Every posted request completes exactly once, through
 *   rio_completion_queue_dequeue(), with the `user` value it was posted
 *   with: success, failure and the aborts of socket_close() alike.
 * - Each completion queue and each request queue is used by one thread at
 *   a time (Windows does not lock them).
 * - Destroying: close the sockets first (their pending requests complete
 *   CANCELED), dequeue those completions, then destroy the completion
 *   queues, then deregister the regions.
 * - Records are only read during the call; `user` comes back with the
 *   completion.
 *********************************************************************/
#ifndef OSPRIM_RIO_HPP
#define OSPRIM_RIO_HPP

#include <osprim/async_io.hpp>
#include <osprim/base.hpp>
#include <osprim/platform.hpp>
#include <osprim/socket.hpp>

#include <stddef.h>
#include <stdint.h>

#include <source_location>

namespace osprim
{
  inline namespace v0_1
  {
    /// @brief True where Registered I/O exists (Windows 8 and later).
    inline constexpr bool RIO_AVAILABLE = OSPRIM_OS_WINDOWS != 0;

#if OSPRIM_OS_WINDOWS
    /// @brief Bytes of rio_region::native.
    inline constexpr size_t RIO_REGION_NATIVE_SIZE = 24;
    /// @brief Bytes of rio_completion_queue::native.
    inline constexpr size_t RIO_COMPLETION_QUEUE_NATIVE_SIZE = 64;
    /// @brief Bytes of rio_request_queue::native.
    inline constexpr size_t RIO_REQUEST_QUEUE_NATIVE_SIZE = 40;
#else
    // No RIO: placeholders, nothing is ever stored
    inline constexpr size_t RIO_REGION_NATIVE_SIZE           = 8;
    inline constexpr size_t RIO_COMPLETION_QUEUE_NATIVE_SIZE = 8;
    inline constexpr size_t RIO_REQUEST_QUEUE_NATIVE_SIZE    = 8;
#endif

    /// @brief Bytes of every request's `meta` buffer: the peer's address
    /// (32 bytes), the local address (32), the flags (8) and the control
    /// data (168). The same for sends and receives: a received payload can
    /// be sent back in place, with any meta buffer.
    inline constexpr uint32_t RIO_DATAGRAM_OVERHEAD = 240;

    /*****************************/
    /* REGIONS                   */
    /*****************************/

    /// @brief Registered memory, owned by the caller. Holds no valid value
    /// until a successful rio_region_register(). Must not be copied or
    /// moved until rio_region_deregister(): buffers point to it.
    struct rio_region
    {
      alignas(8) unsigned char native[RIO_REGION_NATIVE_SIZE];
    };

    /// @brief Result of rio_region_register().
    enum class rio_region_register_result : uint8_t
    {
      RIO_REGION_REGISTER_OK,
      RIO_REGION_REGISTER_UNSUPPORTED, ///< RIO_AVAILABLE is false (no system call made), or the provider lacks RIO
      RIO_REGION_REGISTER_OUT_OF_MEMORY, ///< The pages could not be locked (working set limits)
      RIO_REGION_REGISTER_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Locks `size` bytes at `memory` for requests. The memory stays
    /// the caller's, and is used by the OS only while requests naming it
    /// are in flight. The same memory may be registered more than once.
    /// @pre `memory` not null, `size` > 0
    OSPRIM_API status<rio_region_register_result> rio_region_register(
        void* memory, uint32_t size, rio_region& out,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Unlocks the region's memory.
    /// @pre Registered; no request naming it in flight (not checked: a
    /// completion does not name its buffer)
    OSPRIM_API void rio_region_deregister(
        rio_region& region,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Bytes inside a region. A payload (`data`): any offset, `size`
    /// at least 1, except a send's, where `size` 0 sends an empty datagram
    /// (`region` and `offset` then ignored). A meta buffer (`meta`): an 8-byte aligned offset (the
    /// control data needs it), `size` at least RIO_DATAGRAM_OVERHEAD (only
    /// the first RIO_DATAGRAM_OVERHEAD bytes are used). Both: `offset` +
    /// `size` within the region.
    struct rio_buffer
    {
      const rio_region* region;
      uint32_t offset;
      uint32_t size;
    };

    /*****************************/
    /* COMPLETION QUEUES         */
    /*****************************/

    /// @brief A RIO completion queue, owned by the caller. Holds no valid
    /// value until a successful rio_completion_queue_create(). Must not be
    /// copied or moved until rio_completion_queue_destroy(): request queues
    /// and the wake notification point to it.
    struct rio_completion_queue
    {
      alignas(8) unsigned char native[RIO_COMPLETION_QUEUE_NATIVE_SIZE];
    };

    /// @brief Most completions a queue holds (RIO_MAX_CQ_SIZE).
    inline constexpr uint32_t RIO_COMPLETION_QUEUE_CAPACITY_MAX = 0x8000000;

    /// @brief Parameters of rio_completion_queue_create().
    struct rio_completion_queue_desc
    {
      /// @brief Room for completions, 1 to
      /// RIO_COMPLETION_QUEUE_CAPACITY_MAX. The request queues using it
      /// reserve their maximum requests in it.
      uint32_t capacity = 0;
      /// @brief The completion queue whose async_io_queue_wait() an armed
      /// queue makes return early (see rio_completion_queue_arm()). Null:
      /// the queue is only polled.
      async_io_queue* wake = nullptr;
    };

    /// @brief Result of rio_completion_queue_create().
    enum class rio_completion_queue_create_result : uint8_t
    {
      RIO_COMPLETION_QUEUE_CREATE_OK,
      RIO_COMPLETION_QUEUE_CREATE_UNSUPPORTED, ///< RIO_AVAILABLE is false (no system call made), or the provider lacks RIO
      RIO_COMPLETION_QUEUE_CREATE_NO_RESOURCES, ///< The OS is out of memory
      RIO_COMPLETION_QUEUE_CREATE_SYSTEM_ERROR, ///< Any other refusal (see native_code)
    };

    /// @brief Creates a completion queue.
    /// @pre `desc` as documented; `desc.wake`, if set, created and outliving
    /// this queue (checked in tracked builds)
    OSPRIM_API status<rio_completion_queue_create_result> rio_completion_queue_create(
        const rio_completion_queue_desc& desc, rio_completion_queue& out,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Destroys the queue.
    /// @pre Created; the sockets of its request queues closed and every
    /// completion dequeued (both checked in tracked builds)
    OSPRIM_API void rio_completion_queue_destroy(
        rio_completion_queue& cq,
        std::source_location loc = std::source_location::current()) noexcept;

    /// @brief Result of rio_completion_queue_arm().
    enum class rio_arm_result : uint8_t
    {
      RIO_ARM_OK,
      RIO_ARM_SYSTEM_ERROR, ///< Any refusal (see native_code)
    };

    /// @brief Makes the next completion of `cq`, or one already there,
    /// return the wake queue's async_io_queue_wait() early (OK, as
    /// async_io_queue_wake() does), once: arm again after each early
    /// return. Arming a queue already armed is OK. Loop: dequeue until
    /// empty, arm, wait. Destroying `cq` while armed is allowed.
    /// @pre Created with `wake`
    OSPRIM_API status<rio_arm_result> rio_completion_queue_arm(
        rio_completion_queue& cq) noexcept;

    /// @brief One finished request.
    struct rio_completion
    {
      /// @brief The request's `user`.
      uint64_t user;
      /// @brief OK; a truncated receive is OK too (see rio_datagram()).
      /// CANCELED: the socket was closed. Sends: REFUSED (connected socket,
      /// the peer's port reported closed), UNREACHABLE, ACCESS_DENIED,
      /// DATAGRAM_TOO_LARGE, SEGMENTATION_UNAVAILABLE, NO_RESOURCES.
      /// Receives: REFUSED (connected socket). Any: SYSTEM_ERROR (see
      /// native_code; a segmented send the route or card cannot cut may
      /// come back as SYSTEM_ERROR with WSAEINVAL, which Windows also gives
      /// for malformed control data).
      status<async_io_result> result;
      /// @brief Payload bytes sent or received.
      uint32_t transferred;
    };

    /// @brief Moves up to `capacity` completions into `out`, without a
    /// system call and without blocking.
    /// @return The number moved, 0 if none (a corrupted queue is an
    /// assertion, then 0)
    /// @pre Created
    OSPRIM_API size_t rio_completion_queue_dequeue(
        rio_completion_queue& cq, rio_completion* out, size_t capacity) noexcept;

    /*****************************/
    /* REQUEST QUEUES            */
    /*****************************/

    /// @brief A socket's request queue, owned by the caller. Holds no valid
    /// value until a successful rio_request_queue_create(). Lives as long
    /// as its socket: socket_close() ends it.
    struct rio_request_queue
    {
      alignas(8) unsigned char native[RIO_REQUEST_QUEUE_NATIVE_SIZE];
    };

    /// @brief Parameters of rio_request_queue_create().
    struct rio_request_queue_desc
    {
      /// @brief A DATAGRAM socket opened with registered_io, with no
      /// request queue yet
      socket_handle socket{};
      /// @brief Most receives in flight at once
      uint32_t max_receives = 0;
      /// @brief Most sends in flight at once
      uint32_t max_sends = 0;
      /// @brief Where receives complete (may be `send_queue`)
      rio_completion_queue* receive_queue = nullptr;
      /// @brief Where sends complete
      rio_completion_queue* send_queue = nullptr;
    };

    /// @brief Result of rio_request_queue_create().
    enum class rio_request_queue_create_result : uint8_t
    {
      RIO_REQUEST_QUEUE_CREATE_OK,
      RIO_REQUEST_QUEUE_CREATE_UNSUPPORTED, ///< RIO_AVAILABLE is false (no system call made), or the provider lacks RIO
      RIO_REQUEST_QUEUE_CREATE_COMPLETION_QUEUE_FULL, ///< The completion queues lack room for `max_receives` and `max_sends` on top of their other request queues' (room comes back once a socket is closed and its aborted requests are dequeued, asynchronously: retry shortly after a close). Windows reports out of memory the same way
      RIO_REQUEST_QUEUE_CREATE_NO_RESOURCES,          ///< The OS is out of memory
      RIO_REQUEST_QUEUE_CREATE_SYSTEM_ERROR, ///< Any other refusal (see native_code; WSAEINVAL: not a registered_io socket)
    };

    /// @brief Creates the socket's request queue.
    /// @pre `desc` as documented (a second request queue on the socket is
    /// checked in tracked builds)
    OSPRIM_API status<rio_request_queue_create_result> rio_request_queue_create(
        const rio_request_queue_desc& desc, rio_request_queue& out) noexcept;

    /// @brief One datagram to send.
    struct rio_datagram_send
    {
      /// @brief The payload (not modified); `size` 0: an empty datagram
      rio_buffer data;
      /// @brief Written by osprim: the destination and control data
      rio_buffer meta;
      /// @brief As datagram_send::to (all zero: the connected peer)
      ip_endpoint to;
      /// @brief As datagram_send::local
      ip_endpoint local;
      /// @brief As datagram_send::ecn
      uint8_t ecn;
      /// @brief As datagram_send::segment_size
      uint16_t segment_size;
      /// @brief Returned in the completion
      uint64_t user;
    };

    /// @brief One datagram to receive.
    struct rio_datagram_receive
    {
      /// @brief Where the payload lands
      rio_buffer data;
      /// @brief Where the OS writes the sender, flags and control data, read
      /// back by rio_datagram()
      rio_buffer meta;
      /// @brief Returned in the completion
      uint64_t user;
    };

    /// @brief Result of rio_request_queue_send() and
    /// rio_request_queue_receive(), about the record that stopped the
    /// batch.
    enum class rio_post_result : uint8_t
    {
      RIO_POST_OK, ///< Every record posted, or the request queue filled up (`posted` < `count`: post the rest after completions)
      RIO_POST_WRONG_FAMILY, ///< Sends: the record's `to` or `local` does not suit the socket's family (no system call made for it)
      RIO_POST_SYSTEM_ERROR, ///< Any other refusal of the record (see native_code)
    };

    /// @brief Posts `count` sends in order, in one system call. `posted`
    /// receives the number posted: each completes once.
    /// @pre Called by one thread at a time per request queue; the socket
    /// open; buffers as documented
    OSPRIM_API status<rio_post_result> rio_request_queue_send(
        rio_request_queue& rq, const rio_datagram_send* records, size_t count,
        size_t& posted) noexcept;

    /// @brief Posts `count` receives in order, in one system call. `posted`
    /// receives the number posted: each completes once.
    /// @pre As rio_request_queue_send()
    OSPRIM_API status<rio_post_result> rio_request_queue_receive(
        rio_request_queue& rq, const rio_datagram_receive* records, size_t count,
        size_t& posted) noexcept;

    /// @brief Decodes a received datagram: fills `out` as
    /// socket_receive_datagrams() does (`buffer` and `capacity` are left
    /// alone; `size` is the stored payload, `truncated` tells that the
    /// datagram was larger). The payload is in the receive's `data` buffer.
    /// @param meta The meta buffer the receive was posted with
    /// @param c Its completion
    /// @pre `c` is the OK completion of a receive posted with `meta`
    OSPRIM_API void rio_datagram(
        const rio_buffer& meta, const rio_completion& c,
        datagram_receive& out) noexcept;
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_RIO_HPP
