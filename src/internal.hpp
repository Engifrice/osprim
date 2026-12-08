/*****************************************************************/ /**
 * @file   internal.hpp
 * @brief  Internal: state and helpers shared by the library sources.
 *
 * Not installed. The tests include it to exercise the tracking registry
 * directly.
 *********************************************************************/
#ifndef OSPRIM_SRC_INTERNAL_HPP
#define OSPRIM_SRC_INTERNAL_HPP

#include "platform.hpp"

#include <osprim/async_io.hpp>
#include <osprim/base.hpp>
#include <osprim/clock.hpp>
#include <osprim/dynlib.hpp>
#include <osprim/file.hpp>
#include <osprim/known_dir.hpp>
#include <osprim/net.hpp>
#include <osprim/path.hpp>
#include <osprim/power.hpp>
#include <osprim/region.hpp>
#include <osprim/rio.hpp>
#include <osprim/socket.hpp>
#include <osprim/socket_ready.hpp>
#include <osprim/thread.hpp>
#include <osprim/topology.hpp>
#include <osprim/wait.hpp>

#include <stddef.h>
#include <stdint.h>

#include <new>
#include <source_location>

#if OSPRIM_ARCH_X86_64
  #if defined(_MSC_VER)
    #include <intrin.h>
  #else
    #include <x86intrin.h>
  #endif
#elif OSPRIM_ARCH_ARM64 && defined(_MSC_VER)
  #include <intrin.h>
#endif

