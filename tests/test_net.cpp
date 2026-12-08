/*****************************************************************/ /**
 * @file   test_net.cpp
 * @brief  Network information: the interface list (a loopback interface
 * with its address, consistent ranges, sizes too small), name cutting and
 * link-local scopes, watches counting reported changes and stopping at
 * their end, the watch limit, and name resolution of localhost, literals
 * and a name that cannot exist; certificate verification by the OS
 * (Windows, Apple) and by a verifier given to initialize().
 *********************************************************************/
#include "support.hpp"

#include "internal.hpp"
#include "net_certificates.hpp"

#include <osprim/net.hpp>

#include <doctest/doctest.h>

#include <string.h>

#include <type_traits>
#include <vector>

using namespace osprim;
using namespace osprim_test;

static_assert(std::is_trivially_copyable_v<net_interface>);
static_assert(std::is_trivially_copyable_v<net_interface_address>);
static_assert(std::is_trivially_copyable_v<net_interfaces_watch>);

namespace
{
  constexpr net_interface_flag UP = net_interface_flag::NET_INTERFACE_FLAG_UP;
  constexpr net_interface_flag LOOPBACK =
      net_interface_flag::NET_INTERFACE_FLAG_LOOPBACK;

  bool is_v4_loopback(const ip_endpoint& e)
  {
    static constexpr uint8_t mapped[16] = {0, 0, 0,    0,    0,   0, 0, 0,
                                           0, 0, 0xff, 0xff, 127, 0, 0, 1};
    return ::memcmp(e.address, mapped, 16) == 0;
  }

  bool is_v6_loopback(const ip_endpoint& e)
  {
    static constexpr uint8_t one[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                        0, 0, 0, 0, 0, 0, 0, 1};
    return ::memcmp(e.address, one, 16) == 0;
  }

  bool is_link_local(const ip_endpoint& e)
  {
    return e.address[0] == 0xfe && (e.address[1] & 0xc0) == 0x80;
  }

  /// @brief Interfaces and addresses, queried until both fit (they can
  /// grow between the calls).
  struct interface_list
  {
    std::vector<net_interface> interfaces;
    std::vector<net_interface_address> addresses;
  };

  interface_list query_interfaces()
  {
    interface_list list;
    for (int attempt = 0; attempt < 8; ++attempt)
    {
      size_t ni    = 0;
      size_t na    = 0;
      const auto r = net_interfaces_query(
          list.interfaces.data(), list.interfaces.size(), ni, list.addresses.data(),
          list.addresses.size(), na);
      if (r.ok())
      {
        list.interfaces.resize(ni);
        list.addresses.resize(na);
        return list;
      }
      REQUIRE(r.result == net_interfaces_result::NET_INTERFACES_TOO_SMALL);
      list.interfaces.resize(ni + 4);
      list.addresses.resize(na + 8);
    }
    FAIL("the interface list kept growing");
    return list;
  }

  void print_address(const net_interface_address& a)
  {
    if (detail::ip_is_v4_mapped(a.address.address))
      note(
          "    %u.%u.%u.%u/%u", a.address.address[12], a.address.address[13],
          a.address.address[14], a.address.address[15], a.prefix_length);
    else
    {
      const uint8_t* b = a.address.address;
      note(
          "    "
          "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x/"
          "%u "
          "scope %u",
          b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11],
          b[12], b[13], b[14], b[15], a.prefix_length, a.address.scope_id);
    }
  }
} // namespace

/*****************************/
/* INTERFACES                */
/*****************************/

