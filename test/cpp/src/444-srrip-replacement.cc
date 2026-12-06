#include <array>
#include <catch.hpp>

#include "../replacement/srrip/srrip.h"
#include "cache.h"
#include "defaults.hpp"
#include "mocks.hpp"
#include "modules.h"

namespace
{
struct srrip_test_bypass : champsim::modules::replacement {
  using replacement::replacement;

  explicit srrip_test_bypass(champsim::modules::ModuleBuilder) {}

  void initialize_replacement() override {}
  long find_victim(uint32_t, uint64_t, long, const champsim::cache_block*, champsim::address, champsim::address addr, access_type) override
  {
    if (addr == champsim::address{0xcafebabe})
      return 1L;
    return 0L;
  }

  void update_replacement_state(uint32_t, long, long, champsim::address, champsim::address, champsim::address, access_type, bool) override {}
  void replacement_cache_fill(uint32_t, long, long, champsim::address, champsim::address, champsim::address, access_type) override {}
  void replacement_final_stats() override {}
};

champsim::modules::replacement::register_module<srrip_test_bypass> srrip_test_bypass_register("444_srrip_test_bypass");
} // namespace

TEST_CASE("SRRIP matches the performance in the published work")
{
  /*
   * Aamer Jaleel, Kevin B. Theobald, Simon C. Steely, and Joel Emer. 2010. High performance cache replacement using re-reference interval prediction (RRIP). In
   * Proceedings of the 37th annual international symposium on Computer architecture (ISCA '10). Association for Computing Machinery, New York, NY, USA, 60–71.
   * https://doi.org/10.1145/1815961.1815971
   */

  srrip_set_helper uut{4};

  uut.update(0, false); // a1
  uut.update(1, false); // a2
  uut.update(1, true);  // a2
  uut.update(0, true);  // a1
  uut.update(2, false); // b1
  uut.update(3, false); // b2

  auto victim_b3 = uut.victim();
  REQUIRE(victim_b3 == 2);
  uut.update(victim_b3, false); // b3
}

TEST_CASE("SRRIP updates RRPV on cache fill through CACHE")
{
  do_nothing_MRC mock_ll;
  to_rq_MRP mock_ul;
  CACHE uut{champsim::modules::ModuleBuilder{"444-srrip-cache", "DEFAULT_CACHE", champsim::defaults::default_l1d()}
                .add_parameter("mshr_size", static_cast<uint32_t>(8))
                .add_parameter("num_sets", static_cast<uint32_t>(1))
                .add_parameter("num_ways", static_cast<uint32_t>(2))
                .add_parameter("upper_levels", std::vector<champsim::modules::channel_module*>{&mock_ul.queues})
                .add_parameter("lower_level", static_cast<champsim::modules::channel_module*>(&mock_ll.queues))
                .add_parameter("offset_bits", champsim::data::bits{6})
                .clear_submodules("replacement")
                .add_submodule("replacement", champsim::modules::ModuleBuilder{"444-srrip-repl", "srrip"})};

  std::array<champsim::operable*, 3> elements{{&mock_ll, &mock_ul, &uut}};
  for (auto* elem : elements) {
    elem->initialize();
    elem->warmup = false;
    elem->begin_phase();
  }

  auto issue_and_drain = [&](champsim::address addr) {
    decltype(mock_ul)::request_type req;
    req.address = addr;
    req.is_translated = true;
    req.cpu = 0;
    req.type = access_type::LOAD;
    REQUIRE(mock_ul.issue(req));
    for (int i = 0; i < 100; ++i)
      for (auto* elem : elements)
        elem->_operate();
  };

  const champsim::address addr_a{0x1000};
  const champsim::address addr_b{0x2000};
  const champsim::address addr_c{0x3000};
  const champsim::address addr_d{0x4000};
  const champsim::address addr_e{0x5000};

  // Fill way 0 with A (RRPV=2) and way 1 with B (RRPV=2)
  issue_and_drain(addr_a);
  issue_and_drain(addr_b);
  REQUIRE(mock_ll.packet_count() == 2);

  // C ages [2,2] -> [3,3], evicts way 0 (A), inserts C with RRPV=2 -> [2(C), 3(B)]
  issue_and_drain(addr_c);
  REQUIRE(mock_ll.packet_count() == 3);

  // D must evict way 1 (B, RRPV=3), keeping C (RRPV=2).
  // If replacement_cache_fill does not insert at maxRRPV-1, C stays at RRPV=3 and is evicted instead.
  issue_and_drain(addr_d);
  REQUIRE(mock_ll.packet_count() == 4);

  // C must hit (promoting C to RRPV=0 -> [0(C), 2(D)])
  issue_and_drain(addr_c);
  CHECK(mock_ll.packet_count() == 4);

  // E must evict D (way 1), leaving promoted C resident
  issue_and_drain(addr_e);
  REQUIRE(mock_ll.packet_count() == 5);

  issue_and_drain(addr_c);
  CHECK(mock_ll.packet_count() == 5);
}