namespace osprim
{
  inline namespace v0_1
  {
    namespace detail
    {
      /*****************************/
      /* LIBRARY STATE             */
      /*****************************/

      /// @brief True between initialize() and deinitialize().
      bool is_initialized() noexcept;

      /// @brief The certificate verifier given to initialize() (null: none).
      certificate_verify_fn certificate_verifier(void** user) noexcept;

      /// @brief Allocates through the hooks given to initialize().
      /// @return null on failure
      void* allocate(size_t size, size_t align) noexcept;
      /// @brief Frees memory returned by allocate() with the same size and alignment.
      void deallocate(void* ptr, size_t size, size_t align) noexcept;

      /// @brief Sends a diagnostic to the callback given to initialize(), if any.
      void report(const diagnostic& d) noexcept;

      /// @brief A process-unique non-zero id, for handles whose native
      /// value is not unique (or absent) and must still be tracked.
      uint64_t next_handle_id() noexcept;

      /*****************************/
      /* HANDLE TRACKING           */
      /*****************************/

      // Every module that creates handles calls track_open() after a
      // successful creation and track_close() before releasing the handle.
      // A handle is identified by its type name and native value. These are
      // no-ops when tracking is not compiled in or disabled at runtime.

      /// @brief What a module records with a handle for its Debug checks
      /// (meaning chosen by the module).
      struct track_meta
      {
        uint64_t words[5];
      };

      /// @brief Selects handles in track_find().
      using track_match_fn =
          bool (*)(const track_meta& meta, const void* ctx) noexcept;

#if OSPRIM_TRACKING
      /// @brief Records an open handle, with optional metadata.
      void track_open(
          const char* type, uint64_t native, std::source_location loc,
          const track_meta* meta = nullptr) noexcept;
      /// @brief Forgets a handle (one reference of a shared one), reporting
      /// DIAGNOSTIC_HANDLE_MISUSE if it is not open.
      void track_close(
          const char* type, uint64_t native, std::source_location loc) noexcept;
      /// @brief Records one more reference to a handle the OS shares between
      /// opens (dynamic libraries): opening it again is not misuse.
      void track_open_shared(
          const char* type, uint64_t native, std::source_location loc) noexcept;
      /// @brief Number of handles currently recorded.
      size_t tracked_count() noexcept;
      /// @brief The metadata of a recorded handle.
      /// @return false if not recorded (or tracking is off)
      bool track_get(const char* type, uint64_t native, track_meta* out) noexcept;
      /// @brief Replaces the metadata of a recorded handle.
      /// @return false if not recorded (or tracking is off)
      bool track_set_meta(
          const char* type, uint64_t native, const track_meta& meta) noexcept;
      /// @brief The first recorded handle of `type` that `match` accepts
      /// (called under the registry lock: it must not call osprim).
      /// @return false if none
      bool track_find(
          const char* type, track_match_fn match, const void* ctx, uint64_t* native,
          std::source_location* created_at) noexcept;
#else
      inline void track_open(
          const char*, uint64_t, std::source_location,
          const track_meta* = nullptr) noexcept
      {
      }
      inline void track_close(const char*, uint64_t, std::source_location) noexcept
      {
      }
      inline void track_open_shared(
          const char*, uint64_t, std::source_location) noexcept
      {
      }
      inline size_t tracked_count() noexcept
      {
        return 0;
      }
      inline bool track_get(const char*, uint64_t, track_meta*) noexcept
      {
        return false;
      }
      inline bool track_set_meta(const char*, uint64_t, const track_meta&) noexcept
      {
        return false;
      }
      inline bool track_find(
          const char*, track_match_fn, const void*, uint64_t*,
          std::source_location*) noexcept
      {
        return false;
      }
#endif

      /*****************************/
      /* CLOCKS                    */
      /*****************************/

      /// @brief Clock state, written by clock_initialize() only.
      struct clock_state
      {
        /// @brief ticks_to_ns(t) = (t * ticks_mult) >> ticks_shift (128-bit product)
        uint64_t ticks_mult;
        uint32_t ticks_shift;
        uint64_t ticks_frequency_hz;
        /// @brief clock_resolution_ns(), indexed by clock_id
        int64_t resolution_ns[4];
        tick_source ticks_source;
        bool ticks_frequency_exact;
#if OSPRIM_OS_APPLE
        /// @brief mach_timebase_info: ns = ticks * numer / denom
        uint32_t mach_numer;
        uint32_t mach_denom;
#endif
      };

      extern clock_state g_clock;

      /// @brief Fixed-point factor converting ticks to nanoseconds.
      struct ticks_conversion
      {
        uint64_t mult;
        uint32_t shift;
      };

      /// @brief The factor for a counter running at `hz`: mult is
      /// ceil(1e9 * 2^shift / hz), with shift as large as possible (<= 63).
      /// Rounding up makes the conversion exact (equal to
      /// floor(t * 1e9 / hz)) for every t below 2^shift / (hz / gcd(hz, 1e9)):
      /// decades for every real counter (127 years at 24 MHz, 39 at
      /// 19.2 MHz, 97 at 3 GHz). Beyond, it is a few nanoseconds too large at most.
      /// @pre hz != 0
      ticks_conversion make_ticks_conversion(uint64_t hz) noexcept;

      /// @brief Fills g_clock: platform clocks, then the tick counter.
      status<initialize_result> clock_initialize() noexcept;

      // Implemented by the platform source (clock_linux.cpp, ...):

      /// @brief Platform setup: resolutions of the awake, continuous and wall
      /// clocks, plus anything awake_now() needs.
      status<initialize_result> platform_clock_initialize() noexcept;
      /// @brief Sleeps for about `ns` nanoseconds (used for calibration only).
      void platform_sleep_ns(int64_t ns) noexcept;

      /*****************************/
      /* RAW TICK COUNTER          */
      /*****************************/

#if OSPRIM_ARCH_ARM64 && defined(_MSC_VER)
  // Values of ARM64_SYSREG() from winnt.h, without including windows.h
  #define OSPRIM_ARM64_SYSREG(op0, op1, crn, crm, op2)               \
    ((((op0) & 1) << 14) | (((op1) & 7) << 11) | (((crn) & 15) << 7) \
     | (((crm) & 15) << 3) | ((op2) & 7))
  #define OSPRIM_ARM64_CNTVCT_EL0 OSPRIM_ARM64_SYSREG(3, 3, 14, 0, 2)
  #define OSPRIM_ARM64_CNTFRQ_EL0 OSPRIM_ARM64_SYSREG(3, 3, 14, 0, 0)
#endif

      /// @brief Reads the hardware counter (TSC or CNTVCT_EL0), no fence.
      inline uint64_t read_hardware_ticks() noexcept
      {
#if OSPRIM_ARCH_X86_64
        return __rdtsc();
#elif defined(_MSC_VER)
        return static_cast<uint64_t>(_ReadStatusReg(OSPRIM_ARM64_CNTVCT_EL0));
#else
        uint64_t v;
        __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
        return v;
#endif
      }

#if OSPRIM_OS_APPLE
      /// @brief Mach ticks reaching at least `ns` awake nanoseconds (ns >= 0).
      /// @return false if not representable (centuries away)
      bool awake_ns_to_mach_ceil(int64_t ns, uint64_t* ticks) noexcept;
#endif

      /*****************************/
      /* THREADS                   */
      /*****************************/

      /// @brief Body of every thread, called by the native trampoline:
      /// publishes the id and the states, runs the entry function.
      void run_thread(thread_context* ctx) noexcept;

      // Implemented by the platform source (thread_posix.cpp, ...):

      /// @brief Starts a native thread running run_thread(&ctx), sets ctx.native.
      status<thread_create_result> platform_thread_create(
          thread_context& ctx, size_t stack_size) noexcept;
      /// @brief Releases a thread whose state is EXITED. Must wait for the
      /// thread to terminate (not only for the state): thread_join()
      /// promises that the on_exit hook, which runs after EXITED, has
      /// returned.
      void platform_thread_join(uint64_t native) noexcept;
      /// @brief Releases a thread that may still run.
      void platform_thread_detach(uint64_t native) noexcept;

#if OSPRIM_OS_APPLE
      /// @brief Lends the calling thread's QoS class to the thread `native`
      /// while the caller waits for it (a QoS override, if the caller's
      /// class is higher). The wait on the state word names no owner, so
      /// without it a BACKGROUND thread can starve under load while a
      /// higher class waits for it.
      /// @return A token for platform_thread_unboost(), 0 if nothing was done
      uint64_t platform_thread_boost(uint64_t native) noexcept;
      /// @brief Ends what platform_thread_boost() started (0: nothing).
      /// Called before the thread is released.
      void platform_thread_unboost(uint64_t token) noexcept;
#else
      // Linux and Windows bound the starvation of low-priority threads (a
      // proportional share; the 4 s anti-starvation boost): nothing to lend
      inline uint64_t platform_thread_boost(uint64_t) noexcept
      {
        return 0;
      }
      inline void platform_thread_unboost(uint64_t) noexcept
      {
      }
#endif

      /*****************************/
      /* POWER                     */
      /*****************************/

      /// @brief Set by power_initialize(), constant until deinitialize().
      extern power_features g_power_features;

      /// @brief Detects the supported goals (never fails: unsupported is false).
      void power_initialize() noexcept;
      /// @brief Releases what power_initialize() acquired.
      void power_deinitialize() noexcept;

      // Implemented by the platform source (power_windows.cpp, ...):

      void platform_power_initialize(power_features* out) noexcept;
      void platform_power_deinitialize() noexcept;
      status<timer_resolution_result> platform_timer_resolution_begin(
          int64_t period_ns, uint32_t* period_ms) noexcept;
      void platform_timer_resolution_end(uint32_t period_ms) noexcept;
      /// @param reason UTF-8, at most ACTIVITY_REASON_MAX bytes
      status<activity_result> platform_activity_begin(
          const activity_desc& desc, uint64_t* native,
          activity_desc* granted) noexcept;
      void platform_activity_end(
          uint64_t native, const activity_desc& granted) noexcept;
      /// @param tids `count` thread ids, count in [1, PERF_SESSION_MAX_THREADS]
      status<perf_session_result> platform_perf_session_create(
          const uint64_t* tids, size_t count, int64_t target_ns,
          uint64_t* native) noexcept;
      status<perf_session_result> platform_perf_session_set_target(
          uint64_t native, int64_t target_ns) noexcept;
      status<perf_session_result> platform_perf_session_report(
          uint64_t native, int64_t actual_ns) noexcept;
      void platform_perf_session_close(uint64_t native) noexcept;
      status<thermal_result> platform_thermal_level(thermal_level* out) noexcept;
      status<thermal_result> platform_thermal_watch_begin(
          std::atomic<wait_word_t>& counter, uint64_t* native,
          int32_t* token) noexcept;
      void platform_thermal_watch_end(uint64_t native, int32_t token) noexcept;
      status<thermal_result> platform_thermal_headroom(
          int64_t forecast_ns, float* out) noexcept;

      /*****************************/
      /* TOPOLOGY                  */
      /*****************************/

      /// @brief One logical CPU as a platform source describes it. Keys only
      /// need to be equal for equal things: dense indices are derived later.
      struct cpu_record
      {
        uint64_t id;
        uint64_t core_key;
        uint64_t package_key;
        uint64_t llc_key;
        uint64_t node_key;
        /// @brief Higher is faster; equal ranks are one class
        uint64_t rank;
        /// @brief Free for the platform source (Windows: group << 8 | index)
        uint64_t location;
        bool available;
      };

      /// @brief Working storage of topology_query() and of the affinity
      /// functions, used under topology_lock (the library does not allocate).
      struct topology_scratch
      {
        cpu_record records[TOPOLOGY_MAX_CPUS];
        uint8_t classes[TOPOLOGY_MAX_CPUS];
        uint32_t dense[TOPOLOGY_MAX_CPUS];
      };

      extern topology_scratch g_topology_scratch;

      /// @brief Guards g_topology_scratch and the platform scratch buffers.
      struct topology_lock
      {
        topology_lock() noexcept;
        ~topology_lock();
        topology_lock(const topology_lock&)            = delete;
        topology_lock& operator=(const topology_lock&) = delete;
      };

      /// @brief Sorts records by id, assigns classes (distinct ranks, highest
      /// first, beyond MAX_CORE_CLASSES merged into the last), fills the
      /// summary counts and writes the caller's entries with dense indices.
      /// The caches of `out->classes` are left to the caller.
      /// @param multi_source Source when there are several classes
      /// @param first_of_class Receives the index of one record per class
      void finish_topology(
          cpu_record* records, uint8_t* classes, size_t n,
          core_class_source multi_source, topology_summary* out, cpu_desc* cpus,
          size_t capacity, size_t first_of_class[MAX_CORE_CLASSES]) noexcept;

      /// @brief Saves what set_current_thread_allowed_cpus() gives back for an
      /// empty list (Linux, Android: the calling thread's CPUs).
      void topology_initialize() noexcept;

      // Implemented by the platform source (topology_linux.cpp, ...):

      status<cpu_budget_result> platform_cpu_budget(cpu_budget* out) noexcept;
      status<topology_result> platform_topology_query(
          topology_summary* out, cpu_desc* cpus, size_t capacity,
          size_t* count) noexcept;
      status<thread_affinity_result> platform_preferred_cpus(
          const uint64_t* ids, size_t count) noexcept;
      status<thread_affinity_result> platform_allowed_cpus(
          const uint64_t* ids, size_t count) noexcept;
      void platform_topology_initialize() noexcept;

#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID
      /// @brief A set of CPU numbers (as the kernel's cpu_set_t, larger).
      struct cpu_bits
      {
        uint64_t words[TOPOLOGY_MAX_CPUS / 64];

        void set(size_t cpu) noexcept
        {
          words[cpu / 64] |= uint64_t{1} << (cpu % 64);
        }
        bool test(size_t cpu) const noexcept
        {
          return cpu < TOPOLOGY_MAX_CPUS
                 && ((words[cpu / 64] >> (cpu % 64)) & 1u) != 0;
        }
        size_t count() const noexcept;
      };

      /// @brief The topology under `root` (empty: the real one; tests pass a
      /// directory holding a fake sys/ tree), with `allowed` as the CPUs a new
      /// thread may use.
      status<topology_result> linux_topology(
          const char* root, const cpu_bits& allowed, topology_summary* out,
          cpu_desc* cpus, size_t capacity, size_t* count) noexcept;

      /// @brief The tightest cgroup CPU quota of this process, read from
      /// `root`/proc/self/cgroup and `root`/sys/fs/cgroup (empty: the real ones).
      void linux_cgroup_quota(
          const char* root, uint32_t* millicpus, int64_t* period_ns) noexcept;
#endif

#if OSPRIM_OS_WINDOWS
      /// @brief Records from a GetSystemCpuSetInformation buffer, with the
      /// process's allowed groups and primary-group mask (`primary_mask` 0:
      /// every CPU of the allowed groups). Exposed for tests.
      size_t windows_parse_cpu_sets(
          const void* buffer, size_t size, const uint16_t* allowed_groups,
          size_t group_count, uint16_t primary_group, uint64_t primary_mask,
          cpu_record* records, size_t capacity) noexcept;
#endif

      /*****************************/
      /* FILES AND REGIONS         */
      /*****************************/

      /// @brief Tracking type names.
      inline constexpr const char* FILE_TRACK_TYPE   = "file";
      inline constexpr const char* REGION_TRACK_TYPE = "region";

      /// @brief The native handle as a tracking key.
      inline uint64_t file_key(native_file_t native) noexcept
      {
#if OSPRIM_OS_WINDOWS
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(native));
#else
        return static_cast<uint64_t>(static_cast<int64_t>(native));
#endif
      }

      /// @brief True if `p[0, size)` is UTF-8 without NUL, overlong forms,
      /// surrogates or code points above U+10FFFF.
      bool utf8_valid(const char* p, size_t size) noexcept;

      /// @brief Caches the page size and the mapping granularity.
      void file_initialize() noexcept;
      /// @brief Releases what the file backend holds (Windows: the events).
      void file_deinitialize() noexcept;

      // Implemented by the platform source (file_posix.cpp, file_windows.cpp).
      // Arguments are validated by file.cpp.

      void platform_file_initialize(size_t* page_size, size_t* granularity) noexcept;
      void platform_file_deinitialize() noexcept;
      /// @param path Valid UTF-8 without NUL, at most MAX_PATH_BYTES bytes
      status<file_open_result> platform_file_open(
          const char* path, size_t size, const file_open_desc& desc,
          native_file_t* out) noexcept;
      void platform_file_close(native_file_t native) noexcept;
      /// @param unbuffered null: no detection wanted
      status<file_adopt_result> platform_file_adopt(
          native_file_t native, bool* unbuffered) noexcept;
      status<file_read_result> platform_file_read(
          native_file_t native, uint64_t offset, void* buffer, size_t size,
          size_t* transferred) noexcept;
      status<file_write_result> platform_file_write(
          native_file_t native, uint64_t offset, const void* buffer, size_t size,
          size_t* transferred) noexcept;
      status<file_flush_result> platform_file_flush(native_file_t native) noexcept;
      status<file_info_result> platform_file_info(
          native_file_t native, file_info* out) noexcept;
      status<file_set_size_result> platform_file_set_size(
          native_file_t native, uint64_t size, file_size_mode mode) noexcept;
      status<file_alignment_result> platform_file_alignment(
          native_file_t native, file_alignment* out) noexcept;
      /// @brief Whether [offset, offset + size) has unreserved space (Debug check).
      /// @return false if it could not be determined (no report)
      bool platform_file_has_hole(
          native_file_t native, uint64_t offset, size_t size) noexcept;

      /// @brief Maps `length` bytes from `aligned_offset` (a multiple of the
      /// granularity), after checking that `end` is within the file.
      status<region_map_result> platform_region_map(
          native_file_t native, uint64_t aligned_offset, size_t length, uint64_t end,
          region_access access, void** base) noexcept;
      void platform_region_unmap(void* base, size_t length) noexcept;
      /// @param address Page-aligned
      status<region_flush_result> platform_region_flush(
          void* address, size_t length) noexcept;

      /// @brief The page size (region_flush alignment).
      size_t page_size() noexcept;

#if OSPRIM_OS_WINDOWS
      /// @brief Number of events in the I/O event pool. Calls beyond it
      /// create a temporary event each.
      inline constexpr size_t FILE_EVENT_POOL_SIZE = 64;

      /// @brief An event for one blocking I/O call.
      struct file_event
      {
        void* handle;
        /// @brief Pool slot, or UINT32_MAX for a temporary event
        uint32_t slot;
      };

      /// @brief Takes an event from the pool, or creates a temporary one.
      /// @return handle null on failure (GetLastError() set)
      file_event file_event_acquire() noexcept;
      /// @brief Returns a pooled event, or closes a temporary one.
      void file_event_release(file_event e) noexcept;

      /// @brief Converts a validated UTF-8 path to the \\?\ form CreateFileW
      /// gets (exposed for tests). `out` holds `capacity` UTF-16 units.
      status<file_open_result> windows_file_path(
          const char* path, size_t size, wchar_t* out, size_t capacity,
          bool* verbatim) noexcept;
#endif

      /*****************************/
      /* PATHS                     */
      /*****************************/

      inline constexpr const char* DIR_TRACK_TYPE = "dir";

      /// @brief The native directory handle as a tracking key.
      inline uint64_t dir_key(native_dir_t native) noexcept
      {
#if OSPRIM_OS_WINDOWS
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(native));
#else
        return static_cast<uint64_t>(static_cast<int64_t>(native));
#endif
      }

