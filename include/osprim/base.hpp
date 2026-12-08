/*****************************************************************/ /**
 * @file   base.hpp
 * @brief  Library lifetime, results, native errors and diagnostics.
 *
 * Rules:
 * - osprim::initialize() is called exactly once before any other osprim
 *   function, and osprim::deinitialize() exactly once after the last one.
 *   initialize() may be called again after deinitialize().
 * - Neither is thread-safe: the caller orders them with everything else.
 * - Every function is noexcept and never throws.
 * - The library never allocates, except for handle tracking, which goes
 *   through the allocator given to initialize().
 * - Preconditions are checked with OSPRIM_ASSERT (default: assert()),
 *   which can be overridden through OSPRIM_USER_CONFIG.
 * - Headers and library of different versions do not link together
 *   (every symbol lives in a versioned inline namespace).
 * - The state (initialization, handle tracking, the diagnostic callback)
 *   is per copy of the library: a process must contain exactly one. Link
 *   osprim into one module only (the executable, or one shared library
 *   exporting it), or build it shared (OSPRIM_SHARED). See OSPRIM_API.
 *********************************************************************/
#ifndef OSPRIM_BASE_HPP
#define OSPRIM_BASE_HPP

#ifdef OSPRIM_USER_CONFIG
  #include OSPRIM_USER_CONFIG
#endif
#ifndef OSPRIM_ASSERT
  #include <cassert>
  /// @brief Precondition check. Override in OSPRIM_USER_CONFIG.
  #define OSPRIM_ASSERT(expr, msg) assert((expr) && (msg))
#endif
#ifndef OSPRIM_TRACKING
  /// @brief 1 if handle tracking is compiled in (set by CMake, PUBLIC).
  #define OSPRIM_TRACKING 0
#endif
#ifndef OSPRIM_API
  #if defined(OSPRIM_SHARED) && OSPRIM_SHARED
    #if defined(_WIN32)
      #ifdef OSPRIM_BUILDING
        #define OSPRIM_API __declspec(dllexport)
      #else
        #define OSPRIM_API __declspec(dllimport)
      #endif
    #else
      #define OSPRIM_API __attribute__((visibility("default")))
    #endif
  #else
    /// @brief Marks every function of the library. Empty in a static build;
    /// in a shared build (OSPRIM_SHARED, set by CMake, PUBLIC) it exports
    /// them while building osprim (OSPRIM_BUILDING, always set by CMake
    /// for osprim's own sources) and imports them elsewhere. Override in
    /// OSPRIM_USER_CONFIG to export osprim from another shared library
    /// that links it statically.
    #define OSPRIM_API
  #endif
#endif

#include <stddef.h>
#include <stdint.h>
#include <source_location>

