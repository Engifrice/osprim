/*****************************************************************/ /**
 * @file   net_windows.cpp
 * @brief  Network information on Windows (IP Helper, Winsock).
 *
 * - query: GetIpInterfaceTable lists the interfaces with IP enabled (one
 *   row per interface and family; the MTU is the smallest NlMtu of its
 *   rows). GetUnicastIpAddressTable gives the addresses (those still being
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
 *********************************************************************/
#include "internal.hpp"

#if !OSPRIM_OS_WINDOWS
  #error "net_windows.cpp is for Windows only"
#endif

#include "socket_address.hpp"

// After winsock2.h: declares the IP Helper functions of netioapi.h
#include <iphlpapi.h>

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
                && (mtu == 0 || row.NlMtu < mtu))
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
    } // namespace detail
  } // namespace v0_1
} // namespace osprim