      /// @brief A name checked by path.cpp: either an absolute path as the
      /// caller gave it (`absolute`, `dir` is NO_DIRECTORY), or a relative
      /// name normalized to components joined by '/', without "." or empty
      /// components and without ".." (`size` 0: the directory itself).
      /// Always terminated.
      struct path_ref
      {
        native_dir_t dir;
        const char* name;
        size_t size;
        bool absolute;
      };

#if !OSPRIM_OS_WINDOWS
      /// @brief open(2) flags for a file_open_desc (POSIX).
      int posix_file_flags(const file_open_desc& desc) noexcept;
      /// @brief Maps an open(2) errno (POSIX).
      status<file_open_result> posix_open_error(int e, bool unbuffered) noexcept;
      /// @brief Checks the type and applies the hints of a just-opened file
      /// (POSIX); closes `fd` on failure.
      status<file_open_result> posix_file_finish(
          int fd, const file_open_desc& desc, native_file_t* out) noexcept;
#endif

      /// @brief Records a file opened with `desc` (file.cpp).
      void file_track_open(
          native_file_t native, const file_open_desc& desc,
          std::source_location loc) noexcept;

      /// @brief Index of the tracking word holding the async I/O queue a
      /// file is attached to (0: none).
      inline constexpr size_t FILE_META_QUEUE = 4;

#if OSPRIM_TRACKING
      /// @brief Checks access and unbuffered alignment of one read or write
      /// against the tracked metadata of `h` (file.cpp).
      void file_check_io(
          file_handle h, uint64_t offset, const void* buffer, size_t size,
          bool write) noexcept;
#endif

