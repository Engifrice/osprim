/*****************************************************************/ /**
 * @file   async_io_linux.cpp
 * @brief  Async I/O on Linux: an io_uring per queue, through the raw
 * system calls (no liburing). Android has no backend: its app seccomp
 * filter forbids io_uring, so this file is not built there.
 *
 * Creation never crashes on refusal: io_uring_setup fails cleanly when the
 * kernel lacks io_uring (ENOSYS), when policy forbids it (EPERM: the
 * io_uring_disabled sysctl, container seccomp profiles; EACCES: LSMs), or
 * when the rings exceed RLIMIT_MEMLOCK (ENOMEM, kernels before 5.12).
 * "Too old" comes from feature bits and the opcode probe, never from the
 * version string: SINGLE_MMAP, NODROP, SUBMIT_STABLE and EXT_ARG (5.11, for
 * waits with a timeout), then READ, WRITE and ASYNC_CANCEL.
 *
 * - Sizes: the submission queue holds `capacity` + 1 entries (the wake
 *   poll); the completion queue 2 * `capacity` + 2 (each operation, at most
 *   one cancellation each, the wake poll). The kernel rounds both up to
 *   powers of two. NODROP keeps any overflow in the kernel anyway.
 * - Optional setup flags, dropped one level at a time when the kernel
 *   refuses them (EINVAL): SINGLE_ISSUER and DEFER_TASKRUN (6.0, 6.1: the
 *   queue has one owner thread by contract), SUBMIT_ALL (5.18).
 * - Submission hands every entry it wrote to the kernel before it
 *   returns, so what the kernel reads while taking an entry (gather
 *   arrays, stream send headers, connect addresses) lives on submit's
 *   stack. The kernel copies it then (SUBMIT_STABLE). It calls
 *   io_uring_enter again when a kernel without SUBMIT_ALL stopped after a
 *   failing entry (that entry still completes); when the kernel refuses
 *   work (EAGAIN, EBUSY), it moves the tail back over its entries not
 *   taken and reports them not submitted. Moving the tail back is safe:
 *   without SQPOLL, the kernel reads the ring only inside io_uring_enter.
 *   Internal entries (the wake poll, cancellations) may wait in the ring
 *   for the next call.
 * - What the kernel reads or writes after taking an entry lives in the
 *   operation's native area: a stream receive's msghdr (written back when
 *   data arrives), a datagram's msghdr, address and control data (a send
 *   that would block is retried and reads its control data again), an
 *   accept's address.
 * - Sockets are non-blocking: receives use RECVMSG, never READV (a read
 *   of an O_NONBLOCK descriptor completes with EAGAIN instead of waiting;
 *   the socket opcodes wait and retry unless the entry asks MSG_DONTWAIT).
 *   Sends pass MSG_NOSIGNAL; accepts SOCK_NONBLOCK | SOCK_CLOEXEC. Every
 *   socket opcode predates 5.11, which creation already requires.
 * - user_data is the operation header's address; internal entries use
 *   small odd values no header can have (UD_WAKE, UD_CANCEL). An operation
 *   osprim refuses before the kernel (WRONG_FAMILY) goes as a NOP whose
 *   user_data is its header's address with REJECTED_TAG set (headers are
 *   8-aligned); its result waits in the header's native byte.
 * - Wakes: async_io_queue_wake() writes an eventfd that a one-shot poll in
 *   the ring watches (a poll rather than a read: eventfd reads only became
 *   non-blocking for io_uring in 5.12). The owner empties the eventfd,
 *   then clears the pending flag, then arms the poll again.
 * - Buffer pools are provided buffer rings (REGISTER_PBUF_RING, 5.19) in
 *   the caller's memory, one kernel group id per pool, chosen per queue
 *   (EEXIST skips an id in use). They exist only from 6.0, the kernel of
 *   multishot receives, which have no feature bit or opcode of their own:
 *   the opcode probe checks SEND_ZC, added by the same 6.0 networking
 *   work. Giving buffers back writes ring entries, then publishes the tail
 *   (a 16-bit field inside entry 0, which the entries never overwrite).
 *   Pooled stream receives use RECV, pooled datagram receives multishot
 *   RECVMSG, whose msghdr (in the native area) sets the sizes of the
 *   address and control areas the kernel writes into each buffer. A
 *   multishot operation stays in flight until a completion without MORE.
 * - Waits pass the remaining time as a relative timeout (EXT_ARG, on
 *   CLOCK_MONOTONIC, the awake clock); a timeout is reported only once the
 *   awake clock has reached the deadline, and an early one waits again.
 *********************************************************************/
#include "internal.hpp"
#include "socket_native.hpp"

#if !OSPRIM_OS_LINUX
  #error "async_io_linux.cpp is for Linux only"
#endif

#include <errno.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>

// System call numbers: the same on every architecture (added after the
// unification of syscall tables), for C libraries whose headers predate them
#ifndef __NR_io_uring_setup
  #define __NR_io_uring_setup 425
#endif
#ifndef __NR_io_uring_enter
  #define __NR_io_uring_enter 426