TEST_CASE("net: interfaces")
{
  session s;

  // Capacities 0: the sizes
  size_t ni    = 0;
  size_t na    = 0;
  const auto r = net_interfaces_query(nullptr, 0, ni, nullptr, 0, na);
  REQUIRE(r.result == net_interfaces_result::NET_INTERFACES_TOO_SMALL);
  CHECK(ni >= 1);
  CHECK(na >= 1);

  const interface_list list = query_interfaces();
  bool loopback_found       = false;
  size_t addresses_seen     = 0;
  for (const net_interface& i : list.interfaces)
  {
    note(
        "interface %u '%s' mtu %u flags 0x%x, %u addresses", i.index, i.name, i.mtu,
        static_cast<unsigned>(i.flags), i.address_count);
    CHECK(i.index != 0);
    CHECK(::memchr(i.name, '\0', sizeof(i.name)) != nullptr);
    REQUIRE(
        i.first_address + static_cast<size_t>(i.address_count)
        <= list.addresses.size());
    CHECK(i.first_address == addresses_seen); // in order, next to each other
    addresses_seen += i.address_count;

    bool has_loopback_address = false;
    for (uint32_t k = 0; k < i.address_count; ++k)
    {
      const net_interface_address& a = list.addresses[i.first_address + k];
      print_address(a);
      CHECK(a.address.port == 0);
      if (detail::ip_is_v4_mapped(a.address.address))
        CHECK(a.prefix_length <= 32);
      else
        CHECK(a.prefix_length <= 128);
      if (is_link_local(a.address))
      {
        CHECK(a.address.scope_id == i.index);
        CHECK(a.address.address[2] == 0);
        CHECK(a.address.address[3] == 0);
      }
      else
        CHECK(a.address.scope_id == 0);
      if (is_v4_loopback(a.address))
      {
        has_loopback_address = true;
        CHECK(a.prefix_length == 8);
      }
      if (is_v6_loopback(a.address))
      {
        has_loopback_address = true;
        CHECK(a.prefix_length == 128);
      }
    }
    if (has_loopback_address)
    {
      loopback_found = true;
      CHECK(net_interface_flag_has(i.flags, LOOPBACK | UP));
    }
  }
  CHECK(addresses_seen == list.addresses.size());
  CHECK(loopback_found);

  // One array too small: TOO_SMALL with the totals
  if (!list.addresses.empty())
  {
    std::vector<net_interface> interfaces(list.interfaces.size() + 8);
    std::vector<net_interface_address> addresses(list.addresses.size() - 1);
    const auto small = net_interfaces_query(
        interfaces.data(), interfaces.size(), ni, addresses.data(), addresses.size(),
        na);
    CHECK(small.result == net_interfaces_result::NET_INTERFACES_TOO_SMALL);
    CHECK(na > addresses.size());
  }
}

TEST_CASE("net: interface names and link-local scopes")
{
  // A name cut inside a two-byte character keeps whole characters only
  char name[NET_INTERFACE_NAME_SIZE];
  char source[NET_INTERFACE_NAME_SIZE + 1];
  ::memset(source, 'a', NET_INTERFACE_NAME_SIZE - 2);
  source[NET_INTERFACE_NAME_SIZE - 2] = static_cast<char>(0xc3); // "é"
  source[NET_INTERFACE_NAME_SIZE - 1] = static_cast<char>(0xa9);
  source[NET_INTERFACE_NAME_SIZE]     = '\0';
  detail::net_name_copy(name, source, NET_INTERFACE_NAME_SIZE);
  CHECK(::strlen(name) == NET_INTERFACE_NAME_SIZE - 2);
  // A name that fits is copied whole
  detail::net_name_copy(name, source + 2, NET_INTERFACE_NAME_SIZE - 2);
  CHECK(::strlen(name) == NET_INTERFACE_NAME_SIZE - 2);
  CHECK(static_cast<unsigned char>(name[NET_INTERFACE_NAME_SIZE - 3]) == 0xa9);

  // fe80:4::1 (the interface embedded, as KAME stacks store it)
  ip_endpoint a{};
  a.address[0]  = 0xfe;
  a.address[1]  = 0x80;
  a.address[3]  = 4;
  a.address[15] = 1;
  a.port        = 9;
  detail::net_address_finish(a, 4);
  CHECK(a.address[3] == 0);
  CHECK(a.scope_id == 4);
  CHECK(a.port == 0);

  // A global address has no scope
  ip_endpoint g{};
  g.address[0] = 0x20;
  g.address[1] = 0x01;
  g.address[3] = 4;
  g.scope_id   = 7;
  detail::net_address_finish(g, 4);
  CHECK(g.address[3] == 4);
  CHECK(g.scope_id == 0);
}