      /// @brief Copies `n` bytes into a caller buffer if they fit; `*needed` = n.
      bool copy_out(
          const char* src, size_t n, char* buffer, size_t capacity,
          size_t* needed) noexcept;

#if OSPRIM_OS_WINDOWS
      /// @brief A name component a relative NT open would accept but Win32
      /// tools cannot handle (device names, trailing dot or space, < > : " | ? *).
      bool windows_component_refused(const char* c, size_t n) noexcept;
#endif

      // Implemented by the platform source (path_posix.cpp, path_windows.cpp)

      status<dir_open_result> platform_dir_open(
          const path_ref& p, path_resolve resolve, native_dir_t* out) noexcept;
      void platform_dir_close(native_dir_t d) noexcept;
      status<dir_adopt_result> platform_dir_adopt(native_dir_t d) noexcept;
      /// @param p Never the directory itself
      status<file_open_result> platform_file_open_at(
          const path_ref& p, path_resolve resolve, const file_open_desc& desc,
          native_file_t* out) noexcept;
      status<path_info_result> platform_path_info(
          const path_ref& p, path_resolve resolve, path_info* out) noexcept;
      /// @param p Never the directory itself
      status<dir_create_result> platform_dir_create(
          const path_ref& p, path_resolve resolve, native_dir_t* out) noexcept;
      /// @param p Never the directory itself
      status<path_remove_result> platform_path_remove(
          const path_ref& p, path_resolve resolve, path_kind kind) noexcept;
      /// @param from, to Never a directory itself
      status<path_rename_result> platform_path_rename(
          const path_ref& from, const path_ref& to,
          const path_rename_desc& desc) noexcept;
      /// @param p Never the directory itself
      status<path_read_link_result> platform_path_read_link(
          const path_ref& p, path_resolve resolve, char* buffer, size_t capacity,
          size_t* needed, link_info* info) noexcept;
      status<dir_list_result> platform_dir_list_begin(
          native_dir_t d, dir_reader& r) noexcept;
      status<dir_list_result> platform_dir_list_next(
          native_dir_t d, dir_reader& r, dir_entry* out) noexcept;
      /// @param native A file or directory handle (the same native type)
      status<path_canonical_result> platform_canonical(
          native_file_t native, char* buffer, size_t capacity,
          size_t* needed) noexcept;
      status<current_directory_get_result> platform_current_directory_get(
          char* buffer, size_t capacity, size_t* needed) noexcept;
      /// @param path Absolute, terminated
      status<current_directory_set_result> platform_current_directory_set(
          const char* path, size_t size) noexcept;

#if OSPRIM_OS_WINDOWS
      /// @brief A Win32 path (plain or \\?\) as osprim reports paths: UTF-8,
      /// the plain form when it is valid, no trailing separator except at a
      /// root. `out` holds MAX_PATH_BYTES + 1 bytes and is terminated.
      /// @return 0, ERROR_FILENAME_EXCED_RANGE above MAX_PATH_BYTES, or the
      /// conversion error
      uint32_t windows_report_path(
          const wchar_t* w, size_t units, char* out, size_t* size) noexcept;
#endif

      /*****************************/
      /* KNOWN DIRECTORIES         */
      /*****************************/

      /// @brief One purpose's entry in the table filled by initialize().
      struct known_dir_slot
      {
        /// @brief Terminated, valid when `set`
        char path[MAX_PATH_BYTES + 1];
        size_t size;
        /// @brief The path is known: overridden, or taken from the snapshot
        bool set;
        /// @brief Given (or, Android, derived from an overridden DATA)
        bool overridden;
        /// @brief When not `set`: KNOWN_DIR_GET_OK to resolve at each call,
        /// otherwise the answer (UNSUPPORTED, NOT_CONFIGURED, PATH_TOO_LONG)
        known_dir_get_result error;
        /// @brief The OS error behind `error`, if any
        native_error_kind native_kind;
        int32_t native_code;
      };

      /// @brief The table, written by initialize() only (read from any
      /// thread afterwards).
      struct known_dir_table
      {
        known_dir_slot slots[KNOWN_DIR_COUNT];
        /// @brief KNOWN_DIR_FLAG_*
        uint32_t flags;
      };

      /// @brief The process runs in a per-application sandbox (Flatpak, Snap,
      /// the macOS App Sandbox; always on iOS).
      inline constexpr uint32_t KNOWN_DIR_FLAG_SANDBOXED = 1;

      extern known_dir_table g_known_dirs;

      /// @brief Checks and copies the overrides, then lets the platform
      /// take its snapshot. On failure the table is left empty.
      status<initialize_result> known_dir_initialize(const init_desc& desc) noexcept;
      void known_dir_deinitialize() noexcept;

      /// @brief Sets a slot to `n` bytes of `p`. PATH_TOO_LONG above
      /// MAX_PATH_BYTES.
      void known_dir_set(known_dir_slot& s, const char* p, size_t n) noexcept;
      /// @brief Sets a slot to `n` bytes of `p` followed by `suffix`.
      void known_dir_join(
          known_dir_slot& s, const char* p, size_t n, const char* suffix) noexcept;

      /// @brief What platform_known_dir_mkdir() did.
      enum class mkdir_outcome : uint8_t
      {
        CREATED,
        EXISTS, ///< An entry has this name (a directory or not)
        PARENT_MISSING,
        FAILED, ///< See the error
      };

      // Implemented by the platform source (known_dir_posix.cpp,
      // known_dir_windows.cpp)

