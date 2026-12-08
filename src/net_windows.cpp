/*****************************************************************/ /**
 * @file   net_windows.cpp
 * @brief  Network information on Windows (IP Helper, Winsock).
 *
 * - query: GetIpInterfaceTable lists the interfaces with IP enabled (one
 *   row per interface and family; the MTU is the smallest NlMtu of its
 *   rows, 0 if every row says "no limit", 0xFFFFFFFF, as loopback does). GetUnicastIpAddressTable gives the addresses (those still being
 *   checked for duplicates, or found duplicate, are left out), and
 *   GetIfEntry2 the alias, the operational status, the type and the access
 *   type of each interface written. The tables are allocated by the OS
 *   and freed with FreeMibTable.
 * - watch: NotifyIpInterfaceChange, NotifyUnicastIpAddressChange and
 *   NotifyRouteChange2, whose callbacks run on OS threads; the context
 *   carries the slot and generation of the watch.
 *   CancelMibChangeNotify2 ends each.
 * - resolve: GetAddrInfoExW (UTF-16, international names encoded by the
 *   OS). Errors are Winsock codes.
 * - certificates: the chain's certificates go into a memory store (a
 *   certificate that does not decode is BAD_ENCODING), the stapled OCSP
 *   response onto the server's certificate (CERT_OCSP_RESPONSE_PROP_ID).
 *   CertGetCertificateChain with the server authentication usage, revocation
 *   of the end certificate, a 10 s accumulated URL timeout, and cache-only
 *   retrieval when offline. CertVerifyCertificateChainPolicy (SSL policy,
 *   server side, the name in UTF-16) gives the HRESULT mapped to the
 *   result; unknown revocation is ignored. Measured: IPv4 and IPv6
 *   literals match the certificate's IP addresses; a final '.' is a
 *   mismatch (net.cpp removes it); expired and not yet valid are both
 *   CERT_E_EXPIRED; a missing intermediate offline is
 *   CERT_E_UNTRUSTEDROOT (fetched when online).
 *********************************************************************/
// Before <wincrypt.h>: CERT_CHAIN_PARA gains dwUrlRetrievalTimeout
#define CERT_CHAIN_PARA_HAS_EXTRA_FIELDS
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "net_windows.cpp is for Windows only"
#endif

#include "socket_address.hpp"

// After winsock2.h: declares the IP Helper functions of netioapi.h
#include <iphlpapi.h>
#include <wincrypt.h>

#include <string.h>
#include <wchar.h>