namespace osprim
{
  inline namespace v0_1
  {
    /*****************************/
    /* RESULTS                   */
    /*****************************/

    /// @brief Which OS error space a native error code belongs to.
    enum class native_error_kind : uint8_t
    {
      NATIVE_ERROR_NONE,        ///< The OS provided no code
      NATIVE_ERROR_POSIX_ERRNO, ///< POSIX errno
      NATIVE_ERROR_WIN32,       ///< Win32 GetLastError()
      NATIVE_ERROR_NT_STATUS,   ///< NTSTATUS
      NATIVE_ERROR_MACH_KERN,   ///< Mach kern_return_t
      NATIVE_ERROR_GETADDRINFO, ///< An EAI_* value of getaddrinfo() (POSIX)
      NATIVE_ERROR_HRESULT,     ///< A Windows HRESULT (certificate errors: CERT_E_*)
      NATIVE_ERROR_OSSTATUS,    ///< An Apple OSStatus (Security errors: errSec*)
    };

    /// @brief Outcome of a fallible operation, returned by value.
    /// `Result` is the operation's own enum, whose value 0 means success.
    /// Fits in 8 bytes and is returned in a single register.
    /// @tparam Result The operation's result enum (enum class : uint8_t)
    template<class Result>
    struct status
    {
      /// @brief The operation's result, `Result{}` (0) on success
      Result result;
      /// @brief Space of `native_code`, NATIVE_ERROR_NONE if the OS gave no code
      native_error_kind native_kind;
      /// @brief The OS error code behind `result` (errno, Win32, NTSTATUS, ...)
      int32_t native_code;

      /// @brief True on success
      constexpr bool ok() const noexcept { return result == Result{}; }
    };

    /*****************************/
    /* DIAGNOSTICS               */
    /*****************************/

    /// @brief What a diagnostic reports.
    enum class diagnostic_kind : uint8_t
    {
      DIAGNOSTIC_HANDLE_LEAK, ///< Still open at deinitialize()
      DIAGNOSTIC_HANDLE_MISUSE, ///< Closed twice, or used after being closed (best effort)
      /// @brief A READ_WRITE region maps unreserved space (a hole): writing
      /// there crashes the process if the disk fills up. The handle is the
      /// region (native_value: its data pointer).
      DIAGNOSTIC_REGION_OVER_HOLE,
      /// @brief A file was shrunk below a live region: touching the lost
      /// pages crashes the process (POSIX). The handle is the region.
      DIAGNOSTIC_REGION_TRUNCATED,
    };

    /// @brief One diagnostic, only valid during the callback.
    struct diagnostic
    {
      diagnostic_kind kind;
      /// @brief Static name of the handle type, never null
      const char* handle_type;
      /// @brief The native handle value
      uint64_t native_value;
      /// @brief Where the handle was created (default-constructed if unknown)
      std::source_location created_at;
      /// @brief Where the problem was detected (equal to created_at for leaks)
      std::source_location reported_at;
    };

    /// @brief Receives diagnostics. Must not call back into osprim.
    using diagnostic_fn = void (*)(void* user, const diagnostic& d) noexcept;

    // Defined in net.hpp
    struct net_certificate_verify_desc;
    enum class net_certificate_result : uint8_t;

    /// @brief Verifies a server's certificates in place of the OS (see
    /// net_certificate_verify(), whose arguments, preconditions and results
    /// it shares). Runs on the caller's thread, blocks, and must be
    /// thread-safe (Android: attaching the thread to Java is its job).
    using certificate_verify_fn = status<net_certificate_result> (*)(
        void* user, const net_certificate_verify_desc& desc) noexcept;

    /*****************************/
    /* INITIALIZATION            */
    /*****************************/

    /// @brief Allocation hooks, used only by handle tracking.
    struct allocator
    {
      void* user = nullptr;
      /// @brief null: malloc-based default
      void* (*alloc_fn)(void* user, size_t size, size_t align) noexcept = nullptr;
      /// @brief null: free-based default
      void (*free_fn)(void* user, void* ptr, size_t size, size_t align) noexcept =
          nullptr;
    };

    struct known_dir_override; // known_dir.hpp

    /// @brief Parameters of initialize().
    struct init_desc
    {
      /// @brief Receives leaks and misuse (null: dropped)
      diagnostic_fn on_diagnostic = nullptr;
      void* diagnostic_user       = nullptr;
      /// @brief Used only by handle tracking
      allocator alloc{};
      /// @brief Track handles (ignored if OSPRIM_TRACKING is 0)
      bool track_handles = true;
      /// @brief Directories replacing those of the platform (tests,
      /// portable installs, Android before 13), at most one per purpose.
      /// Copied: they need not outlive initialize(). See known_dir.hpp.
      const known_dir_override* known_dir_overrides = nullptr;
      size_t known_dir_override_count               = 0;
      /// @brief Replaces the OS certificate verifier on every platform
      /// (null: the OS's; Android and Linux have none). For Android's Java
      /// verifier, the TLS library's on Linux, and fake verifiers in tests.
      certificate_verify_fn certificate_verifier = nullptr;
      void* certificate_verifier_user            = nullptr;
    };

    /// @brief Result of initialize().
    enum class initialize_result : uint8_t
    {
      INITIALIZE_OK,
      INITIALIZE_OUT_OF_MEMORY, ///< Tracking bookkeeping could not be allocated
      /// @brief A known directory override is not absolute, not UTF-8,
      /// longer than MAX_PATH_BYTES, or names a purpose twice (nothing was
      /// initialized)
      INITIALIZE_INVALID_OVERRIDE,
      INITIALIZE_SYSTEM_ERROR, ///< The OS refused a setup step (see native_code)
    };

    /// @brief Initializes the library. Does all one-off work (clock calibration,
    /// capability detection, platform setup). Can take ~10-20 ms on x86-64,
    /// where the tick frequency is calibrated.
    /// @pre Not already initialized.
    OSPRIM_API status<initialize_result> initialize(const init_desc& desc) noexcept;

    /// @brief Tears down the library and reports leaked handles.
    /// @pre Initialized, and no other osprim call in progress.
    OSPRIM_API void deinitialize() noexcept;

    /*****************************/
    /* BUILD INFORMATION         */
    /*****************************/

    /// @brief True if handle tracking is compiled in.
    inline constexpr bool tracking_compiled = OSPRIM_TRACKING != 0;
  } // namespace v0_1
} // namespace osprim

#endif // !OSPRIM_BASE_HPP