      /// @brief Checks and normalizes an override (non-empty, UTF-8, at
      /// most MAX_PATH_BYTES) into `out` (MAX_PATH_BYTES + 1 bytes).
      /// @return false if it is not a valid absolute path
      bool platform_known_dir_normalize(
          const char* path, size_t size, char* out, size_t* out_size) noexcept;
      /// @brief Fills the slots that come from the snapshot (those not
      /// overridden) and the flags.
      void platform_known_dir_initialize(known_dir_table& t) noexcept;
      void platform_known_dir_deinitialize() noexcept;
      /// @brief The path of a purpose the table leaves to each call. `out`
      /// holds MAX_PATH_BYTES + 1 bytes, terminated on success.
      status<known_dir_get_result> platform_known_dir_resolve(
          known_dir which, char* out, size_t* size) noexcept;
      /// @brief app_private, backed_up and may_be_purged of a purpose
      /// resolved by the platform.
      void platform_known_dir_traits(
          known_dir which, uint32_t flags, known_dir_info* info) noexcept;
      /// @brief Whether two reported paths are the same text (Windows:
      /// ignoring case).
      bool platform_known_dir_same(
          const char* a, size_t an, const char* b, size_t bn) noexcept;
      /// @brief Creates one directory (POSIX: mode 0700).
      /// @param path Absolute, terminated
      mkdir_outcome platform_known_dir_mkdir(
          const char* path, size_t size,
          status<known_dir_open_result>* error) noexcept;
      status<dir_set_backup_excluded_result> platform_dir_set_backup_excluded(
          native_dir_t d, bool excluded) noexcept;

      /*****************************/
      /* DYNAMIC LIBRARIES         */
      /*****************************/

      inline constexpr const char* DYNLIB_TRACK_TYPE = "dynlib";

      // Implemented by the platform source (dynlib_posix.cpp, dynlib_windows.cpp)

      /// @param name Validated by dynlib.cpp, terminated: an absolute path
      /// (PATH) or a bare name (SYSTEM)
      status<dynlib_open_result> platform_dynlib_open(
          const char* name, size_t size, const dynlib_open_desc& desc,
          native_dynlib_t* out, size_t* message_size) noexcept;
      void platform_dynlib_close(native_dynlib_t lib) noexcept;
      /// @param name Terminated
      void* platform_dynlib_symbol(native_dynlib_t lib, const char* name) noexcept;
      /// @param address Not null
      /// @param out MAX_PATH_BYTES + 1 bytes; written on OK and IN_ARCHIVE
      status<dynlib_path_result> platform_dynlib_path_of(
          const void* address, char* out, size_t* size) noexcept;

      /*****************************/
      /* ASYNC I/O                 */
      /*****************************/

      inline constexpr const char* ASYNC_IO_QUEUE_TRACK_TYPE = "async_io_queue";

      /// @brief The backend state stored in a queue's native bytes.
      template<class T>
      T* async_io_state(async_io_queue& q) noexcept
      {
        static_assert(sizeof(T) <= ASYNC_IO_QUEUE_NATIVE_SIZE);
        static_assert(alignof(T) <= 8);
        return std::launder(reinterpret_cast<T*>(q.native));
      }

      /// @brief The operation header whose native bytes start at `native`.
      inline async_io_op_header* async_io_op_from_native(void* native) noexcept
      {
        return reinterpret_cast<async_io_op_header*>(
            static_cast<unsigned char*>(native)
            - offsetof(async_io_op_header, native));
      }

      /// @brief The operation struct `T` an operation header starts.
      /// @pre `op.kind` names `T`
      template<class T>
      T& async_io_op_as(async_io_op_header& op) noexcept
      {
        static_assert(offsetof(T, header) == 0);
        return *reinterpret_cast<T*>(&op);
      }

      /// @brief The file operation an operation header starts.
      /// @pre `op.kind` is ASYNC_IO_OP_READ or ASYNC_IO_OP_WRITE
      inline async_io_file_op& async_io_file_op_of(async_io_op_header& op) noexcept
      {
        return async_io_op_as<async_io_file_op>(op);
      }

      /// @brief Whether `kind` is a socket operation.
      inline bool async_io_is_socket_kind(async_io_op_kind kind) noexcept
      {
        return kind != async_io_op_kind::ASYNC_IO_OP_READ
               && kind != async_io_op_kind::ASYNC_IO_OP_WRITE;
      }

      /// @brief The socket of a socket operation (the listener of an
      /// accept): every socket struct holds it right after its header.
      /// @pre async_io_is_socket_kind(op.kind)
      inline socket_handle async_io_socket_of(async_io_op_header& op) noexcept
      {
        static_assert(
            offsetof(async_io_stream_send_op, socket)
                == offsetof(async_io_stream_receive_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_datagram_send_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_datagram_receive_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_connect_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_accept_op, listener)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_pool_stream_receive_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_pool_datagram_receive_op, socket)
            && offsetof(async_io_stream_send_op, socket)
                   == offsetof(async_io_readable_op, socket));
        return async_io_op_as<async_io_stream_send_op>(op).socket;
      }

      /// @brief Bytes at the start of an accept's native area holding the
      /// location of its submission (for tracking the accepted socket);
      /// the backends use the rest. MSVC's source_location holds the
      /// line, column and two pointers; libstdc++ and libc++ one pointer.
      inline constexpr size_t ASYNC_IO_ACCEPT_LOC_SIZE = 24;
      static_assert(sizeof(std::source_location) <= ASYNC_IO_ACCEPT_LOC_SIZE);
      static_assert(alignof(std::source_location) <= 8);

      /// @brief Where an accept's submission location is kept.
      inline std::source_location* async_io_accept_loc(
          async_io_accept_op& op) noexcept
      {
        return std::launder(reinterpret_cast<std::source_location*>(op.native));
      }

      /// @brief The result of an operation osprim refuses before any system
      /// call (WRONG_FAMILY), else ASYNC_IO_OK.
      inline async_io_result async_io_rejection(async_io_op_header& op) noexcept;

      /// @brief Whether `kind` takes its buffers from a pool.
      inline bool async_io_is_pool_kind(async_io_op_kind kind) noexcept
      {
        return kind == async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM_POOL
               || kind == async_io_op_kind::ASYNC_IO_OP_RECEIVE_DATAGRAM_POOL;
      }

      /// @brief The pool of a pooled receive.
      /// @pre async_io_is_pool_kind(op.kind)
      inline async_io_pool* async_io_pool_of(async_io_op_header& op) noexcept
      {
        if (op.kind == async_io_op_kind::ASYNC_IO_OP_RECEIVE_STREAM_POOL)
          return async_io_op_as<async_io_pool_stream_receive_op>(op).pool;
        return async_io_op_as<async_io_pool_datagram_receive_op>(op).pool;
      }

      /// @brief A pool is tracked under its address (it must not move).
      inline constexpr const char* ASYNC_IO_POOL_TRACK_TYPE = "async_io_pool";
      inline uint64_t async_io_pool_key(const async_io_pool& pool) noexcept
      {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&pool));
      }
      /// @brief Index of the tracking words of a pool: its queue's id, and
      /// its operations in flight.
      inline constexpr size_t POOL_META_QUEUE     = 0;
      inline constexpr size_t POOL_META_IN_FLIGHT = 1;
      /// @brief Index of the tracking word of a queue counting its pools.
      inline constexpr size_t QUEUE_META_POOLS = 0;

