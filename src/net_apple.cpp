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
 * - certificates: SecCertificateCreateWithData for each certificate (one
 *   that does not decode is BAD_ENCODING), SecTrustCreateWithCertificates
 *   with SecPolicyCreateSSL(server, name), then SecTrustSetVerifyDate,
 *   SecTrustSetOCSPResponse and SecTrustSetNetworkFetchAllowed(false)
 *   when asked, and SecTrustEvaluateWithError, whose OSStatus is mapped
 *   to the result. Revocation follows the OS's own policy.
 * - Queries and name resolution are in net_posix.cpp.
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_APPLE
  #error "net_apple.cpp is for Apple platforms only"
#endif

#include <Security/Security.h>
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

      status<net_certificate_result> platform_net_certificate_verify(
          const net_certificate_verify_desc& desc, size_t name_size) noexcept
      {
        using R = net_certificate_result;
        // Owns the Core Foundation objects created below
        struct owned
        {
          CFTypeRef objects[5] = {};
          ~owned()
          {
            for (CFTypeRef o : objects)
              if (o != nullptr)
                ::CFRelease(o);
          }
        } own;
        const auto system_error = [](OSStatus code) noexcept -> status<R>
        {
          return {
              R::NET_CERTIFICATE_SYSTEM_ERROR,
              native_error_kind::NATIVE_ERROR_OSSTATUS, code};
        };

        CFMutableArrayRef certificates = ::CFArrayCreateMutable(
            nullptr, static_cast<CFIndex>(desc.count), &kCFTypeArrayCallBacks);
        if (certificates == nullptr)
          return system_error(errSecAllocate);
        own.objects[0] = certificates;
        for (size_t i = 0; i < desc.count; ++i)
        {
          CFDataRef data = ::CFDataCreateWithBytesNoCopy(
              nullptr, static_cast<const UInt8*>(desc.chain[i].der),
              static_cast<CFIndex>(desc.chain[i].size), kCFAllocatorNull);
          if (data == nullptr)
            return system_error(errSecAllocate);
          SecCertificateRef certificate =
              ::SecCertificateCreateWithData(nullptr, data);
          ::CFRelease(data);
          if (certificate == nullptr)
            return {
                R::NET_CERTIFICATE_BAD_ENCODING,
                native_error_kind::NATIVE_ERROR_NONE, 0};
          ::CFArrayAppendValue(certificates, certificate);
          ::CFRelease(certificate);
        }

        CFStringRef name = ::CFStringCreateWithBytes(
            nullptr, reinterpret_cast<const UInt8*>(desc.server_name),
            static_cast<CFIndex>(name_size), kCFStringEncodingUTF8, false);
        if (name == nullptr)
          return system_error(errSecParam);
        own.objects[1]      = name;
        SecPolicyRef policy = ::SecPolicyCreateSSL(true, name);
        if (policy == nullptr)
          return system_error(errSecAllocate);
        own.objects[2] = policy;

        SecTrustRef trust = nullptr;
        OSStatus e = ::SecTrustCreateWithCertificates(certificates, policy, &trust);
        if (e != errSecSuccess)
          return system_error(e);
        own.objects[3] = trust;

        if (desc.at.ns != 0)
        {
          // Seconds since 2001-01-01 00:00:00 UTC
          const CFAbsoluteTime at = static_cast<double>(desc.at.ns) / 1e9
                                    - kCFAbsoluteTimeIntervalSince1970;
          CFDateRef date          = ::CFDateCreate(nullptr, at);
          if (date == nullptr)
            return system_error(errSecAllocate);
          e = ::SecTrustSetVerifyDate(trust, date);
          ::CFRelease(date);
          if (e != errSecSuccess)
            return system_error(e);
        }
        if (desc.ocsp_response.size > 0)
        {
          CFDataRef response = ::CFDataCreateWithBytesNoCopy(
              nullptr, static_cast<const UInt8*>(desc.ocsp_response.der),
              static_cast<CFIndex>(desc.ocsp_response.size), kCFAllocatorNull);
          if (response == nullptr)
            return system_error(errSecAllocate);
          own.objects[4] = response;
          e              = ::SecTrustSetOCSPResponse(trust, response);
          if (e != errSecSuccess)
            return system_error(e);
        }
        if (desc.offline)
        {
          e = ::SecTrustSetNetworkFetchAllowed(trust, false);
          if (e != errSecSuccess)
            return system_error(e);
        }

        CFErrorRef error = nullptr;
        if (::SecTrustEvaluateWithError(trust, &error))
          return {};
        const auto code = error != nullptr
                              ? static_cast<OSStatus>(::CFErrorGetCode(error))
                              : errSecNotTrusted;
        if (error != nullptr)
          ::CFRelease(error);
        R r = R::NET_CERTIFICATE_SYSTEM_ERROR;
        switch (code)
        {
        case errSecHostNameMismatch:
          r = R::NET_CERTIFICATE_NAME_MISMATCH;
          break;
        case errSecCertificateExpired:
        case errSecCertificateNotValidYet:
          r = R::NET_CERTIFICATE_EXPIRED;
          break;
        case errSecNotTrusted:
        case errSecCreateChainFailed:
        case errSecInvalidRoot:
          r = R::NET_CERTIFICATE_UNTRUSTED;
          break;
        case errSecCertificateRevoked:
          r = R::NET_CERTIFICATE_REVOKED;
          break;
        case errSecInvalidExtendedKeyUsage:
          r = R::NET_CERTIFICATE_WRONG_USAGE;
          break;
        default:
          break;
        }
        return {r, native_error_kind::NATIVE_ERROR_OSSTATUS, code};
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