/*****************************/
/* CHANGE NOTIFICATIONS      */
/*****************************/

TEST_CASE("net: watches count reported changes until they end")
{
  session s;
  std::atomic<wait_word_t> a{0};
  std::atomic<wait_word_t> b{0};
  net_interfaces_watch wa{};
  net_interfaces_watch wb{};
  REQUIRE(net_interfaces_watch_begin(a, wa).ok());
  REQUIRE(net_interfaces_watch_begin(b, wb).ok());
  CHECK(wa.id != 0);
  CHECK(wa.slot != wb.slot);
  if constexpr (NET_INTERFACES_WATCH_HAS_SOCKET)
  {
    CHECK(wa.socket >= 0);
    // Nothing to read is no error
    CHECK(net_interfaces_watch_process(wa).ok());
  }

  // The OS may count real changes (Apple counts the current path once):
  // only increases are checked
  const wait_word_t a0 = a.load();
  const wait_word_t b0 = b.load();
  net_interfaces_report_change();
  CHECK(a.load() >= a0 + 1);
  CHECK(b.load() >= b0 + 1);

  // Once ended, a watch's counter is no longer touched
  net_interfaces_watch_end(wa);
  const wait_word_t a1 = a.load();
  const wait_word_t b1 = b.load();
  net_interfaces_report_change();
  CHECK(a.load() == a1);
  CHECK(b.load() >= b1 + 1);

  // A late OS callback of the ended watch finds a newer generation in its
  // slot
  std::atomic<wait_word_t> c{0};
  net_interfaces_watch wc{};
  REQUIRE(net_interfaces_watch_begin(c, wc).ok());
  CHECK(wc.slot == wa.slot);
  CHECK(wc.generation != wa.generation);
  const wait_word_t c0 = c.load();
  detail::net_watch_notify(wa.slot, wa.generation);
  CHECK(a.load() == a1);
  detail::net_watch_notify(wc.slot, wc.generation);
  CHECK(c.load() >= c0 + 1);

  net_interfaces_watch_end(wc);
  net_interfaces_watch_end(wb);
}

TEST_CASE("net: watch limit")
{
  session s;
  std::atomic<wait_word_t> counter{0};
  net_interfaces_watch watches[NET_INTERFACES_WATCH_MAX]{};
  for (net_interfaces_watch& w : watches)
    REQUIRE(net_interfaces_watch_begin(counter, w).ok());
  net_interfaces_watch extra{};
  const auto r = net_interfaces_watch_begin(counter, extra);
  CHECK(r.result == net_watch_result::NET_WATCH_TOO_MANY);
  CHECK(extra.id == 0);
  for (net_interfaces_watch& w : watches)
    net_interfaces_watch_end(w);
  // A slot is free again
  REQUIRE(net_interfaces_watch_begin(counter, extra).ok());
  net_interfaces_watch_end(extra);
}

/*****************************/
/* NAME RESOLUTION           */
/*****************************/