namespace osprim
{
  inline namespace v0_1
  {
    namespace
    {
      template<class R>
      status<R> fail(R r, DWORD err) noexcept
      {
        return {r, native_error_kind::NATIVE_ERROR_WIN32, static_cast<int32_t>(err)};
      }

      /// @brief Frees a table of the IP Helper functions on scope exit.
      struct mib_table
      {
        void* table          = nullptr;
        mib_table() noexcept = default;
        ~mib_table()
        {
          if (table != nullptr)
            ::FreeMibTable(table);
        }
        mib_table(const mib_table&)            = delete;
        mib_table& operator=(const mib_table&) = delete;
      };

      /// @brief True if no row of `t` before `i` has the interface of row `i`.
      bool first_row_of_interface(const MIB_IPINTERFACE_TABLE& t, ULONG i) noexcept
      {
        for (ULONG j = 0; j < i; ++j)
          if (t.Table[j].InterfaceIndex == t.Table[i].InterfaceIndex)
            return false;
        return true;
      }

      bool address_usable(const MIB_UNICASTIPADDRESS_ROW& r) noexcept
      {
        return r.DadState == IpDadStatePreferred
               || r.DadState == IpDadStateDeprecated;
      }

      void fill_address(
          const MIB_UNICASTIPADDRESS_ROW& r, net_interface_address& out) noexcept
      {
        static_assert(sizeof(SOCKADDR_INET) <= sizeof(detail::native_address));
        detail::native_address a{};
        ::memcpy(&a, &r.Address, sizeof(SOCKADDR_INET));
        out = net_interface_address{};
        detail::endpoint_from_native(a, &out.address);
        detail::net_address_finish(out.address, r.InterfaceIndex);
        out.prefix_length = r.OnLinkPrefixLength;
      }

      /// @brief The name and flags of an interface (left empty if the OS
      /// does not answer: it may have just gone).
      void fill_interface_details(NET_IFINDEX index, net_interface& out) noexcept
      {
        MIB_IF_ROW2 row{};
        row.InterfaceIndex = index;
        if (::GetIfEntry2(&row) != NO_ERROR)
          return;

        net_interface_flag flags = net_interface_flag::NET_INTERFACE_FLAG_NONE;
        if (row.OperStatus == IfOperStatusUp)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_UP;
        if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_LOOPBACK;
        if (row.AccessType == NET_IF_ACCESS_BROADCAST
            || row.AccessType == NET_IF_ACCESS_LOOPBACK)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_MULTICAST;
        if (row.AccessType == NET_IF_ACCESS_POINT_TO_POINT)
          flags |= net_interface_flag::NET_INTERFACE_FLAG_POINT_TO_POINT;
        out.flags = flags;

        constexpr size_t ALIAS_CHARS = sizeof(row.Alias) / sizeof(row.Alias[0]);
        const size_t n               = ::wcsnlen(row.Alias, ALIAS_CHARS);
        char utf8[3 * ALIAS_CHARS];
        const int m = ::WideCharToMultiByte(
            CP_UTF8, 0, row.Alias, static_cast<int>(n), utf8,
            static_cast<int>(sizeof(utf8)), nullptr, nullptr);
        if (m > 0)
          detail::net_name_copy(out.name, utf8, static_cast<size_t>(m));
      }

      /*****************************/
      /* WATCHES                   */
      /*****************************/

      void* watch_context(const net_interfaces_watch& w) noexcept
      {
        const uint64_t v = (static_cast<uint64_t>(w.generation) << 32) | w.slot;
        return reinterpret_cast<void*>(static_cast<uintptr_t>(v));
      }

      void notify_context(void* context) noexcept
      {
        const uint64_t v =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
        detail::net_watch_notify(
            static_cast<uint32_t>(v), static_cast<uint32_t>(v >> 32));
      }

      VOID WINAPI on_interface_change(
          PVOID context, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE)
      {
        notify_context(context);
      }

      VOID WINAPI on_address_change(
          PVOID context, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE)
      {
        notify_context(context);
      }

      VOID WINAPI
          on_route_change(PVOID context, PMIB_IPFORWARD_ROW2, MIB_NOTIFICATION_TYPE)
      {
        notify_context(context);
      }

      void cancel_notifications(const uint64_t (&native)[3]) noexcept
      {
        for (uint64_t h : native)
          if (h != 0)
            ::CancelMibChangeNotify2(
                reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)));
      }
    } // namespace

    namespace detail
    {
      status<net_interfaces_result> platform_net_interfaces_query(
          net_interface* interfaces, size_t interface_capacity,
          size_t& interface_count, net_interface_address* addresses,
          size_t address_capacity, size_t& address_count) noexcept
      {
        using R = net_interfaces_result;
        mib_table interfaces_table;
        MIB_IPINTERFACE_TABLE* ifs = nullptr;
        DWORD e                    = ::GetIpInterfaceTable(AF_UNSPEC, &ifs);
        if (e != NO_ERROR)
          return fail(R::NET_INTERFACES_SYSTEM_ERROR, e);
        interfaces_table.table = ifs;

        mib_table addresses_table;
        MIB_UNICASTIPADDRESS_TABLE* addrs = nullptr;
        e = ::GetUnicastIpAddressTable(AF_UNSPEC, &addrs);
        if (e != NO_ERROR)
          return fail(R::NET_INTERFACES_SYSTEM_ERROR, e);
        addresses_table.table = addrs;

        size_t ni = 0;
        size_t na = 0;
        for (ULONG i = 0; i < ifs->NumEntries; ++i)
        {
          if (!first_row_of_interface(*ifs, i))
            continue;
          const NET_IFINDEX index = ifs->Table[i].InterfaceIndex;

          uint32_t mtu = 0;
          for (ULONG j = i; j < ifs->NumEntries; ++j)
          {
            const MIB_IPINTERFACE_ROW& row = ifs->Table[j];
            if (row.InterfaceIndex == index && row.NlMtu != 0
                && row.NlMtu != 0xFFFFFFFFu && (mtu == 0 || row.NlMtu < mtu))
              mtu = row.NlMtu;
          }

          const size_t first = na;
          for (ULONG j = 0; j < addrs->NumEntries; ++j)
          {
            const MIB_UNICASTIPADDRESS_ROW& row = addrs->Table[j];
            if (row.InterfaceIndex != index || !address_usable(row))
              continue;
            if (na < address_capacity)
              fill_address(row, addresses[na]);
            ++na;
          }

          if (ni < interface_capacity)
          {
            net_interface& out = interfaces[ni];
            out                = net_interface{};
            out.index          = index;
            out.mtu            = mtu;
            out.first_address  = static_cast<uint32_t>(first);
            out.address_count  = static_cast<uint32_t>(na - first);
            fill_interface_details(index, out);
          }
          ++ni;
        }

        interface_count = ni;
        address_count   = na;
        if (ni > interface_capacity || na > address_capacity)
          return {
              R::NET_INTERFACES_TOO_SMALL, native_error_kind::NATIVE_ERROR_NONE, 0};
        return {};
      }

      status<net_watch_result> platform_net_watch_begin(
          net_interfaces_watch& w) noexcept
      {
        void* const context = watch_context(w);
        HANDLE h[3]{};
        DWORD e = ::NotifyIpInterfaceChange(
            AF_UNSPEC, &on_interface_change, context, FALSE, &h[0]);
        if (e == NO_ERROR)
          e = ::NotifyUnicastIpAddressChange(
              AF_UNSPEC, &on_address_change, context, FALSE, &h[1]);
        if (e == NO_ERROR)
          e = ::NotifyRouteChange2(
              AF_UNSPEC, &on_route_change, context, FALSE, &h[2]);
        for (size_t i = 0; i < 3; ++i)
          w.native[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h[i]));
        if (e != NO_ERROR)
        {
          cancel_notifications(w.native);
          return fail(net_watch_result::NET_WATCH_SYSTEM_ERROR, e);
        }
        return {};
      }

      void platform_net_watch_end(const net_interfaces_watch& w) noexcept
      {
        cancel_notifications(w.native);
      }

      status<net_resolve_result> platform_net_resolve(
          const char* name, size_t name_size, ip_endpoint* results, size_t capacity,
          size_t& count) noexcept
      {
        using R = net_resolve_result;
        // A UTF-16 name has at most as many units as its UTF-8 bytes
        wchar_t wide[NET_NAME_MAX + 1];
        const int n = ::MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, name, static_cast<int>(name_size), wide,
            static_cast<int>(NET_NAME_MAX));
        if (n <= 0)
          return fail(R::NET_RESOLVE_SYSTEM_ERROR, ::GetLastError());
        wide[n] = L'\0';

        ADDRINFOEXW hints{};
        hints.ai_family     = AF_UNSPEC;
        hints.ai_socktype   = SOCK_DGRAM; // one entry per address
        hints.ai_protocol   = IPPROTO_UDP;
        ADDRINFOEXW* result = nullptr;
        const INT e         = ::GetAddrInfoExW(
            wide, nullptr, NS_ALL, nullptr, &hints, &result, nullptr, nullptr,
            nullptr, nullptr);
        if (e != 0)
        {
          const DWORD code = static_cast<DWORD>(e);
          if (e == WSAHOST_NOT_FOUND || e == WSANO_DATA)
            return fail(R::NET_RESOLVE_NOT_FOUND, code);
          if (e == WSATRY_AGAIN)
            return fail(R::NET_RESOLVE_TEMPORARY_FAILURE, code);
          return fail(R::NET_RESOLVE_SYSTEM_ERROR, code);
        }

        for (const ADDRINFOEXW* p = result; p != nullptr && count < capacity;
             p                    = p->ai_next)
        {
          if (p->ai_addr == nullptr || p->ai_addrlen > sizeof(native_address))
            continue;
          native_address a{};
          ::memcpy(&a, p->ai_addr, p->ai_addrlen);
          if (endpoint_from_native(a, &results[count]))
          {
            results[count].port = 0;
            ++count;
          }
        }
        ::FreeAddrInfoExW(result);
        return {};
      }

      status<net_certificate_result> platform_net_certificate_verify(
          const net_certificate_verify_desc& desc, size_t name_size) noexcept
      {
        using R = net_certificate_result;
        wchar_t name[NET_NAME_MAX + 1];
        const int n = ::MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, desc.server_name,
            static_cast<int>(name_size), name, static_cast<int>(NET_NAME_MAX));
        if (n <= 0)
          return fail(R::NET_CERTIFICATE_SYSTEM_ERROR, ::GetLastError());
        name[n] = L'\0';

        const HCERTSTORE store = ::CertOpenStore(
            CERT_STORE_PROV_MEMORY, 0, 0,
            CERT_STORE_DEFER_CLOSE_UNTIL_LAST_FREE_FLAG, nullptr);
        if (store == nullptr)
          return fail(R::NET_CERTIFICATE_SYSTEM_ERROR, ::GetLastError());
        PCCERT_CONTEXT leaf = nullptr;
        status<R> result{};
        for (size_t i = 0; i < desc.count && result.ok(); ++i)
        {
          if (desc.chain[i].size > MAXDWORD
              || !::CertAddEncodedCertificateToStore(
                  store, X509_ASN_ENCODING,
                  static_cast<const BYTE*>(desc.chain[i].der),
                  static_cast<DWORD>(desc.chain[i].size), CERT_STORE_ADD_ALWAYS,
                  i == 0 ? &leaf : nullptr))
            result = {
                R::NET_CERTIFICATE_BAD_ENCODING,
                native_error_kind::NATIVE_ERROR_HRESULT,
                static_cast<int32_t>(::GetLastError())};
        }
        if (result.ok() && desc.ocsp_response.size > 0
            && desc.ocsp_response.size <= MAXDWORD)
        {
          CRYPT_DATA_BLOB blob{
              static_cast<DWORD>(desc.ocsp_response.size),
              static_cast<BYTE*>(const_cast<void*>(desc.ocsp_response.der))};
          // A response the OS cannot use is ignored, as if none was stapled
          ::CertSetCertificateContextProperty(
              leaf, CERT_OCSP_RESPONSE_PROP_ID,
              CERT_SET_PROPERTY_IGNORE_PERSIST_ERROR_FLAG, &blob);
        }

        PCCERT_CHAIN_CONTEXT chain = nullptr;
        if (result.ok())
        {
          LPSTR usage[] = {const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH)};
          CERT_CHAIN_PARA para{};
          para.cbSize                                    = sizeof(para);
          para.RequestedUsage.dwType                     = USAGE_MATCH_TYPE_AND;
          para.RequestedUsage.Usage.cUsageIdentifier     = 1;
          para.RequestedUsage.Usage.rgpszUsageIdentifier = usage;
          para.dwUrlRetrievalTimeout = 10 * 1000; // ms, the default is 15 s
          DWORD flags                = CERT_CHAIN_REVOCATION_CHECK_END_CERT
                                       | CERT_CHAIN_REVOCATION_ACCUMULATIVE_TIMEOUT
                                       | CERT_CHAIN_CACHE_END_CERT;
          if (desc.offline)
            flags |= CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL;
          // 100 ns units since 1601-01-01
          FILETIME at{};
          const uint64_t ticks =
              static_cast<uint64_t>(desc.at.ns / 100 + 116444736000000000LL);
          at.dwLowDateTime  = static_cast<DWORD>(ticks);
          at.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
          if (!::CertGetCertificateChain(
                  nullptr, leaf, desc.at.ns != 0 ? &at : nullptr, store, &para,
                  flags, nullptr, &chain))
            result = fail(R::NET_CERTIFICATE_SYSTEM_ERROR, ::GetLastError());
        }

        if (result.ok())
        {
          SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl{};
          ssl.cbSize         = sizeof(ssl);
          ssl.dwAuthType     = AUTHTYPE_SERVER;
          ssl.pwszServerName = name;
          CERT_CHAIN_POLICY_PARA policy{};
          policy.cbSize            = sizeof(policy);
          policy.dwFlags           = CERT_CHAIN_POLICY_IGNORE_ALL_REV_UNKNOWN_FLAGS;
          policy.pvExtraPolicyPara = &ssl;
          CERT_CHAIN_POLICY_STATUS verdict{};
          verdict.cbSize = sizeof(verdict);
          if (!::CertVerifyCertificateChainPolicy(
                  CERT_CHAIN_POLICY_SSL, chain, &policy, &verdict))
            result = fail(R::NET_CERTIFICATE_SYSTEM_ERROR, ::GetLastError());
          else if (verdict.dwError != 0)
          {
            const auto code = static_cast<HRESULT>(verdict.dwError);
            R r             = R::NET_CERTIFICATE_SYSTEM_ERROR;
            switch (code)
            {
            case CERT_E_CN_NO_MATCH:
            case CERT_E_INVALID_NAME:
              r = R::NET_CERTIFICATE_NAME_MISMATCH;
              break;
            case CERT_E_EXPIRED:
              r = R::NET_CERTIFICATE_EXPIRED;
              break;
            case CERT_E_UNTRUSTEDROOT:
            case CERT_E_UNTRUSTEDTESTROOT:
            case CERT_E_CHAINING:
            case TRUST_E_CERT_SIGNATURE:
              r = R::NET_CERTIFICATE_UNTRUSTED;
              break;
            case CRYPT_E_REVOKED:
              r = R::NET_CERTIFICATE_REVOKED;
              break;
            case CERT_E_WRONG_USAGE:
              r = R::NET_CERTIFICATE_WRONG_USAGE;
              break;
            default:
              break;
            }
            result = {
                r, native_error_kind::NATIVE_ERROR_HRESULT,
                static_cast<int32_t>(code)};
          }
        }

        if (chain != nullptr)
          ::CertFreeCertificateChain(chain);
        if (leaf != nullptr)
          ::CertFreeCertificateContext(leaf);
        ::CertCloseStore(store, 0);
        return result;
      }
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