#endif
#ifndef __NR_io_uring_register
  #define __NR_io_uring_register 427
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

      template<class R>
      status<R> fail(R r) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_NONE, 0};
      }

      // Values from the kernel ABI, defined here so that older kernel
      // headers still build (the kernel decides at run time)

      constexpr uint32_t SETUP_CQSIZE         = 1U << 3;  // 5.5
      constexpr uint32_t SETUP_SUBMIT_ALL     = 1U << 7;  // 5.18
      constexpr uint32_t SETUP_SINGLE_ISSUER  = 1U << 12; // 6.0
      constexpr uint32_t SETUP_DEFER_TASKRUN  = 1U << 13; // 6.1
      constexpr uint32_t FEAT_SINGLE_MMAP     = 1U << 0;  // 5.4
      constexpr uint32_t FEAT_NODROP          = 1U << 1;  // 5.5
      constexpr uint32_t FEAT_SUBMIT_STABLE   = 1U << 2;  // 5.5
      constexpr uint32_t FEAT_EXT_ARG         = 1U << 8;  // 5.11
      constexpr uint32_t ENTER_GETEVENTS      = 1U << 0;
      constexpr uint32_t ENTER_EXT_ARG        = 1U << 3; // 5.11
      constexpr unsigned REGISTER_PROBE       = 8;       // 5.6
      constexpr uint16_t PROBE_OP_SUPPORTED   = 1U << 0;
      constexpr uint8_t OP_NOP                = 0;
      constexpr uint8_t OP_POLL_ADD           = 6;
      constexpr uint8_t OP_SENDMSG            = 9;  // 5.3
      constexpr uint8_t OP_RECVMSG            = 10; // 5.3
      constexpr uint8_t OP_ACCEPT             = 13; // 5.5
      constexpr uint8_t OP_ASYNC_CANCEL       = 14;
      constexpr uint8_t OP_CONNECT            = 16; // 5.5
      constexpr uint8_t OP_READ               = 22;
      constexpr uint8_t OP_WRITE              = 23;
      constexpr uint8_t OP_RECV               = 27; // 5.6
      constexpr uint8_t OP_SEND_ZC            = 47; // 6.0: stands for 6.0
      constexpr unsigned REGISTER_PBUF_RING   = 22; // 5.19
      constexpr unsigned UNREGISTER_PBUF_RING = 23; // 5.19
      constexpr uint8_t SQE_BUFFER_SELECT     = 1U << 5;
      constexpr uint16_t RECV_MULTISHOT       = 1U << 1; // 6.0, in ioprio
      constexpr uint32_t CQE_F_BUFFER         = 1U << 0;
      constexpr uint32_t CQE_F_MORE           = 1U << 1;
      constexpr uint32_t CQE_BUFFER_SHIFT     = 16;
      constexpr uint64_t OFF_SQ_RING          = 0;
      constexpr uint64_t OFF_SQES             = 0x10000000ULL;

      constexpr uint32_t REQUIRED_FEATURES =
          FEAT_SINGLE_MMAP | FEAT_NODROP | FEAT_SUBMIT_STABLE | FEAT_EXT_ARG;

      /// @brief struct __kernel_timespec
      struct kernel_timespec
      {
        int64_t tv_sec;
        long long tv_nsec;
      };

      /// @brief struct io_uring_getevents_arg (5.11)
      struct getevents_arg
      {
        uint64_t sigmask;
        uint32_t sigmask_sz;
        uint32_t pad;
        uint64_t ts;
      };

      /// @brief struct io_uring_probe with room for every opcode
      constexpr size_t PROBE_OPS = 256;
      struct probe_buffer
      {
        uint8_t last_op;
        uint8_t ops_len;
        uint16_t resv;
        uint32_t resv2[3];
        struct
        {
          uint8_t op;
          uint8_t resv;
          uint16_t flags;
          uint32_t resv2;
        } ops[PROBE_OPS];
      };

      /// @brief user_data of the wake poll and of cancellations: odd, so
      /// never the address of an operation header (8-aligned).
      constexpr uint64_t UD_WAKE   = 1;
      constexpr uint64_t UD_CANCEL = 3;
      /// @brief Set in the user_data of the NOP standing for a refused
      /// operation (header addresses are 8-aligned: the low bits are free).
      constexpr uint64_t REJECTED_TAG  = 4;
      constexpr uint64_t USER_TAG_MASK = 7;

      /// @brief A stream receive's native area.
      struct stream_receive_native
      {
        msghdr m;
      };
      /// @brief A datagram send's native area (the pieces are on submit's
      /// stack: the kernel copies them when it takes the entry).
      struct datagram_send_native
      {
        msghdr m;
        detail::native_address address;
        detail::socket_send_control control;
      };
      /// @brief A datagram receive's native area.
      struct datagram_receive_native
      {
        msghdr m;
        iovec piece;
        detail::native_address address;
        detail::socket_receive_control control;
      };
      /// @brief An accept's native area, after the submission location.
      struct accept_native
      {
        detail::native_address address;
        socklen_t size;
      };

      static_assert(
          sizeof(stream_receive_native) <= ASYNC_IO_STREAM_RECEIVE_NATIVE_SIZE);
      static_assert(
          sizeof(datagram_send_native) <= ASYNC_IO_DATAGRAM_SEND_NATIVE_SIZE);
      static_assert(
          sizeof(datagram_receive_native) <= ASYNC_IO_DATAGRAM_RECEIVE_NATIVE_SIZE);
      static_assert(
          detail::ASYNC_IO_ACCEPT_LOC_SIZE + sizeof(accept_native)
          <= ASYNC_IO_ACCEPT_NATIVE_SIZE);
      /// @brief A pooled datagram receive's native area: the msghdr and the
      /// room it names. The kernel only reads the sizes (it writes the
      /// address and control data into each buffer), but the pointers stay
      /// valid.
      struct pool_datagram_native
      {
        msghdr m;
        /// @brief IPv6 needs 28 bytes; 32 puts the control data of each
        /// buffer on an 8-byte boundary.
        alignas(8) unsigned char name[32];
        detail::socket_receive_control control;
      };
      /// @brief struct io_uring_recvmsg_out, at the start of each buffer.
      struct recvmsg_out
      {
        uint32_t namelen;
        uint32_t controllen;
        uint32_t payloadlen;
        uint32_t flags;
      };

      static_assert(alignof(datagram_receive_native) <= 8);
      static_assert(alignof(datagram_send_native) <= 8);
      static_assert(alignof(pool_datagram_native) <= 8);
      static_assert(
          sizeof(pool_datagram_native)
          <= ASYNC_IO_POOL_DATAGRAM_RECEIVE_NATIVE_SIZE);
      static_assert(
          sizeof(recvmsg_out) + sizeof(pool_datagram_native::name)
              + sizeof(detail::socket_receive_control::bytes)
          == ASYNC_IO_POOL_DATAGRAM_OVERHEAD);
      static_assert(
          sizeof(detail::native_address) <= sizeof(pool_datagram_native::name));

      /// @brief struct io_uring_buf: one ring entry. In entry 0, `resv` is
      /// the ring's tail (struct io_uring_buf_ring).
      struct buf_entry
      {
        uint64_t addr;
        uint32_t len;
        uint16_t bid;
        uint16_t resv;
      };
      static_assert(sizeof(buf_entry) == 16);

      /// @brief struct io_uring_buf_reg.
      struct buf_reg
      {
        uint64_t ring_addr;
        uint32_t ring_entries;
        uint16_t bgid;
        uint16_t flags;
        uint64_t resv[3];
      };

      /// @brief The native area of an operation, as `T` (created at submit).
      template<class T>
      T* native_of(unsigned char* native) noexcept
      {
        return std::launder(reinterpret_cast<T*>(native));
      }

      accept_native* accept_native_of(async_io_accept_op& op) noexcept
      {
        return native_of<accept_native>(
            op.native + detail::ASYNC_IO_ACCEPT_LOC_SIZE);
      }

      uint64_t address_of(const void* p) noexcept
      {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
      }

      /// @brief The backend state in async_io_queue::native.
      struct uring_queue
      {
        uint64_t id;
        int ring_fd;
        int event_fd;
        void* ring;
        size_t ring_size;
        io_uring_sqe* sqes;
        size_t sqes_size;
        uint32_t* sq_khead;
        uint32_t* sq_ktail;
        uint32_t* cq_khead;
        uint32_t* cq_ktail;
        io_uring_cqe* cqes;
        uint32_t sq_mask;
        uint32_t sq_entries;
        /// @brief Next submission slot (published to sq_ktail before each enter)
        uint32_t sq_tail;
        uint32_t cq_mask;
        uint32_t cq_entries;
        uint32_t capacity;
        /// @brief Submitted and not yet returned by a wait (owner only)
        uint32_t in_flight;
        /// @brief Completions only appear during io_uring_enter
        bool defer_taskrun;
        /// @brief The wake poll is in the ring
        bool wake_armed;
        /// @brief The wake poll failed: wakes are no longer delivered
        bool wake_broken;
        /// @brief Buffer pools can be created (6.0)
        bool pools;
        /// @brief The kernel group id the next pool tries first
        uint16_t next_group;
        /// @brief 1 while the eventfd holds an unconsumed wake
        std::atomic<uint32_t> wake_pending;
      };

      uring_queue* state(async_io_queue& q) noexcept
      {
        return detail::async_io_state<uring_queue>(q);
      }

      /// @brief The backend state in async_io_pool::native.
      struct uring_pool
      {
        uring_queue* queue;
        buf_entry* ring;
        uint16_t group;
        uint16_t mask;
        /// @brief The next entry to write (published to the ring's tail)
        uint16_t tail;
      };

      uring_pool* pool_state(async_io_pool& pool) noexcept
      {
        static_assert(sizeof(uring_pool) <= ASYNC_IO_POOL_NATIVE_SIZE);
        static_assert(alignof(uring_pool) <= 8);
        return std::launder(reinterpret_cast<uring_pool*>(pool.native));
      }

      uint32_t load_acquire(uint32_t* p) noexcept
      {
        return std::atomic_ref<uint32_t>(*p).load(std::memory_order_acquire);
      }

      void store_release(uint32_t* p, uint32_t v) noexcept
      {
        std::atomic_ref<uint32_t>(*p).store(v, std::memory_order_release);
      }

      /// @brief Entries written and not yet taken by the kernel.
      uint32_t unsubmitted(uring_queue* s) noexcept
      {
        return s->sq_tail - load_acquire(s->sq_khead);
      }

      /// @brief io_uring_enter after publishing the submission tail.
      /// @return The kernel's result, or -errno
      long enter(
          uring_queue* s, uint32_t min_complete, uint32_t flags,
          const getevents_arg* arg) noexcept
      {
        store_release(s->sq_ktail, s->sq_tail);
        const uint32_t to_submit = unsubmitted(s);
        if (arg != nullptr)
          flags |= ENTER_EXT_ARG;
        const long r = ::syscall(
            __NR_io_uring_enter, s->ring_fd, to_submit, min_complete, flags, arg,
            arg != nullptr ? sizeof(getevents_arg) : size_t{0});
        return r < 0 ? -static_cast<long>(errno) : r;
      }

      /// @brief An io_uring_enter error that leaves the ring usable:
      /// interrupted (EINTR), no memory for requests now (EAGAIN), or
      /// completions waiting to be collected (EBUSY).
      bool transient(long r) noexcept
      {
        return r == -EINTR || r == -EAGAIN || r == -EBUSY;
      }

      /// @brief How a submission refused with errno `e` is reported: for now
      /// (the ring still works), or for good
      async_io_submit_result submit_failure(int e) noexcept
      {
        return transient(-static_cast<long>(e))
                   ? async_io_submit_result::ASYNC_IO_SUBMIT_NO_RESOURCES
                   : async_io_submit_result::ASYNC_IO_SUBMIT_SYSTEM_ERROR;
      }

      /// @brief A cleared submission entry, handing queued entries to the
      /// kernel first if the queue is full.
      /// @return null if the queue stays full
      io_uring_sqe* get_sqe(uring_queue* s) noexcept
      {
        if (unsubmitted(s) >= s->sq_entries)
        {
          (void)enter(s, 0, 0, nullptr);
          if (unsubmitted(s) >= s->sq_entries)
            return nullptr;
        }
        io_uring_sqe* sqe = &s->sqes[s->sq_tail & s->sq_mask];
        ::memset(sqe, 0, sizeof(*sqe));
        return sqe;
      }

      /// @brief Queues the wake poll (it reaches the kernel with the next
      /// enter: a wake sent meanwhile is seen at once).
      void arm_wake(uring_queue* s) noexcept
      {
        io_uring_sqe* sqe = get_sqe(s);
        if (sqe == nullptr)
          return; // tried again by the next wait
        sqe->opcode      = OP_POLL_ADD;
        sqe->fd          = s->event_fd;
        sqe->poll_events = POLLIN;
        sqe->user_data   = UD_WAKE;
        ++s->sq_tail;
        s->wake_armed = true;
      }

      /// @brief The result of an operation that failed with `e`, mapped
      /// as the matching try-now call maps it.
      status<async_io_result> op_error(async_io_op_header& h, int e) noexcept
      {
        using R = async_io_result;
        using K = async_io_op_kind;
        if (e == ECANCELED || e == EINTR)
          return fail(R::ASYNC_IO_CANCELED, e);
        if (e == ENOBUFS && detail::async_io_is_pool_kind(h.kind))
          return fail(R::ASYNC_IO_POOL_EMPTY, e);
        switch (h.kind)
        {
        case K::ASYNC_IO_OP_READ:
        case K::ASYNC_IO_OP_WRITE:
          if (e == ENOSPC || e == EDQUOT)
            return fail(R::ASYNC_IO_NO_SPACE, e);
          if (e == EFBIG)
            return fail(R::ASYNC_IO_FILE_TOO_LARGE, e);
          if (e == EIO)
            return fail(R::ASYNC_IO_IO_ERROR, e);
          if (e == EINVAL)
            return fail(R::ASYNC_IO_MISALIGNED, e);
          break;
        case K::ASYNC_IO_OP_SEND_STREAM:
          if (e == ECONNRESET || e == EPIPE || e == ETIMEDOUT || e == ECONNABORTED)
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          break;
        case K::ASYNC_IO_OP_RECEIVE_STREAM:
        case K::ASYNC_IO_OP_RECEIVE_STREAM_POOL:
          if (e == ECONNRESET || e == EPIPE || e == ECONNABORTED)
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          if (e == ETIMEDOUT)
            return fail(R::ASYNC_IO_TIMED_OUT, e);
          break;
        case K::ASYNC_IO_OP_SEND_DATAGRAM:
        {
          const bool segmented = detail::async_io_op_as<async_io_datagram_send_op>(h)
                                     .datagram.segment_size
                                 != 0;
          if (segmented && e == EIO) // this route or device cannot segment
            return fail(R::ASYNC_IO_SEGMENTATION_UNAVAILABLE, e);
          if (segmented && e == EINVAL) // a segment above the path MTU, or too many
            return fail(R::ASYNC_IO_DATAGRAM_TOO_LARGE, e);
          switch (e)
          {
          case EMSGSIZE:
            return fail(R::ASYNC_IO_DATAGRAM_TOO_LARGE, e);
          case ENETUNREACH:
          case EHOSTUNREACH:
          case ENETDOWN:
          case EHOSTDOWN:
            return fail(R::ASYNC_IO_UNREACHABLE, e);
          case EACCES:
          case EPERM: // a firewall rule
            return fail(R::ASYNC_IO_ACCESS_DENIED, e);
          case ENOBUFS:
          case ENOMEM:
            return fail(R::ASYNC_IO_NO_RESOURCES, e);
          case ECONNREFUSED: // connected socket: the peer's port is closed
            return fail(R::ASYNC_IO_REFUSED, e);
          default:
            break;
          }
          break;
        }
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL:
          if (e == ECONNREFUSED) // connected socket: the peer's port is closed
            return fail(R::ASYNC_IO_REFUSED, e);
          break;
        case K::ASYNC_IO_OP_READABLE:
          // A broken connection shows in the poll's mask (OK), and the
          // receive that follows reports it: only the poll itself fails here
          break;
        case K::ASYNC_IO_OP_CONNECT:
          switch (e)
          {
          case ECONNREFUSED:
            return fail(R::ASYNC_IO_REFUSED, e);
          case ENETUNREACH:
          case EHOSTUNREACH:
          case ENETDOWN:
          case EHOSTDOWN:
            return fail(R::ASYNC_IO_UNREACHABLE, e);
          case ETIMEDOUT:
            return fail(R::ASYNC_IO_TIMED_OUT, e);
          case EADDRNOTAVAIL:
          case EADDRINUSE:
            return fail(R::ASYNC_IO_ADDRESS_UNAVAILABLE, e);
          case EACCES:
          case EPERM:
            return fail(R::ASYNC_IO_ACCESS_DENIED, e);
          case EAFNOSUPPORT:
            return fail(R::ASYNC_IO_WRONG_FAMILY, e);
          default:
            break;
          }
          break;
        case K::ASYNC_IO_OP_ACCEPT:
          switch (e)
          {
          case ECONNABORTED:
          case EPROTO: // a protocol error on the waiting connection
            return fail(R::ASYNC_IO_CONNECTION_RESET, e);
          case EMFILE:
          case ENFILE:
            return fail(R::ASYNC_IO_TOO_MANY_OPEN, e);
          case ENOBUFS:
          case ENOMEM:
            return fail(R::ASYNC_IO_NO_RESOURCES, e);
          default:
            break;
          }
          break;
        }
        return fail(R::ASYNC_IO_SYSTEM_ERROR, e);
      }

      /// @brief Fills a completion from the kernel's result `res` and the
      /// completion's `flags`.
      void finish(
          async_io_completion& c, async_io_op_header& h, int res,
          uint32_t flags) noexcept
      {
        using K = async_io_op_kind;
        c.more  = (flags & CQE_F_MORE) != 0;
        if ((flags & CQE_F_BUFFER) != 0)
          c.buffer_id = static_cast<uint16_t>(flags >> CQE_BUFFER_SHIFT);
        if (res < 0)
        {
          if (h.kind == K::ASYNC_IO_OP_CONNECT && res == -EISCONN)
            return; // connected already: OK, as for socket_connect()
          c.result = op_error(h, -res);
          return;
        }
        switch (h.kind)
        {
        case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
        {
          auto& op = detail::async_io_op_as<async_io_datagram_receive_op>(h);
          auto* n  = native_of<datagram_receive_native>(op.native);
          detail::socket_datagram_receive_finish(
              n->m, n->address, static_cast<size_t>(res), false, &op.datagram);
          c.transferred = static_cast<uint32_t>(res);
          return;
        }
        case K::ASYNC_IO_OP_ACCEPT:
        {
          auto& op   = detail::async_io_op_as<async_io_accept_op>(h);
          c.accepted = res;
          if (!detail::endpoint_from_native(accept_native_of(op)->address, &op.peer))
            op.peer = ip_endpoint{};
          return;
        }
        case K::ASYNC_IO_OP_CONNECT:
          return;
        case K::ASYNC_IO_OP_READABLE:
          return; // `res` is the poll's event mask, not a byte count
        default:
          c.transferred = static_cast<uint32_t>(res);
          return;
        }
      }

      /// @brief Takes completions into `out` (from index `n`), handling
      /// internal ones on the way.
      /// @return The new number of completions in `out`
      size_t reap(
          uring_queue* s, async_io_completion* out, size_t capacity, size_t n,
          bool* woken) noexcept
      {
        uint32_t head       = *s->cq_khead; // written by this thread only
        const uint32_t tail = load_acquire(s->cq_ktail);
        while (head != tail)
        {
          const io_uring_cqe& cqe = s->cqes[head & s->cq_mask];
          if (cqe.user_data == UD_WAKE)
          {
            s->wake_armed = false;
            if (cqe.res < 0)
              s->wake_broken = true; // not armed again: no busy loop
            // Empty the eventfd, then clear the flag: a wake sent in
            // between finds it still set and is covered by this return
            uint64_t value = 0;
            (void)!::read(s->event_fd, &value, sizeof(value));
            s->wake_pending.exchange(0, std::memory_order_acq_rel);
            *woken = true;
          }
          else if (cqe.user_data != UD_CANCEL)
          {
            if (n == capacity)
              break; // the rest stays for the next wait
            async_io_completion& c = out[n++];
            c                      = async_io_completion{};
            const uint64_t tag     = cqe.user_data & USER_TAG_MASK;
            c.op                   = reinterpret_cast<async_io_op_header*>(
                static_cast<uintptr_t>(cqe.user_data & ~USER_TAG_MASK));
            if (tag == REJECTED_TAG)
              c.result = fail(static_cast<async_io_result>(c.op->native[0]));
            else
              finish(c, *c.op, cqe.res, cqe.flags);
            if (!c.more) // a multishot receive stays in flight
              --s->in_flight;
          }
          ++head;
        }
        store_release(s->cq_khead, head);
        return n;
      }

      void close_ring(uring_queue* s) noexcept
      {
        if (s->sqes != nullptr)
          ::munmap(s->sqes, s->sqes_size);
        if (s->ring != nullptr)
          ::munmap(s->ring, s->ring_size);
        if (s->ring_fd >= 0)
          ::close(s->ring_fd);
        if (s->event_fd >= 0)
          ::close(s->event_fd);
      }

      /// @brief Maps a refusal of io_uring_setup.
      status<async_io_queue_create_result> setup_error(int e) noexcept
      {
        using R = async_io_queue_create_result;
        switch (e)
        {
        case ENOSYS:
        case EINVAL:
          return fail(R::ASYNC_IO_QUEUE_CREATE_TOO_OLD, e);
        case EPERM:
        case EACCES:
          return fail(R::ASYNC_IO_QUEUE_CREATE_DISABLED, e);
        case ENOMEM:
          return fail(R::ASYNC_IO_QUEUE_CREATE_OUT_OF_MEMORY, e);
        default:
          return fail(R::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
      }

      /// @brief READ, WRITE and ASYNC_CANCEL are supported by the ring
      /// (`supported`), and SEND_ZC, standing for 6.0 (`pools`).
      /// @return 0, or the errno of the probe
      int probe(int fd, bool* supported, bool* pools) noexcept
      {
        probe_buffer p{};
        if (::syscall(__NR_io_uring_register, fd, REGISTER_PROBE, &p, PROBE_OPS) < 0)
          return errno;
        auto has = [&p](uint8_t op) noexcept
        { return op <= p.last_op && (p.ops[op].flags & PROBE_OP_SUPPORTED) != 0; };
        *supported = has(OP_READ) && has(OP_WRITE) && has(OP_ASYNC_CANCEL);
        *pools     = has(OP_SEND_ZC);
        return 0;
      }
    } // namespace

    namespace detail
    {
      status<async_io_queue_create_result> platform_async_io_create(
          uint32_t capacity, uint64_t id, async_io_queue& q) noexcept
      {
        using R        = async_io_queue_create_result;
        uring_queue* s = new (q.native) uring_queue();
        s->id          = id;
        s->ring_fd     = -1;
        s->event_fd    = -1;
        s->capacity    = capacity;
        s->wake_pending.store(0, std::memory_order_relaxed);

        // Most capable setup first; EINVAL means an unknown flag
        const uint32_t flag_sets[] = {
            SETUP_CQSIZE | SETUP_SUBMIT_ALL | SETUP_SINGLE_ISSUER
                | SETUP_DEFER_TASKRUN,
            SETUP_CQSIZE | SETUP_SUBMIT_ALL,
            SETUP_CQSIZE,
        };
        io_uring_params p{};
        int e = 0;
        for (const uint32_t flags : flag_sets)
        {
          ::memset(&p, 0, sizeof(p));
          p.flags       = flags;
          p.cq_entries  = 2 * capacity + 2;
          const long fd = ::syscall(__NR_io_uring_setup, capacity + 1, &p);
          if (fd >= 0)
          {
            s->ring_fd = static_cast<int>(fd);
            break;
          }
          e = errno;
          if (e != EINVAL)
            break;
        }
        if (s->ring_fd < 0)
        {
          s->~uring_queue();
          return setup_error(e);
        }
        s->defer_taskrun = (p.flags & SETUP_DEFER_TASKRUN) != 0;

        if ((p.features & REQUIRED_FEATURES) != REQUIRED_FEATURES)
        {
          close_ring(s);
          s->~uring_queue();
          return fail(R::ASYNC_IO_QUEUE_CREATE_TOO_OLD);
        }
        bool supported = false;
        bool pools     = false;
        if (const int pe = probe(s->ring_fd, &supported, &pools);
            pe != 0 || !supported)
        {
          close_ring(s);
          s->~uring_queue();
          if (pe != 0 && pe != EINVAL)
            return fail(R::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR, pe);
          return pe != 0 ? fail(R::ASYNC_IO_QUEUE_CREATE_TOO_OLD, pe)
                         : fail(R::ASYNC_IO_QUEUE_CREATE_TOO_OLD);
        }
        s->pools = pools;

        // One mapping for both rings (SINGLE_MMAP), one for the entries
        const size_t sq_size = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
        const size_t cq_size = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
        s->ring_size         = sq_size > cq_size ? sq_size : cq_size;
        void* ring           = ::mmap(
            nullptr, s->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
            s->ring_fd, static_cast<off_t>(OFF_SQ_RING));
        if (ring == MAP_FAILED)
        {
          e = errno;
          close_ring(s);
          s->~uring_queue();
          return e == ENOMEM ? fail(R::ASYNC_IO_QUEUE_CREATE_OUT_OF_MEMORY, e)
                             : fail(R::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
        s->ring      = ring;
        s->sqes_size = p.sq_entries * sizeof(io_uring_sqe);
        void* sqes   = ::mmap(
            nullptr, s->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
            s->ring_fd, static_cast<off_t>(OFF_SQES));
        if (sqes == MAP_FAILED)
        {
          e = errno;
          close_ring(s);
          s->~uring_queue();
          return e == ENOMEM ? fail(R::ASYNC_IO_QUEUE_CREATE_OUT_OF_MEMORY, e)
                             : fail(R::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
        s->sqes = static_cast<io_uring_sqe*>(sqes);

        auto* base    = static_cast<unsigned char*>(ring);
        s->sq_khead   = reinterpret_cast<uint32_t*>(base + p.sq_off.head);
        s->sq_ktail   = reinterpret_cast<uint32_t*>(base + p.sq_off.tail);
        s->sq_mask    = *reinterpret_cast<uint32_t*>(base + p.sq_off.ring_mask);
        s->sq_entries = p.sq_entries;
        s->sq_tail    = *s->sq_ktail;
        s->cq_khead   = reinterpret_cast<uint32_t*>(base + p.cq_off.head);
        s->cq_ktail   = reinterpret_cast<uint32_t*>(base + p.cq_off.tail);
        s->cq_mask    = *reinterpret_cast<uint32_t*>(base + p.cq_off.ring_mask);
        s->cq_entries = p.cq_entries;
        s->cqes       = reinterpret_cast<io_uring_cqe*>(base + p.cq_off.cqes);
        // Submission slot i always holds entry i
        auto* array = reinterpret_cast<uint32_t*>(base + p.sq_off.array);
        for (uint32_t i = 0; i < p.sq_entries; ++i)
          array[i] = i;

        s->event_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (s->event_fd < 0)
        {
          e = errno;
          close_ring(s);
          s->~uring_queue();
          return fail(R::ASYNC_IO_QUEUE_CREATE_SYSTEM_ERROR, e);
        }
        arm_wake(s);
        return {};
      }

      void platform_async_io_destroy(async_io_queue& q) noexcept
      {
        uring_queue* s = state(q);
        // Closing the ring cancels the wake poll; nothing else is in flight
        close_ring(s);
        s->~uring_queue();
      }

      uint64_t platform_async_io_id(async_io_queue& q) noexcept
      {
        return state(q)->id;
      }

      uint32_t platform_async_io_in_flight(async_io_queue& q) noexcept
      {
        return state(q)->in_flight;
      }

      status<async_io_attach_result> platform_async_io_attach(
          async_io_queue& q, native_file_t file) noexcept
      {
        // io_uring takes any descriptor: the attachment is bookkeeping
        // (async_io.cpp checks it in tracked builds)
        (void)q;
        (void)file;
        return {};
      }

      status<async_io_attach_result> platform_async_io_attach_socket(
          async_io_queue& q, socket_handle socket) noexcept
      {
        // As for files: bookkeeping only
        (void)q;
        (void)socket;
        return {};
      }

      status<async_io_submit_result> platform_async_io_submit(
          async_io_queue& q, async_io_op_header* const* ops, size_t count,
          size_t* submitted) noexcept
      {
        using R        = async_io_submit_result;
        using K        = async_io_op_kind;
        uring_queue* s = state(q);
        // What the kernel copies when it takes an entry: about 10 KiB
        constexpr size_t PIECES    = 4 * SOCKET_GATHER_MAX;
        constexpr size_t HEADERS   = 64;
        constexpr size_t ADDRESSES = 64;
        iovec pieces[PIECES];
        msghdr headers[HEADERS];
        native_address addresses[ADDRESSES];
        size_t pieces_used    = 0;
        size_t headers_used   = 0;
        size_t addresses_used = 0;
        // Class bytes of the socket of the last datagram send (ECN merging)
        socket_class_cache classes;

        // Entries from chunk_tail on stand for ops[chunk_first, i)
        size_t i            = 0;
        size_t chunk_first  = 0;
        uint32_t chunk_tail = s->sq_tail;

        // Hands every entry written to the kernel. On refusal, takes back
        // this chunk's entries not taken. @return 0, or the errno
        auto hand_over = [&]() noexcept -> int
        {
          int e = 0;
          for (;;)
          {
            const long r = enter(s, 0, 0, nullptr);
            if (unsubmitted(s) == 0)
              break;
            if (r == -EINTR)
              continue;
            if (r < 0)
            {
              e = static_cast<int>(-r);
              break;
            }
            if (r == 0) // no progress: the kernel keeps refusing
            {
              e = EAGAIN;
              break;
            }
            // Progress: a kernel without SUBMIT_ALL stopped after a failing
            // entry (which completes with its error); hand the rest over
          }
          if (e != 0)
          {
            const uint32_t head = load_acquire(s->sq_khead);
            // The first entry of this chunk the kernel did not take
            const uint32_t keep =
                static_cast<int32_t>(head - chunk_tail) > 0 ? head : chunk_tail;
            const uint32_t dropped = s->sq_tail - keep;
            s->sq_tail             = keep;
            store_release(s->sq_ktail, s->sq_tail);
            s->in_flight -= dropped;
            i -= dropped;
            return e;
          }
          chunk_first    = i;
          chunk_tail     = s->sq_tail;
          pieces_used    = 0;
          headers_used   = 0;
          addresses_used = 0;
          return 0;
        };

        while (i < count && s->in_flight < s->capacity)
        {
          async_io_op_header& h          = *ops[i];
          const async_io_result rejected = detail::async_io_rejection(h);
          const bool refused             = rejected != async_io_result::ASYNC_IO_OK;
          size_t need_pieces             = 0;
          size_t need_headers            = 0;
          size_t need_addresses          = 0;
          if (!refused)
          {
            switch (h.kind)
            {
            case K::ASYNC_IO_OP_SEND_STREAM:
              need_pieces = detail::async_io_op_as<async_io_stream_send_op>(h).count;
              need_headers = 1;
              break;
            case K::ASYNC_IO_OP_RECEIVE_STREAM:
              need_pieces =
                  detail::async_io_op_as<async_io_stream_receive_op>(h).count;
              break;
            case K::ASYNC_IO_OP_SEND_DATAGRAM:
            {
              const uint32_t b = detail::async_io_op_as<async_io_datagram_send_op>(h)
                                     .datagram.buffer_count;
              need_pieces      = b == 0 ? 1 : b;
              break;
            }
            case K::ASYNC_IO_OP_CONNECT:
              need_addresses = 1;
              break;
            default:
              break;
            }
          }
          if (unsubmitted(s) >= s->sq_entries || pieces_used + need_pieces > PIECES
              || headers_used + need_headers > HEADERS
              || addresses_used + need_addresses > ADDRESSES)
          {
            if (const int e = hand_over(); e != 0)
            {
              *submitted = i;
              return fail(submit_failure(e), e);
            }
            if (unsubmitted(s) >= s->sq_entries)
            {
              *submitted = i;
              return fail(R::ASYNC_IO_SUBMIT_NO_RESOURCES, EBUSY);
            }
          }

          io_uring_sqe* sqe = &s->sqes[s->sq_tail & s->sq_mask];
          ::memset(sqe, 0, sizeof(*sqe));
          sqe->user_data = address_of(&h);
          if (refused)
          {
            // Completes at once, with the result kept in the header
            h.native[0]    = static_cast<unsigned char>(rejected);
            sqe->opcode    = OP_NOP;
            sqe->fd        = -1;
            sqe->user_data = address_of(&h) | REJECTED_TAG;
          }
          else
            switch (h.kind)
            {
            case K::ASYNC_IO_OP_READ:
            case K::ASYNC_IO_OP_WRITE:
            {
              async_io_file_op& op = detail::async_io_file_op_of(h);
              sqe->opcode = h.kind == K::ASYNC_IO_OP_READ ? OP_READ : OP_WRITE;
              sqe->fd     = op.file.native;
              sqe->off    = op.offset;
              sqe->addr   = address_of(op.buffer);
              sqe->len    = op.size;
              break;
            }
            case K::ASYNC_IO_OP_SEND_STREAM:
            {
              auto& op  = detail::async_io_op_as<async_io_stream_send_op>(h);
              iovec* p  = pieces + pieces_used;
              msghdr* m = &headers[headers_used];
              *m        = msghdr{};
              for (uint32_t b = 0; b < op.count; ++b)
                p[b] =
                    iovec{const_cast<void*>(op.buffers[b].data), op.buffers[b].size};
              m->msg_iov    = p;
              m->msg_iovlen = op.count;
              pieces_used += op.count;
              headers_used += 1;
              sqe->opcode   = OP_SENDMSG;
              sqe->fd       = op.socket.native;
              sqe->addr     = address_of(m);
              sqe->len      = 1;
              sqe->rw_flags = MSG_NOSIGNAL; // msg_flags shares this field
              break;
            }
            case K::ASYNC_IO_OP_RECEIVE_STREAM:
            {
              auto& op = detail::async_io_op_as<async_io_stream_receive_op>(h);
              auto* n  = new (op.native) stream_receive_native{};
              iovec* p = pieces + pieces_used;
              for (uint32_t b = 0; b < op.count; ++b)
                p[b] = iovec{op.buffers[b].data, op.buffers[b].size};
              n->m.msg_iov    = p;
              n->m.msg_iovlen = op.count;
              pieces_used += op.count;
              sqe->opcode = OP_RECVMSG;
              sqe->fd     = op.socket.native;
              sqe->addr   = address_of(&n->m);
              sqe->len    = 1;
              break;
            }
            case K::ASYNC_IO_OP_SEND_DATAGRAM:
            {
              auto& op = detail::async_io_op_as<async_io_datagram_send_op>(h);
              auto* n  = new (op.native) datagram_send_native{};
              detail::socket_datagram_send_header(
                  n->m, op.datagram, op.socket.family, &n->address,
                  pieces + pieces_used, &n->control, op.socket.native, classes);
              pieces_used += need_pieces;
              sqe->opcode   = OP_SENDMSG;
              sqe->fd       = op.socket.native;
              sqe->addr     = address_of(&n->m);
              sqe->len      = 1;
              sqe->rw_flags = MSG_NOSIGNAL; // msg_flags shares this field
              break;
            }
            case K::ASYNC_IO_OP_RECEIVE_DATAGRAM:
            {
              auto& op = detail::async_io_op_as<async_io_datagram_receive_op>(h);
              auto* n  = new (op.native) datagram_receive_native{};
              detail::socket_datagram_receive_header(
                  n->m, op.datagram, &n->address, &n->piece, &n->control);
              sqe->opcode = OP_RECVMSG;
              sqe->fd     = op.socket.native;
              sqe->addr   = address_of(&n->m);
              sqe->len    = 1;
              break;
            }
            case K::ASYNC_IO_OP_CONNECT:
            {
              auto& op           = detail::async_io_op_as<async_io_connect_op>(h);
              native_address* a  = &addresses[addresses_used++];
              const socklen_t sz = endpoint_to_native(op.peer, op.socket.family, a);
              sqe->opcode        = OP_CONNECT;
              sqe->fd            = op.socket.native;
              sqe->addr          = address_of(a);
              sqe->off           = sz; // the address length, by value
              break;
            }
            case K::ASYNC_IO_OP_ACCEPT:
            {
              auto& op = detail::async_io_op_as<async_io_accept_op>(h);
              auto* n  = new (op.native + ASYNC_IO_ACCEPT_LOC_SIZE) accept_native{};
              n->size  = static_cast<socklen_t>(sizeof(n->address));
              sqe->opcode = OP_ACCEPT;
              sqe->fd     = op.listener.native;
              sqe->addr   = address_of(&n->address);
              sqe->off    = address_of(&n->size); // the length, by address
              // accept_flags shares this field
              sqe->rw_flags = SOCK_NONBLOCK | SOCK_CLOEXEC;
              break;
            }
            case K::ASYNC_IO_OP_RECEIVE_STREAM_POOL:
            {
              auto& op = detail::async_io_op_as<async_io_pool_stream_receive_op>(h);
              // No address and length: the kernel takes a whole buffer
              sqe->opcode    = OP_RECV;
              sqe->fd        = op.socket.native;
              sqe->flags     = SQE_BUFFER_SELECT;
              sqe->buf_group = pool_state(*op.pool)->group;
              if (op.multishot)
                sqe->ioprio = RECV_MULTISHOT;
              break;
            }
            case K::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL:
            {
              auto& op =
                  detail::async_io_op_as<async_io_pool_datagram_receive_op>(h);
              auto* n             = new (op.native) pool_datagram_native{};
              n->m.msg_name       = n->name;
              n->m.msg_namelen    = static_cast<socklen_t>(sizeof(n->name));
              n->m.msg_control    = n->control.bytes;
              n->m.msg_controllen = static_cast<decltype(n->m.msg_controllen)>(
                  sizeof(n->control.bytes));
              sqe->opcode    = OP_RECVMSG;
              sqe->fd        = op.socket.native;
              sqe->addr      = address_of(&n->m);
              sqe->len       = 1;
              sqe->flags     = SQE_BUFFER_SELECT;
              sqe->buf_group = pool_state(*op.pool)->group;
              sqe->ioprio    = RECV_MULTISHOT;
              break;
            }
            case K::ASYNC_IO_OP_READABLE:
            {
              // Single-shot: POLLIN also fires at the end of the stream, and
              // the kernel always reports POLLERR and POLLHUP
              auto& op         = detail::async_io_op_as<async_io_readable_op>(h);
              sqe->opcode      = OP_POLL_ADD;
              sqe->fd          = op.socket.native;
              sqe->poll_events = POLLIN;
              break;
            }
            }
          ++s->sq_tail;
          ++s->in_flight;
          ++i;
        }
        if (s->sq_tail != chunk_tail)
        {
          if (const int e = hand_over(); e != 0)
          {
            *submitted = i;
            return fail(submit_failure(e), e);
          }
        }
        *submitted = i;
        return {};
      }

      status<async_io_wait_result> platform_async_io_wait(
          async_io_queue& q, async_io_completion* out, size_t capacity,
          size_t min_count, awake_instant deadline, size_t* count) noexcept
      {
        using R        = async_io_wait_result;
        uring_queue* s = state(q);
        bool woken     = false;
        size_t n       = reap(s, out, capacity, 0, &woken);
        bool entered   = false;
        for (;;)
        {
          if (!s->wake_armed && !s->wake_broken)
            arm_wake(s);
          const bool need_more = n < min_count && !woken;
          if (!need_more)
          {
            // Nothing found yet: run deferred completions and hand queued
            // entries to the kernel once, without blocking
            if (n == 0 && !woken && !entered
                && (s->defer_taskrun || unsubmitted(s) != 0))
            {
              entered      = true;
              const long r = enter(s, 0, ENTER_GETEVENTS, nullptr);
              n            = reap(s, out, capacity, n, &woken);
              if (r < 0 && !transient(r))
              {
                *count = n;
                return fail(R::ASYNC_IO_WAIT_SYSTEM_ERROR, static_cast<int>(-r));
              }
              continue;
            }
            break;
          }

          getevents_arg arg{};
          kernel_timespec ts{};
          const getevents_arg* argp = nullptr;
          if (!deadline.is_forever())
          {
            const awake_instant now = awake_now();
            if (now >= deadline)
            {
              // Past the deadline: what is ready is still collected. With
              // deferred completions (or entries not handed over yet), that
              // takes one enter, without waiting.
              if (!entered && (s->defer_taskrun || unsubmitted(s) != 0))
              {
                entered      = true;
                const long r = enter(s, 0, ENTER_GETEVENTS, nullptr);
                n            = reap(s, out, capacity, n, &woken);
                if (r < 0 && !transient(r))
                {
                  *count = n;
                  return fail(R::ASYNC_IO_WAIT_SYSTEM_ERROR, static_cast<int>(-r));
                }
                continue;
              }
              *count = n;
              return {
                  R::ASYNC_IO_WAIT_TIMED_OUT, native_error_kind::NATIVE_ERROR_NONE,
                  0};
            }
            const int64_t remaining = deadline.ns - now.ns; // > 0
            ts.tv_sec               = remaining / 1000000000;
            ts.tv_nsec              = remaining % 1000000000;
            arg.ts = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&ts));
            argp   = &arg;
          }
          // One completion at a time, whatever is missing: the kernel sleeps
          // until `min_complete` entries are ready, and a wake is a single
          // one (the poll), so asking for more would sleep through it. The
          // loop collects the rest.
          entered      = true;
          const long r = enter(s, 1, ENTER_GETEVENTS, argp);
          n            = reap(s, out, capacity, n, &woken);
          if (r >= 0)
            continue; // collected, or internal completions only: check again
          if (r == -ETIME)
            continue; // satisfied meanwhile, TIMED_OUT, or an early timer: wait again
          if (transient(r))
            break; // an interruption: an early return
          *count = n;
          return fail(R::ASYNC_IO_WAIT_SYSTEM_ERROR, static_cast<int>(-r));
        }
        *count = n;
        return {};
      }

      void platform_async_io_cancel(
          async_io_queue& q, async_io_op_header& op) noexcept
      {
        uring_queue* s    = state(q);
        io_uring_sqe* sqe = get_sqe(s);
        if (sqe == nullptr)
          return; // best effort: the operation completes on its own
        sqe->opcode    = OP_ASYNC_CANCEL;
        sqe->fd        = -1;
        sqe->addr      = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&op));
        sqe->user_data = UD_CANCEL;
        ++s->sq_tail;
      }

      void platform_async_io_wake(async_io_queue& q) noexcept
      {
        uring_queue* s = state(q);
        if (s->wake_pending.exchange(1, std::memory_order_acq_rel) != 0)
          return; // a wake is already pending
        const uint64_t one = 1;
        ssize_t r          = 0;
        do
        {
          r = ::write(s->event_fd, &one, sizeof(one));
        } while (r < 0 && errno == EINTR);
        if (r < 0)
          s->wake_pending.store(0, std::memory_order_release);
      }

      status<async_io_pool_create_result> platform_async_io_pool_create(
          async_io_queue& q, const async_io_pool_desc& desc,
          async_io_pool& out) noexcept
      {
        using R        = async_io_pool_create_result;
        uring_queue* s = state(q);
        if (!s->pools)
          return fail(R::ASYNC_IO_POOL_CREATE_UNSUPPORTED);
        auto* ring = static_cast<buf_entry*>(desc.ring_memory);
        // The kernel starts reading at the tail found in the ring: empty
        std::atomic_ref<uint16_t>(ring[0].resv).store(0, std::memory_order_relaxed);
        buf_reg reg{};
        reg.ring_addr    = address_of(ring);
        reg.ring_entries = desc.entries;
        int e            = EEXIST;
        // Group ids are not reused while registered: skip those in use
        for (uint32_t tries = 0; tries <= 0xFFFF && e == EEXIST; ++tries)
        {
          reg.bgid = s->next_group++;
          e        = ::syscall(
                         __NR_io_uring_register, s->ring_fd, REGISTER_PBUF_RING, &reg, 1)
                             < 0
                         ? errno
                         : 0;
        }
        if (e != 0)
          return e == ENOMEM ? fail(R::ASYNC_IO_POOL_CREATE_OUT_OF_MEMORY, e)
                             : fail(R::ASYNC_IO_POOL_CREATE_SYSTEM_ERROR, e);
        uring_pool* p = new (out.native) uring_pool{};
        p->queue      = s;
        p->ring       = ring;
        p->group      = reg.bgid;
        p->mask       = static_cast<uint16_t>(desc.entries - 1);
        p->tail       = 0;
        return {};
      }

      void platform_async_io_pool_destroy(async_io_pool& pool) noexcept
      {
        uring_pool* p = pool_state(pool);
        buf_reg reg{};
        reg.bgid = p->group;
        (void)::syscall(
            __NR_io_uring_register, p->queue->ring_fd, UNREGISTER_PBUF_RING, &reg,
            1);
        p->~uring_pool();
      }

      void platform_async_io_pool_provide(
          async_io_pool& pool, const async_io_pool_buffer* buffers,
          size_t count) noexcept
      {
        uring_pool* p = pool_state(pool);
        uint16_t tail = p->tail;
        for (size_t i = 0; i < count; ++i)
        {
          // Field by field: entry 0's `resv` is the tail
          buf_entry& b = p->ring[tail & p->mask];
          b.addr       = address_of(buffers[i].address);
          b.len        = buffers[i].size;
          b.bid        = buffers[i].id;
          tail         = static_cast<uint16_t>(tail + 1);
        }
        // Release: the kernel sees the entries once it sees the new tail
        std::atomic_ref<uint16_t>(p->ring[0].resv)
            .store(tail, std::memory_order_release);
        p->tail = tail;
      }

      const void* platform_async_io_pool_datagram(
          const void* buffer, uint32_t transferred, datagram_receive& out) noexcept
      {
        // The header, then the address area, the control area and the
        // payload, sized as the receive's msghdr asked
        const auto* b = static_cast<const unsigned char*>(buffer);
        recvmsg_out h;
        ::memcpy(&h, b, sizeof(h));
        native_address address{};
        const size_t name_size =
            h.namelen < sizeof(address) ? h.namelen : sizeof(address);
        ::memcpy(&address, b + sizeof(h), name_size);
        msghdr m{};
        if (h.controllen != 0)
        {
          // Read in place: the buffer is 8-aligned, and so is this offset
          m.msg_control = const_cast<unsigned char*>(
              b + sizeof(h) + sizeof(pool_datagram_native::name));
          m.msg_controllen = static_cast<decltype(m.msg_controllen)>(h.controllen);
        }
        m.msg_flags           = static_cast<int>(h.flags);
        const uint32_t stored = transferred - ASYNC_IO_POOL_DATAGRAM_OVERHEAD;
        detail::socket_datagram_receive_finish(
            m, address, stored, h.payloadlen > stored, &out);
        return b + ASYNC_IO_POOL_DATAGRAM_OVERHEAD;
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