TEST_CASE("SRRIP ignores bypassed fills when chained with a bypass policy")
{
  constexpr uint64_t hit_latency = 2;
  constexpr uint64_t fill_latency = 2;
  do_nothing_MRC mock_ll;
  to_wq_MRP mock_ul_seed;
  to_rq_MRP mock_ul_test;
  CACHE uut{champsim::modules::ModuleBuilder{"444-srrip-bypass-cache", "DEFAULT_CACHE", champsim::defaults::default_l2c()}
                .add_parameter("mshr_size", static_cast<uint32_t>(8))
                .add_parameter("num_sets", static_cast<uint32_t>(1))
                .add_parameter("num_ways", static_cast<uint32_t>(1))
                .add_parameter("upper_levels", std::vector<champsim::modules::channel_module*>{&mock_ul_seed.queues, &mock_ul_test.queues})
                .add_parameter("lower_level", static_cast<champsim::modules::channel_module*>(&mock_ll.queues))
                .add_parameter("hit_latency", static_cast<uint64_t>(hit_latency))
                .add_parameter("fill_latency", static_cast<uint64_t>(fill_latency))
                .add_parameter("offset_bits", champsim::data::bits{})
                .clear_submodules("replacement")
                .add_submodule("replacement", champsim::modules::ModuleBuilder{"444-srrip-bypass-srrip", "srrip"})
                .add_submodule("replacement", champsim::modules::ModuleBuilder{"444-srrip-bypass-policy", "444_srrip_test_bypass"})};

  std::array<champsim::operable*, 4> elements{{&mock_ll, &uut, &mock_ul_seed, &mock_ul_test}};
  for (auto* elem : elements) {
    elem->initialize();
    elem->warmup = false;
    elem->begin_phase();
  }

  decltype(mock_ul_seed)::request_type seed;
  seed.address = champsim::address{0xdeadbeef};
  seed.cpu = 0;
  seed.type = access_type::WRITE;
  REQUIRE(mock_ul_seed.issue(seed));

  for (int i = 0; i < 100; ++i)
    for (auto* elem : elements)
      elem->_operate();

  decltype(mock_ul_test)::request_type bypassed;
  bypassed.address = champsim::address{0xcafebabe};
  bypassed.cpu = 0;
  bypassed.type = access_type::LOAD;
  bypassed.instr_id = 1;
  REQUIRE(mock_ul_test.issue(bypassed));

  for (int i = 0; i < 100; ++i)
    for (auto* elem : elements)
      elem->_operate();

  // Only the bypassed read reaches lower level; the seeded dirty line is not evicted and SRRIP does not throw.
  REQUIRE_THAT(mock_ll.addresses, Catch::Matchers::RangeEquals(std::vector{bypassed.address}));
}