#if OSPRIM_OS_WINDOWS || OSPRIM_OS_LINUX
      // Implemented by the platform source (async_io_windows.cpp,
      // async_io_linux.cpp). Arguments are validated by async_io.cpp.

      /// @param id The queue's tracking key, kept in its state
      status<async_io_queue_create_result> platform_async_io_create(
          uint32_t capacity, uint64_t id, async_io_queue& q) noexcept;
      void platform_async_io_destroy(async_io_queue& q) noexcept;
      /// @brief The id given to platform_async_io_create().
      uint64_t platform_async_io_id(async_io_queue& q) noexcept;
      /// @brief Operations submitted and not yet returned by a wait.
      uint32_t platform_async_io_in_flight(async_io_queue& q) noexcept;
      status<async_io_attach_result> platform_async_io_attach(
          async_io_queue& q, native_file_t file) noexcept;
      status<async_io_attach_result> platform_async_io_attach_socket(
          async_io_queue& q, socket_handle socket) noexcept;
      status<async_io_submit_result> platform_async_io_submit(
          async_io_queue& q, async_io_op_header* const* ops, size_t count,
          size_t* submitted) noexcept;
      status<async_io_wait_result> platform_async_io_wait(
          async_io_queue& q, async_io_completion* out, size_t capacity,
          size_t min_count, awake_instant deadline, size_t* count) noexcept;
      void platform_async_io_cancel(
          async_io_queue& q, async_io_op_header& op) noexcept;
      void platform_async_io_wake(async_io_queue& q) noexcept;
#endif

#if OSPRIM_OS_LINUX
      // Buffer pools: implemented by async_io_linux.cpp only (no other
      // platform has them). Arguments are validated by async_io.cpp.

      status<async_io_pool_create_result> platform_async_io_pool_create(
          async_io_queue& q, const async_io_pool_desc& desc,
          async_io_pool& out) noexcept;
      void platform_async_io_pool_destroy(async_io_pool& pool) noexcept;
      void platform_async_io_pool_provide(
          async_io_pool& pool, const async_io_pool_buffer* buffers,
          size_t count) noexcept;
      const void* platform_async_io_pool_datagram(
          const void* buffer, uint32_t transferred, datagram_receive& out) noexcept;