TEST_CASE("net: resolve")
{
  session s;
  ip_endpoint results[16];
  size_t count = 0;

  // localhost: loopback addresses only
  auto r = net_resolve("localhost", results, 16, count);
  REQUIRE(r.ok());
  REQUIRE(count >= 1);
  for (size_t i = 0; i < count; ++i)
  {
    CHECK((is_v4_loopback(results[i]) || is_v6_loopback(results[i])));
    CHECK(results[i].port == 0);
  }

  // A smaller capacity keeps the most preferred
  const ip_endpoint first = results[0];
  r                       = net_resolve("localhost", results, 1, count);
  REQUIRE(r.ok());
  CHECK(count == 1);
  CHECK(::memcmp(results[0].address, first.address, 16) == 0);
  r = net_resolve("localhost", nullptr, 0, count);
  CHECK(r.ok());
  CHECK(count == 0);

  // Literals (no NAT64 network in CI: returned as they are)
  r = net_resolve("127.0.0.1", results, 16, count);
  REQUIRE(r.ok());
  REQUIRE(count >= 1);
  CHECK(is_v4_loopback(results[0]));
  r = net_resolve("::1", results, 16, count);
  REQUIRE(r.ok());
  REQUIRE(count >= 1);
  CHECK(is_v6_loopback(results[0]));

  // .invalid never exists; without a reachable DNS server the resolver
  // may only say "try again"
  r = net_resolve("osprim-test.invalid", results, 16, count);
  note(
      "resolve osprim-test.invalid: result %d, native kind %d code %d",
      static_cast<int>(r.result), static_cast<int>(r.native_kind), r.native_code);
  CHECK(
      (r.result == net_resolve_result::NET_RESOLVE_NOT_FOUND
       || r.result == net_resolve_result::NET_RESOLVE_TEMPORARY_FAILURE));
  CHECK(count == 0);
}

/*****************************/
/* CERTIFICATES              */
/*****************************/

namespace
{
  using CR = net_certificate_result;

  const net_certificate CHAIN[] = {
      {CERTIFICATE_SERVER, sizeof(CERTIFICATE_SERVER)},
      {CERTIFICATE_INTERMEDIATE, sizeof(CERTIFICATE_INTERMEDIATE)},
  };

  net_certificate_verify_desc chain_desc(
      const char* name, long long at_seconds, bool offline = true, size_t count = 2)
  {
    net_certificate_verify_desc d{};
    d.chain       = CHAIN;
    d.count       = count;
    d.server_name = name;
    d.at          = wall_instant{at_seconds * 1000000000LL};
    d.offline     = offline;
    return d;
  }

  status<net_certificate_result> verify_noted(const net_certificate_verify_desc& d)
  {
    const auto r = net_certificate_verify(d);
    note(
        "verify '%s' at %lld s, %zu certificates%s: result %d, native kind %d code "
        "%d "
        "(0x%08x)",
        d.server_name, static_cast<long long>(d.at.ns / 1000000000LL), d.count,
        d.offline ? ", offline" : "", static_cast<int>(r.result),
        static_cast<int>(r.native_kind), r.native_code,
        static_cast<unsigned>(r.native_code));
    return r;
  }

  /// @brief What the fake verifier saw.
  struct verifier_log
  {
    int calls                    = 0;
    const net_certificate* chain = nullptr;
    size_t count                 = 0;
    const char* server_name      = nullptr;
    bool offline                 = false;
  };

  status<net_certificate_result> fake_verifier(
      void* user, const net_certificate_verify_desc& d) noexcept
  {
    auto* log = static_cast<verifier_log*>(user);
    log->calls += 1;
    log->chain       = d.chain;
    log->count       = d.count;
    log->server_name = d.server_name;
    log->offline     = d.offline;
    return {CR::NET_CERTIFICATE_REVOKED, native_error_kind::NATIVE_ERROR_NONE, 0};
  }
} // namespace

TEST_CASE("net: a certificate verifier given to initialize replaces the OS's")
{
  verifier_log log;
  init_desc desc;
  desc.certificate_verifier      = &fake_verifier;
  desc.certificate_verifier_user = &log;
  session s(desc);
  // The name is passed as given, final '.' included
  const net_certificate_verify_desc d =
      chain_desc("one.one.one.one.", CERTIFICATE_VALID_AT);
  const auto r = net_certificate_verify(d);
  CHECK(r.result == CR::NET_CERTIFICATE_REVOKED);
  CHECK(log.calls == 1);
  CHECK(log.chain == CHAIN);
  CHECK(log.count == 2);
  CHECK(log.server_name == d.server_name);
  CHECK(log.offline);
}