#endif

      /*****************************/
      /* SOCKETS                   */
      /*****************************/

      inline constexpr const char* SOCKET_TRACK_TYPE = "socket";

      /// @brief The native socket as a tracking key.
      inline uint64_t socket_key(native_socket_t native) noexcept
      {
#if OSPRIM_OS_WINDOWS
        return static_cast<uint64_t>(native);
#else
        return static_cast<uint64_t>(static_cast<int64_t>(native));
#endif
      }

      /// @brief True if `a` is IPv4-mapped (::ffff:a.b.c.d).
      inline bool ip_is_v4_mapped(const uint8_t (&a)[16]) noexcept
      {
        for (size_t i = 0; i < 10; ++i)
          if (a[i] != 0)
            return false;
        return a[10] == 0xff && a[11] == 0xff;
      }

      /// @brief Whether `ep` suits a socket of family `f`.
      inline bool ip_fits_family(const ip_endpoint& ep, socket_family f) noexcept
      {
        switch (f)
        {
        case socket_family::SOCKET_FAMILY_IPV4_ONLY:
          return ip_is_v4_mapped(ep.address);
        case socket_family::SOCKET_FAMILY_IPV6_ONLY:
          return !ip_is_v4_mapped(ep.address);
        default:
          return true;
        }
      }

      /// @brief True if `a` is :: or ::ffff:0.0.0.0 (no address chosen).
      inline bool ip_is_unspecified(const uint8_t (&a)[16]) noexcept
      {
        for (size_t i = 0; i < 16; ++i)
          if (a[i] != 0 && !(i >= 10 && i < 12 && a[i] == 0xff))
            return false;
        return a[10] == a[11] && (a[10] == 0 || a[10] == 0xff);
      }

      /// @brief Whether `a` is a multicast address (224.0.0.0/4 IPv4-mapped,
      /// or ff00::/8).
      inline bool ip_is_multicast(const uint8_t (&a)[16]) noexcept
      {
        if (ip_is_v4_mapped(a))
          return (a[12] & 0xf0) == 0xe0;
        return a[0] == 0xff;
      }

      /// @brief Whether `ep` is all zero: "the connected peer" as a
      /// datagram_send destination.
      inline bool endpoint_is_connected_peer(const ip_endpoint& ep) noexcept
      {
        for (const uint8_t b : ep.address)
          if (b != 0)
            return false;
        return ep.port == 0 && ep.scope_id == 0;
      }

      /// @brief Whether a datagram_send is IPv4 traffic, for its control
      /// data: from `to`, else from `local`, else from the family.
      inline bool datagram_is_v4(const datagram_send& r, socket_family f) noexcept
      {
        if (!endpoint_is_connected_peer(r.to))
          return ip_is_v4_mapped(r.to.address);
        if (!ip_is_unspecified(r.local.address))
          return ip_is_v4_mapped(r.local.address);
        return f == socket_family::SOCKET_FAMILY_IPV4_ONLY;
      }

      /// @brief Whether a datagram_send suits a socket of family `f`: its
      /// destination fits, and its local address is unspecified or of the
      /// same IP version as the destination.
      inline bool datagram_fits_family(
          const datagram_send& r, socket_family f) noexcept
      {
        if (endpoint_is_connected_peer(r.to))
          return ip_is_unspecified(r.local.address) || ip_fits_family(r.local, f);
        return ip_fits_family(r.to, f)
               && (ip_is_unspecified(r.local.address)
                   || ip_is_v4_mapped(r.local.address)
                          == ip_is_v4_mapped(r.to.address));
      }

      /// @brief Index of the tracking words of a socket: the async I/O
      /// queue it is attached to (0: none), its queued operations in
      /// flight, its stream sends and stream receives in flight.
      inline constexpr size_t SOCKET_META_QUEUE           = 0;
      inline constexpr size_t SOCKET_META_IN_FLIGHT       = 1;
      inline constexpr size_t SOCKET_META_STREAM_SENDS    = 2;
      inline constexpr size_t SOCKET_META_STREAM_RECEIVES = 3;

      inline async_io_result async_io_rejection(async_io_op_header& op) noexcept
      {
        if (op.kind == async_io_op_kind::ASYNC_IO_OP_SEND_DATAGRAM)
        {
          auto& d = async_io_op_as<async_io_datagram_send_op>(op);
          if (!datagram_fits_family(d.datagram, d.socket.family))
            return async_io_result::ASYNC_IO_WRONG_FAMILY;
        }
        else if (op.kind == async_io_op_kind::ASYNC_IO_OP_CONNECT)
        {
          auto& c = async_io_op_as<async_io_connect_op>(op);
          if (!ip_fits_family(c.peer, c.socket.family))
            return async_io_result::ASYNC_IO_WRONG_FAMILY;
        }
        return async_io_result::ASYNC_IO_OK;
      }

      /// @brief The awake instant `age_ns` before `now` (a negative age,
      /// from a clock step, counts as 0).
      inline awake_instant received_at_from_age(
          awake_instant now, int64_t age_ns) noexcept
      {
        return age_ns <= 0 ? now : now.after(-age_ns);
      }

      /// @brief Starts the socket backend (Windows: WSAStartup).
      status<initialize_result> socket_initialize() noexcept;
      /// @brief Stops the socket backend (Windows: WSACleanup).
      void socket_deinitialize() noexcept;

      // Implemented by the platform source (socket_posix.cpp,
      // socket_windows.cpp). Arguments are validated by socket.cpp.

      status<initialize_result> platform_socket_initialize() noexcept;
      void platform_socket_deinitialize() noexcept;
      status<socket_open_result> platform_socket_open(
          const socket_desc& desc, native_socket_t* out) noexcept;
      void platform_socket_close(socket_handle s, bool abort) noexcept;
      /// @param ep Fits the socket's family
      status<socket_bind_result> platform_socket_bind(
          socket_handle s, const ip_endpoint& ep) noexcept;
      /// @param remote false: the local endpoint
      status<socket_endpoint_result> platform_socket_endpoint(
          socket_handle s, bool remote, ip_endpoint* out) noexcept;
      status<socket_option_result> platform_socket_set_buffer_sizes(
          socket_handle s, const socket_buffer_sizes& wanted,
          socket_buffer_sizes* granted) noexcept;
      status<socket_option_result> platform_socket_set_no_delay(
          socket_handle s, bool on) noexcept;
      status<socket_option_result> platform_socket_set_unsent_limit(
          socket_handle s, uint32_t bytes) noexcept;
      status<socket_option_result> platform_socket_set_broadcast(
          socket_handle s, bool on) noexcept;
      status<socket_option_result> platform_socket_set_dont_fragment(
          socket_handle s, bool on) noexcept;
      status<socket_option_result> platform_socket_set_traffic_class(
          socket_handle s, traffic_class c, const ip_endpoint* destination,
          uint32_t& flow) noexcept;
      /// @pre `flow` != 0 (Windows only returns such flows)
      void platform_socket_clear_traffic_class(
          socket_handle s, uint32_t flow) noexcept;
      status<socket_option_result> platform_socket_set_load_balance_group(
          socket_handle s, bool on) noexcept;
      status<socket_option_result> platform_socket_set_shared_port(
          socket_handle s, bool on) noexcept;
      status<socket_listen_result> platform_socket_listen(
          socket_handle s, uint32_t backlog) noexcept;
      /// @brief `out` receives the accepted native socket, set up like an
      /// opened one.
      status<socket_accept_result> platform_socket_accept(
          socket_handle listener, native_socket_t* out, ip_endpoint* peer) noexcept;
      /// @pre `peer` fits the socket's family
      status<socket_connect_result> platform_socket_connect(
          socket_handle s, const ip_endpoint& peer) noexcept;
      status<socket_connect_result> platform_socket_connect_check(
          socket_handle s) noexcept;
      status<socket_shutdown_result> platform_socket_shutdown(
          socket_handle s, socket_direction d) noexcept;
      status<stream_send_result> platform_socket_send_stream(
          socket_handle s, const socket_buffer* buffers, uint32_t count,
          size_t* sent) noexcept;
      status<stream_receive_result> platform_socket_receive_stream(
          socket_handle s, const socket_mutable_buffer* buffers, uint32_t count,
          size_t* received) noexcept;
      /// @pre `group` is a multicast address that fits the socket's family
      status<socket_multicast_result> platform_socket_multicast_membership(
          socket_handle s, const ip_endpoint& group, uint32_t interface_index,
          bool join) noexcept;
      status<socket_option_result> platform_socket_set_multicast_interface(
          socket_handle s, uint32_t interface_index) noexcept;
      status<socket_option_result> platform_socket_set_multicast_hops(
          socket_handle s, uint8_t hops) noexcept;
      status<socket_option_result> platform_socket_set_receive_extras(
          socket_handle s, datagram_extra wanted, datagram_extra* granted) noexcept;
      status<socket_option_result> platform_socket_segmentation_support(
          socket_handle s, socket_segmentation* out) noexcept;
      status<socket_option_result> platform_socket_set_receive_merging(
          socket_handle s, bool on) noexcept;
      /// @brief Checks each record with datagram_fits_family() itself
      /// (WRONG_FAMILY stops the batch at that record).
      status<datagram_send_result> platform_socket_send_datagrams(
          socket_handle s, const datagram_send* records, size_t count,
          size_t* sent) noexcept;
      status<datagram_receive_result> platform_socket_receive_datagrams(
          socket_handle s, datagram_receive* records, size_t count,
          size_t* received) noexcept;

      /// @brief Records converted per batch of native calls: the native
      /// bookkeeping lives on the stack, in chunks of this many records.
      inline constexpr size_t SOCKET_BATCH_CHUNK = 64;

      /*****************************/
      /* REGISTERED I/O            */
      /*****************************/

      // The states below live in the handles' native bytes. RIO handles
      // are pointers on Windows (RIO_BUFFERID, RIO_CQ, RIO_RQ): kept as
      // void* so that rio.cpp reads the fields it checks without the
      // Windows headers.

      /// @brief A region's state.
      struct rio_region_state
      {
        unsigned char* start;
        void* id;
        uint32_t size;
      };

      /// @brief A completion queue's state. `notify` is the OVERLAPPED of
      /// the wake notification (its address is given to the OS).
      struct rio_completion_queue_state
      {
        /// @brief First: its alignment then needs no padding.
        alignas(8) unsigned char notify[32];
        void* cq;
        bool wake;
      };

      /// @brief A request queue's state.
      struct rio_request_queue_state
      {
        void* rq;
        rio_completion_queue* receive_queue;
        rio_completion_queue* send_queue;
        native_socket_t socket;
        socket_family family;
      };

      template<class T, class H>
      T* rio_state(H& h) noexcept
      {
        static_assert(sizeof(T) <= sizeof(h.native));
        static_assert(alignof(T) <= 8);
        return std::launder(reinterpret_cast<T*>(h.native));
      }

      template<class T, class H>
      const T* rio_state(const H& h) noexcept
      {
        static_assert(sizeof(T) <= sizeof(h.native));
        static_assert(alignof(T) <= 8);
        return std::launder(reinterpret_cast<const T*>(h.native));
      }

      /// @brief Regions and completion queues are tracked under their
      /// address (they must not move); request queues under their socket
      /// (one per socket), so that socket_close() ends their record.
      inline constexpr const char* RIO_REGION_TRACK_TYPE = "rio_region";
      inline constexpr const char* RIO_COMPLETION_QUEUE_TRACK_TYPE =
          "rio_completion_queue";
      inline constexpr const char* RIO_REQUEST_QUEUE_TRACK_TYPE =
          "rio_request_queue";
      template<class H>
      uint64_t rio_key(const H& h) noexcept
      {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&h));
      }
      /// @brief Index of the tracking words of a completion queue: its
      /// requests in flight, the request queues using it (once per
      /// direction), and the id of its wake queue (0: none).
      inline constexpr size_t RIO_CQ_META_IN_FLIGHT = 0;
      inline constexpr size_t RIO_CQ_META_USERS     = 1;
      inline constexpr size_t RIO_CQ_META_WAKE      = 2;
      /// @brief Index of the tracking words of a request queue: the keys of
      /// its receive and send completion queues.
      inline constexpr size_t RIO_RQ_META_RECEIVE_QUEUE = 0;
      inline constexpr size_t RIO_RQ_META_SEND_QUEUE    = 1;
      /// @brief Index of the tracking word of an async I/O queue counting
      /// the RIO completion queues that wake it.
      inline constexpr size_t QUEUE_META_RIO = 1;

      /// @brief Forgets the request queue of a closing socket (tracked
      /// builds; rio.cpp).
      void rio_socket_closing(native_socket_t socket) noexcept;