TEST_CASE("net: certificates verified by the OS")
{
  session s;
#if OSPRIM_OS_WINDOWS || OSPRIM_OS_APPLE
  // Online first: the OS may download the root it trusts but lacks
  // (Windows installs roots on demand); later checks are offline
  CHECK(
      verify_noted(chain_desc("one.one.one.one", CERTIFICATE_VALID_AT, false)).ok());
  CHECK(verify_noted(chain_desc("one.one.one.one", CERTIFICATE_VALID_AT)).ok());
  // A wildcard name, a final '.', IP addresses
  CHECK(verify_noted(chain_desc("x.cloudflare-dns.com", CERTIFICATE_VALID_AT)).ok());
  CHECK(verify_noted(chain_desc("one.one.one.one.", CERTIFICATE_VALID_AT)).ok());
  CHECK(verify_noted(chain_desc("1.1.1.1", CERTIFICATE_VALID_AT)).ok());
  CHECK(verify_noted(chain_desc("2606:4700:4700::1111", CERTIFICATE_VALID_AT)).ok());

  CHECK(
      verify_noted(chain_desc("example.com", CERTIFICATE_VALID_AT)).result
      == CR::NET_CERTIFICATE_NAME_MISMATCH);
  CHECK(
      verify_noted(chain_desc("8.8.8.8", CERTIFICATE_VALID_AT)).result
      == CR::NET_CERTIFICATE_NAME_MISMATCH);
  CHECK(
      verify_noted(chain_desc("one.one.one.one", CERTIFICATE_EXPIRED_AT)).result
      == CR::NET_CERTIFICATE_EXPIRED);
  CHECK(
      verify_noted(chain_desc("one.one.one.one", CERTIFICATE_NOT_YET_VALID_AT))
          .result
      == CR::NET_CERTIFICATE_EXPIRED);
  // Without its intermediate, and no network to fetch it
  CHECK(
      verify_noted(chain_desc("one.one.one.one", CERTIFICATE_VALID_AT, true, 1))
          .result
      == CR::NET_CERTIFICATE_UNTRUSTED);

  // Not a certificate
  static const unsigned char garbage[] = {0x30, 0x03, 0x01, 0x02, 0x03};
  const net_certificate bad_chain[]    = {{garbage, sizeof(garbage)}, CHAIN[1]};
  net_certificate_verify_desc bad =
      chain_desc("one.one.one.one", CERTIFICATE_VALID_AT);
  bad.chain = bad_chain;
  CHECK(verify_noted(bad).result == CR::NET_CERTIFICATE_BAD_ENCODING);
#else
  // No OS verifier
  CHECK(
      net_certificate_verify(chain_desc("one.one.one.one", CERTIFICATE_VALID_AT))
          .result
      == CR::NET_CERTIFICATE_UNSUPPORTED);
#endif
}

#if defined(OSPRIM_TEST_USER_CONFIG)
TEST_CASE("net: precondition checks (user config)")
{
  session s;
  ip_endpoint results[4];
  size_t count = 0;

  int before = osprim_test_assert_failures.load();
  (void)net_resolve("", results, 4, count);
  CHECK(osprim_test_assert_failures.load() == before + 1);

  char long_name[NET_NAME_MAX + 2];
  ::memset(long_name, 'a', NET_NAME_MAX + 1);
  long_name[NET_NAME_MAX + 1] = '\0';
  before                      = osprim_test_assert_failures.load();
  (void)net_resolve(long_name, results, 4, count);
  CHECK(osprim_test_assert_failures.load() == before + 1);

  // A certificate check without a name
  net_certificate_verify_desc unnamed = chain_desc("", CERTIFICATE_VALID_AT);
  before                              = osprim_test_assert_failures.load();
  (void)net_certificate_verify(unnamed);
  CHECK(osprim_test_assert_failures.load() == before + 1);

  if constexpr (!NET_INTERFACES_WATCH_HAS_SOCKET)
  {
    std::atomic<wait_word_t> counter{0};
    net_interfaces_watch w{};
    REQUIRE(net_interfaces_watch_begin(counter, w).ok());
    before = osprim_test_assert_failures.load();
    (void)net_interfaces_watch_process(w);
    CHECK(osprim_test_assert_failures.load() == before + 1);
    net_interfaces_watch_end(w);
  }
}
#endif