#if OSPRIM_OS_WINDOWS
      /// @brief Completion key of the RIO wake notifications: makes the
      /// wait return early, like a wake.
      inline constexpr uintptr_t ASYNC_IO_KEY_RIO = 4;
      /// @brief The I/O completion port of a queue (async_io_windows.cpp).
      void* platform_async_io_port(async_io_queue& q) noexcept;

      // Implemented by rio_windows.cpp. Arguments are validated by rio.cpp.

      status<rio_region_register_result> platform_rio_region_register(
          void* memory, uint32_t size, rio_region& out) noexcept;
      void platform_rio_region_deregister(rio_region& region) noexcept;
      status<rio_completion_queue_create_result> platform_rio_completion_queue_create(
          const rio_completion_queue_desc& desc, rio_completion_queue& out) noexcept;
      void platform_rio_completion_queue_destroy(rio_completion_queue& cq) noexcept;
      status<rio_arm_result> platform_rio_completion_queue_arm(
          rio_completion_queue& cq) noexcept;
      size_t platform_rio_completion_queue_dequeue(
          rio_completion_queue& cq, rio_completion* out, size_t capacity) noexcept;
      status<rio_request_queue_create_result> platform_rio_request_queue_create(
          const rio_request_queue_desc& desc, rio_request_queue& out) noexcept;
      status<rio_post_result> platform_rio_request_queue_send(
          rio_request_queue& rq, const rio_datagram_send* records, size_t count,
          size_t* posted) noexcept;
      status<rio_post_result> platform_rio_request_queue_receive(
          rio_request_queue& rq, const rio_datagram_receive* records, size_t count,
          size_t* posted) noexcept;
      void platform_rio_datagram(
          const rio_buffer& meta, const rio_completion& c,
          datagram_receive& out) noexcept;
#endif

      /*****************************/
      /* NETWORK INFORMATION       */
      /*****************************/

      /// @brief Counts a change on watch `slot` if it still holds the watch
      /// of `generation` (OS callbacks may run after their watch ended).
      void net_watch_notify(uint32_t slot, uint32_t generation) noexcept;

      /// @brief Copies `size` bytes of UTF-8 to `out`, zero-terminated, cut
      /// at a character boundary if too long.
      void net_name_copy(
          char (&out)[NET_INTERFACE_NAME_SIZE], const char* name,
          size_t size) noexcept;

      /// @brief An interface address as net_interfaces_query() returns it:
      /// port 0, `scope_id` the interface for link-local IPv6 (0 otherwise),
      /// no scope embedded in the address bytes (KAME stacks: Apple).
      void net_address_finish(ip_endpoint& a, uint32_t interface_index) noexcept;

      // Implemented by net_windows.cpp, net_posix.cpp (queries, resolution,
      // Linux and Android watches) and net_apple.cpp (Apple watches).
      // Arguments are validated by net.cpp.

      status<net_interfaces_result> platform_net_interfaces_query(
          net_interface* interfaces, size_t interface_capacity,
          size_t& interface_count, net_interface_address* addresses,
          size_t address_capacity, size_t& address_count) noexcept;
      /// @brief Starts the OS source of a watch whose slot and generation
      /// are set: fills `native` and `socket`.
      status<net_watch_result> platform_net_watch_begin(
          net_interfaces_watch& w) noexcept;
      /// @brief Stops the OS source of a watch.
      void platform_net_watch_end(const net_interfaces_watch& w) noexcept;
#if OSPRIM_OS_LINUX
      status<net_watch_result> platform_net_watch_process(
          const net_interfaces_watch& w) noexcept;
#endif
      status<net_resolve_result> platform_net_resolve(
          const char* name, size_t name_size, ip_endpoint* results, size_t capacity,
          size_t& count) noexcept;
      /// @param name_size Bytes of desc.server_name without a final '.'
      status<net_certificate_result> platform_net_certificate_verify(
          const net_certificate_verify_desc& desc, size_t name_size) noexcept;

      /*****************************/
      /* READINESS QUEUES          */
      /*****************************/

      inline constexpr const char* SOCKET_READY_QUEUE_TRACK_TYPE =
          "socket_ready_queue";

      /// @brief The backend state stored in a queue's native bytes.
      template<class T>
      T* socket_ready_state(socket_ready_queue& q) noexcept
      {
        static_assert(sizeof(T) <= SOCKET_READY_QUEUE_NATIVE_SIZE);
        static_assert(alignof(T) <= 8);
        return std::launder(reinterpret_cast<T*>(q.native));
      }

#if OSPRIM_OS_LINUX || OSPRIM_OS_ANDROID || OSPRIM_OS_APPLE
      // Implemented by socket_ready_linux.cpp (epoll) and
      // socket_ready_apple.cpp (kqueue). Arguments are validated by
      // socket_ready.cpp.

      /// @param id The queue's tracking key, kept in its state
      status<socket_ready_queue_create_result> platform_socket_ready_create(
          uint64_t id, socket_ready_queue& q) noexcept;
      void platform_socket_ready_destroy(socket_ready_queue& q) noexcept;
      /// @brief The id given to platform_socket_ready_create().
      uint64_t platform_socket_ready_id(socket_ready_queue& q) noexcept;
      status<socket_ready_watch_result> platform_socket_ready_watch(
          socket_ready_queue& q, const socket_ready_watch* watches, size_t count,
          size_t* watched) noexcept;
      status<socket_ready_unwatch_result> platform_socket_ready_unwatch(
          socket_ready_queue& q, const socket_handle* sockets, size_t count,
          size_t* unwatched) noexcept;
      /// @pre `capacity` >= 1
      status<socket_ready_wait_result> platform_socket_ready_wait(
          socket_ready_queue& q, socket_ready_event* events, size_t capacity,
          awake_instant deadline, size_t* count) noexcept;
      void platform_socket_ready_wake(socket_ready_queue& q) noexcept;
#endif

      /*****************************/
      /* WAIT                      */
      /*****************************/

      /// @brief The storage of a wait word, as the OS primitives take it.
      inline wait_word_t* wait_address(const std::atomic<wait_word_t>& word) noexcept
      {
        return const_cast<wait_word_t*>(reinterpret_cast<const wait_word_t*>(&word));
      }

      /*****************************/
      /* ARITHMETIC                */
      /*****************************/

      /// @brief High and low halves of a 64x64 bit product.
      inline uint64_t mul_64x64(uint64_t a, uint64_t b, uint64_t* hi) noexcept
      {
#if defined(__SIZEOF_INT128__)
        // __extension__: __int128 is not ISO C++ (-Wpedantic)
        __extension__ using u128 = unsigned __int128;
        const u128 p             = static_cast<u128>(a) * b;
        *hi                      = static_cast<uint64_t>(p >> 64);
        return static_cast<uint64_t>(p);
#elif defined(_MSC_VER) && defined(_M_X64)
        return _umul128(a, b, hi);
#elif defined(_MSC_VER) && defined(_M_ARM64)
        *hi = __umulh(a, b);
        return a * b;
#else
  #error "osprim: no 64x64->128 bit multiplication for this compiler"
#endif
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_SRC_INTERNAL_HPP