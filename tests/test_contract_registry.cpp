// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Registry authority: leases, epochs, equivocation, retention and what a full
// log, a compaction or a restart may and may not change about them.

#include "harness.hpp"
#include "tempdir.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "qosfabric/qosfabric.hpp"

using namespace qosfabric;

namespace {

constexpr std::uint64_t kNow = 1'900'000'000'000ull;

RegistryOptions options_for(const std::string& directory) {
  RegistryOptions options;
  options.directory = directory;
  return options;
}

QoSClass make_class(const std::string& id, std::uint64_t generation,
                    std::uint64_t latency_us = 1'500) {
  QoSClass value;
  value.id = QoSClassId{id};
  value.generation = Generation{generation};
  value.min_rate_bps = 1'000'000;
  value.max_latency_us = latency_us;
  value.isolation = IsolationLevel::QueueIsolated;
  value.treatment = TreatmentMode::RateLimited;
  return value;
}

Policy make_policy() {
  Policy value;
  value.id = PolicyId{"strict"};
  value.generation = Generation{1};
  value.capability_max_age_ms = 600'000;
  return value;
}

Path make_path() {
  Path value;
  value.id = PathId{"p1"};
  value.generation = Generation{1};
  PathComponent component;
  component.resource = ResourceId{"r1"};
  component.capability_generation = Generation{1};
  component.diversity_domain = DiversityDomain{"d1"};
  component.role = PathRole::Primary;
  value.components.push_back(component);
  return value;
}

ResourceCapability make_capability(std::uint64_t generation, std::uint64_t incarnation,
                                   FabricEpoch epoch, std::uint64_t now) {
  ResourceCapability value;
  value.resource = ResourceId{"r1"};
  value.generation = Generation{generation};
  value.epoch = epoch;
  value.publisher = PublisherId{"bus-1"};
  value.incarnation = PublisherIncarnation{incarnation};
  value.published_at_ms = now;
  value.expires_at_ms = now + 600'000;
  value.state = CapabilityState::Available;
  value.supported_rate_bps = 5'000'000;
  value.latency_bound_us = 500;
  value.max_isolation = IsolationLevel::QueueIsolated;
  value.max_treatment = TreatmentMode::RateLimited;
  value.diversity_domain = DiversityDomain{"d1"};
  return value;
}

ContractRequest make_request(const std::string& contract, std::uint64_t generation,
                             std::uint64_t class_generation = 0) {
  ContractRequest request;
  request.contract = QoSContractId{contract};
  request.contract_generation = Generation{generation};
  request.subject = SubjectId{"svc-a"};
  request.subject_generation = Generation{1};
  request.class_id = QoSClassId{"net.voice"};
  request.class_generation = Generation{class_generation};
  request.path = PathId{"p1"};
  request.policy = PolicyId{"strict"};
  request.priority = PriorityClassId{"gold"};
  request.priority_generation = Generation{1};
  request.request_ms = kNow;
  return request;
}

Result<PublisherLease> claim(Registry& registry, std::uint64_t incarnation,
                             std::uint64_t ttl_ms = 60'000) {
  return registry.RegisterPublisher(PublisherId{"bus-1"}, PublisherIncarnation{incarnation},
                                    BootId::generate(), ttl_ms, "agent");
}

std::string log_path(const std::string& directory) { return directory + "/WAL.qwl"; }

std::uint64_t log_size(const std::string& directory) {
  const auto bytes = read_file(log_path(directory), std::size_t{128} << 20);
  return bytes ? static_cast<std::uint64_t>(bytes->size()) : 0;
}

// Appends records to a log as a registry that wrote them earlier left them,
// without waiting for the device for each of them.
bool append_records(const std::string& directory, RecordType type,
                    const std::vector<std::vector<std::uint8_t>>& payloads) {
  std::uint64_t sequence = 0;
  {
    StoreOptions options;
    options.directory = directory;
    const auto store = Store::Open(options);
    if (!store) {
      return false;
    }
    sequence = (*store)->last_sequence().value();
  }
  auto log = read_file(log_path(directory), std::size_t{128} << 20);
  if (!log) {
    return false;
  }
  for (const std::vector<std::uint8_t>& payload : payloads) {
    ByteWriter body(limits::kMaxWalRecordBytes);
    body.u16(1);
    body.u16(static_cast<std::uint16_t>(type));
    body.u8(0);
    body.u64(++sequence);
    body.u64(0);
    body.u32(static_cast<std::uint32_t>(payload.size()));
    body.raw(payload.data(), payload.size());
    ByteWriter header;
    header.u32(static_cast<std::uint32_t>(body.data().size()));
    header.u32(crc32c(body.data().data(), body.data().size()));
    if (!body.ok() || !header.ok()) {
      return false;
    }
    log->insert(log->end(), header.data().begin(), header.data().end());
    log->insert(log->end(), body.data().begin(), body.data().end());
  }
  return write_file_atomic(log_path(directory), *log).has_value();
}

std::vector<std::uint8_t> encoded(const ContractDecision& decision) {
  ByteWriter writer;
  canonical_encode(decision, writer);
  return writer.data();
}

ContractDecision make_decision(const std::string& contract, std::uint64_t generation,
                               std::uint64_t decided_at_ms) {
  ContractDecision decision;
  decision.contract = QoSContractId{contract};
  decision.contract_generation = Generation{generation};
  decision.outcome = Outcome::Rejected;
  decision.decided_at_ms = decided_at_ms;
  decision.primary_reason = "policy definition is absent from the registry";
  return decision;
}

// Bytes the log grows by for each step of a registry, measured once so that a
// budget can be placed exactly in the middle of the next one.
struct LogSteps {
  bool ok{false};
  std::uint64_t used{0};
  std::uint64_t open{0};
  std::uint64_t registration{0};
  std::uint64_t decision{0};
  std::uint64_t close{0};
};

LogSteps measure_steps(const std::string& directory) {
  LogSteps steps;
  {
    auto registry = Registry::Open(options_for(directory));
    if (!registry) {
      return steps;
    }
    (*registry)->set_now_millis(kNow);
    if (!claim(**registry, 1) || !(*registry)->Evaluate(make_request("c1", 1)) ||
        !(*registry)->Close()) {
      return steps;
    }
  }
  const std::uint64_t before = log_size(directory);
  auto registry = Registry::Open(options_for(directory));
  if (!registry) {
    return steps;
  }
  (*registry)->set_now_millis(kNow);
  const std::uint64_t opened = log_size(directory);
  if (!claim(**registry, 2)) {
    return steps;
  }
  const std::uint64_t registered = log_size(directory);
  if (!(*registry)->Evaluate(make_request("c1", 1))) {
    return steps;
  }
  const std::uint64_t decided = log_size(directory);
  if (!(*registry)->Close()) {
    return steps;
  }
  steps.used = log_size(directory);
  steps.open = opened - before;
  steps.registration = registered - opened;
  steps.decision = decided - registered;
  steps.close = steps.used - decided;
  steps.ok = true;
  return steps;
}

const AuthorityEntry* authority_of(const ContractDecision& decision,
                                   AuthorityEntry::Dimension dimension) {
  for (const AuthorityEntry& entry : decision.authority) {
    if (entry.dimension == dimension) {
      return &entry;
    }
  }
  return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// Leases
// ---------------------------------------------------------------------------
QOS_TEST(expired_lease_cannot_publish_on_the_running_clock) {
  qostest::TempDir directory("contract-lease-clock");
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  const auto lease = claim(**registry, 1, 1);
  QOS_REQUIRE(lease.has_value());
  while (system_now_millis() <= lease->expires_at_ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  QOS_CHECK(!(*registry)->FindLease(PublisherId{"bus-1"}).has_value());
  QOS_CHECK_EQ((*registry)->counts().live_leases, std::size_t{0});
  const auto published = (*registry)->PublishCapability(
      make_capability(1, 1, (*registry)->current_epoch(), system_now_millis()));
  QOS_CHECK(!published.has_value());
  QOS_CHECK_EQ(published.code(), ErrorCode::Unauthorized);
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(expired_lease_stays_expired_when_the_clock_goes_back) {
  qostest::TempDir directory("contract-lease-rewind");
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  QOS_REQUIRE(claim(**registry, 1).has_value());
  (*registry)->set_now_millis(kNow + 59'999);
  QOS_CHECK_EQ((*registry)->counts().live_leases, std::size_t{1});
  // Expired at the exact instant.
  (*registry)->set_now_millis(kNow + 60'000);
  QOS_CHECK(!(*registry)->FindLease(PublisherId{"bus-1"}).has_value());
  QOS_CHECK_EQ((*registry)->counts().live_leases, std::size_t{0});
  (*registry)->set_now_millis(kNow);
  QOS_CHECK(!(*registry)->FindLease(PublisherId{"bus-1"}).has_value());
  const auto published =
      (*registry)->PublishCapability(make_capability(1, 1, (*registry)->current_epoch(), kNow));
  QOS_CHECK_EQ(published.code(), ErrorCode::Unauthorized);
  QOS_REQUIRE((*registry)->Close().has_value());
}

// ---------------------------------------------------------------------------
// A log at its budget
// ---------------------------------------------------------------------------
QOS_TEST(nearly_full_log_accepts_a_newer_incarnation) {
  qostest::TempDir directory("contract-full-lease");
  const LogSteps steps = measure_steps(directory.path());
  QOS_REQUIRE(steps.ok);
  RegistryOptions options = options_for(directory.path());
  // The second registration finds room for its intent but not for its commit.
  options.max_wal_bytes = steps.used + steps.open + 2 * steps.registration - 1;
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  QOS_REQUIRE(claim(**registry, 3).has_value());
  const auto renewed = claim(**registry, 4);
  QOS_CHECK(renewed.has_value());
  const auto live = (*registry)->FindLease(PublisherId{"bus-1"});
  QOS_REQUIRE(live.has_value());
  QOS_CHECK_EQ(live->incarnation.value(), 4ull);
  QOS_CHECK_EQ((*registry)->highest_incarnation(PublisherId{"bus-1"}).value(), 4ull);
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(nearly_full_log_keeps_the_recorded_decision) {
  qostest::TempDir directory("contract-full-decision");
  const LogSteps steps = measure_steps(directory.path());
  QOS_REQUIRE(steps.ok);
  RegistryOptions options = options_for(directory.path());
  options.max_wal_bytes = steps.used + steps.open + steps.decision - 1;
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  QOS_CHECK((*registry)->Evaluate(make_request("c1", 1)).has_value());
  QOS_CHECK((*registry)->GetDecision(QoSContractId{"c1"}, Generation{1}).has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(full_log_does_not_lock_the_registry_out) {
  qostest::TempDir directory("contract-full-open");
  const LogSteps steps = measure_steps(directory.path());
  QOS_REQUIRE(steps.ok);
  RegistryOptions options = options_for(directory.path());
  options.max_wal_bytes = steps.used + steps.open - 1;
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK_EQ((*registry)->current_epoch().value(), 3ull);
  QOS_CHECK_EQ((*registry)->highest_incarnation(PublisherId{"bus-1"}).value(), 2ull);
  QOS_CHECK_EQ(claim(**registry, 2).code(), ErrorCode::Fenced);
  QOS_CHECK(claim(**registry, 3).has_value());
  QOS_CHECK((*registry)->AdvanceEpoch("handover").has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(full_log_still_takes_the_shutdown_marker) {
  qostest::TempDir directory("contract-full-close");
  const LogSteps steps = measure_steps(directory.path());
  QOS_REQUIRE(steps.ok);
  RegistryOptions options = options_for(directory.path());
  options.max_wal_bytes = steps.used + steps.open + steps.close - 1;
  {
    auto registry = Registry::Open(options);
    QOS_REQUIRE(registry.has_value());
    QOS_CHECK((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK((*registry)->recovery().opened_clean);
  QOS_REQUIRE((*registry)->Close().has_value());
}

// ---------------------------------------------------------------------------
// Equivocation
// ---------------------------------------------------------------------------
QOS_TEST(equivocated_definition_stays_in_conflict_behind_many_others) {
  qostest::TempDir directory("contract-conflict-budget");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 1), "a").has_value());
    QOS_REQUIRE((*registry)->PublishPolicy(make_policy(), "a").has_value());
    QOS_REQUIRE((*registry)->PublishPath(make_path(), "a").has_value());
    QOS_CHECK_EQ((*registry)->PublishClass(make_class("net.voice", 1, 999), "b").code(),
                 ErrorCode::Conflict);
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  // 300 further contradictions about one other definition.
  std::vector<std::vector<std::uint8_t>> records;
  for (std::uint64_t i = 0; i < 300; ++i) {
    const Digest256 challenger = sha256(std::to_string(i));
    ByteWriter writer;
    writer.u8(static_cast<std::uint8_t>(ConflictMarker::Scope::Class));
    writer.str("net.video");
    writer.u64(1);
    writer.raw(sha256("net.video").bytes().data(), Digest256::kBytes);
    writer.raw(challenger.bytes().data(), Digest256::kBytes);
    writer.u64(1);
    writer.str("two different definitions");
    records.push_back(writer.data());
  }
  QOS_REQUIRE(append_records(directory.path(), RecordType::ConflictRecord, records));
  for (int round = 0; round < 2; ++round) {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    const auto decision = (*registry)->Evaluate(make_request("c1", 1));
    QOS_REQUIRE(decision.has_value());
    QOS_CHECK(decision->outcome == Outcome::Conflict);
    QOS_CHECK((*registry)->conflicts().size() <= std::size_t{257});
    QOS_REQUIRE((*registry)->Compact().has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
}

QOS_TEST(different_content_at_an_older_generation_is_equivocation) {
  qostest::TempDir directory("contract-conflict-older");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 1), "a").has_value());
    QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 2), "a").has_value());
    QOS_REQUIRE((*registry)->PublishPolicy(make_policy(), "a").has_value());
    QOS_REQUIRE((*registry)->PublishPath(make_path(), "a").has_value());
    // Identical content at a superseded generation is only stale.
    QOS_CHECK_EQ((*registry)->PublishClass(make_class("net.voice", 1), "b").code(),
                 ErrorCode::Stale);
    QOS_CHECK((*registry)->conflicts().empty());
    // The same contradiction asserted twice is one piece of evidence.
    for (int attempt = 0; attempt < 2; ++attempt) {
      QOS_CHECK_EQ((*registry)->PublishClass(make_class("net.voice", 1, 999), "b").code(),
                   ErrorCode::Conflict);
    }
    QOS_CHECK_EQ((*registry)->conflicts().size(), std::size_t{1});
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  // Only what depends on the contradicted generation is in conflict.
  const auto pinned = (*registry)->Evaluate(make_request("c1", 1, 1));
  QOS_REQUIRE(pinned.has_value());
  QOS_CHECK(pinned->outcome == Outcome::Conflict);
  const auto current = (*registry)->Evaluate(make_request("c2", 1));
  QOS_REQUIRE(current.has_value());
  QOS_CHECK(current->outcome != Outcome::Conflict);
  QOS_REQUIRE((*registry)->Close().has_value());
}

// ---------------------------------------------------------------------------
// Retention, compaction and replay
// ---------------------------------------------------------------------------
QOS_TEST(wide_generation_window_survives_compaction) {
  qostest::TempDir directory("contract-window");
  RegistryOptions options = options_for(directory.path());
  options.max_generations_per_id = 20;
  {
    auto registry = Registry::Open(options);
    QOS_REQUIRE(registry.has_value());
    for (std::uint64_t generation = 1; generation <= 12; ++generation) {
      QOS_REQUIRE(
          (*registry)->PublishClass(make_class("net.voice", generation), "a").has_value());
    }
    QOS_REQUIRE((*registry)->Compact().has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK((*registry)->GetClass(QoSClassId{"net.voice"}, Generation{1}).has_value());
  QOS_CHECK((*registry)->GetClass(QoSClassId{"net.voice"}, Generation{12}).has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(superseded_generation_is_stale_also_after_retention_dropped_it) {
  qostest::TempDir directory("contract-superseded");
  RegistryOptions options = options_for(directory.path());
  options.max_generations_per_id = 2;
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  QOS_REQUIRE((*registry)->PublishPolicy(make_policy(), "a").has_value());
  QOS_REQUIRE((*registry)->PublishPath(make_path(), "a").has_value());
  QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 1), "a").has_value());
  QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 2), "a").has_value());
  const auto retained = (*registry)->Evaluate(make_request("c1", 1, 1));
  QOS_REQUIRE(retained.has_value());
  QOS_CHECK(retained->outcome == Outcome::Stale);
  for (std::uint64_t generation = 3; generation <= 6; ++generation) {
    QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", generation), "a").has_value());
  }
  QOS_REQUIRE(!(*registry)->GetClass(QoSClassId{"net.voice"}, Generation{1}).has_value());
  const auto dropped = (*registry)->Evaluate(make_request("c1", 2, 1));
  QOS_REQUIRE(dropped.has_value());
  QOS_CHECK(dropped->outcome == Outcome::Stale);
  // A generation that never existed is absent.
  const auto absent = (*registry)->Evaluate(make_request("c1", 3, 9));
  QOS_REQUIRE(absent.has_value());
  QOS_CHECK(absent->outcome == Outcome::Rejected);
  // The path leads over a resource whose capability is equivocated.
  QOS_REQUIRE(claim(**registry, 1).has_value());
  const FabricEpoch epoch = (*registry)->current_epoch();
  QOS_REQUIRE((*registry)->PublishCapability(make_capability(1, 1, epoch, kNow)).has_value());
  ResourceCapability other = make_capability(1, 1, epoch, kNow);
  other.latency_bound_us = 700;
  QOS_CHECK_EQ((*registry)->PublishCapability(other).code(), ErrorCode::Conflict);
  const auto contradicted = (*registry)->Evaluate(make_request("c1", 4, 1));
  QOS_REQUIRE(contradicted.has_value());
  QOS_CHECK(contradicted->outcome == Outcome::Conflict);
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(many_generations_of_one_contract_do_not_lock_the_registry_out) {
  qostest::TempDir directory("contract-decision-generations");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  constexpr std::uint64_t kDecisions = limits::kMaxDecisionsRetained + 4;
  std::vector<std::vector<std::uint8_t>> records;
  for (std::uint64_t i = 1; i <= kDecisions; ++i) {
    records.push_back(encoded(make_decision("c1", i, kNow + i)));
  }
  QOS_REQUIRE(append_records(directory.path(), RecordType::RecordDecision, records));
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_CHECK_EQ((*registry)->counts().decisions, limits::kMaxDecisionsRetained);
    QOS_REQUIRE((*registry)->Compact().has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK((*registry)->GetDecision(QoSContractId{"c1"}, Generation{kDecisions}).has_value());
  QOS_CHECK(!(*registry)->GetDecision(QoSContractId{"c1"}, Generation{1}).has_value());
  const auto contracts = (*registry)->list_contracts();
  QOS_REQUIRE(contracts.has_value());
  QOS_CHECK_EQ(contracts->size(), std::size_t{1});
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(retention_drops_the_oldest_decision_also_after_a_compaction) {
  qostest::TempDir directory("contract-decision-order");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  // The later a decision was made, the earlier its contract sorts.
  constexpr std::uint64_t kDecisions = limits::kMaxDecisionsRetained;
  const auto contract = [](std::uint64_t i) { return "c" + std::to_string(99'999 - i); };
  std::vector<std::vector<std::uint8_t>> records;
  for (std::uint64_t i = 0; i < kDecisions; ++i) {
    records.push_back(encoded(make_decision(contract(i), 1, kNow + i)));
  }
  QOS_REQUIRE(append_records(directory.path(), RecordType::RecordDecision, records));
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Compact().has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow + kDecisions);
  QOS_REQUIRE((*registry)->Evaluate(make_request("later", 1)).has_value());
  QOS_CHECK_EQ((*registry)->counts().decisions, limits::kMaxDecisionsRetained);
  QOS_CHECK(
      (*registry)->GetDecision(QoSContractId{contract(kDecisions - 1)}, Generation{1}).has_value());
  QOS_CHECK(!(*registry)->GetDecision(QoSContractId{contract(0)}, Generation{1}).has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(decisions_beyond_the_snapshot_budget_do_not_stop_compaction) {
  qostest::TempDir directory("contract-snapshot-budget");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  // Decisions as large as those for paths of 256 components.
  ContractDecision large = make_decision("c", 1, kNow);
  for (std::size_t i = 0; i < limits::kMaxPathComponents; ++i) {
    ResourceAssessment resource;
    resource.resource = ResourceId{std::string(limits::kMaxIdentifierLen, 'r')};
    resource.diversity_domain = DiversityDomain{std::string(limits::kMaxIdentifierLen, 'd')};
    resource.reason = std::string(limits::kMaxReasonLen, 'x');
    large.resources.push_back(resource);
  }
  for (std::size_t i = 0; i < limits::kMaxAuthorityEntries; ++i) {
    AuthorityEntry entry;
    entry.id = std::string(limits::kMaxIdentifierLen, 'a');
    entry.digest_hex = std::string(64, '0');
    entry.source = std::string(limits::kMaxOriginLen, 's');
    large.authority.push_back(entry);
  }
  const std::size_t each = encoded(large).size();
  const std::uint64_t half = (std::uint64_t{40} << 20) / each;
  std::uint64_t written = 0;
  for (int round = 0; round < 2; ++round) {
    std::vector<std::vector<std::uint8_t>> records;
    for (std::uint64_t i = 0; i < half; ++i) {
      ++written;
      large.contract_generation = Generation{written};
      large.decided_at_ms = kNow + written;
      records.push_back(encoded(large));
    }
    QOS_REQUIRE(append_records(directory.path(), RecordType::RecordDecision, records));
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Compact().has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK((*registry)->GetDecision(QoSContractId{"c"}, Generation{written}).has_value());
  QOS_CHECK((*registry)->PublishClass(make_class("net.voice", 1), "a").has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
}

QOS_TEST(repeated_publication_replaces_the_one_reported_as_failed) {
  qostest::TempDir directory("contract-repeated-commit");
  {
    StoreOptions options;
    options.directory = directory.path();
    const auto store = Store::Open(options);
    QOS_REQUIRE(store.has_value());
    // The first commit reached the device although its flush was reported as
    // failed; the publication was then repeated with other content.
    for (const std::uint64_t latency : {std::uint64_t{1'500}, std::uint64_t{900}}) {
      const QoSClass value = make_class("net.voice", 1, latency);
      ByteWriter writer;
      canonical_encode(value, writer);
      const auto staged = (*store)->Stage(RecordType::PublishClass, writer.data());
      QOS_REQUIRE(staged.has_value());
      QOS_REQUIRE((*store)->Commit(*staged, compute_digest(value)).has_value());
    }
    QOS_REQUIRE((*store)->Close().has_value());
  }
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  const auto latest = (*registry)->LatestClass(QoSClassId{"net.voice"});
  QOS_REQUIRE(latest.has_value());
  QOS_CHECK_EQ(latest->max_latency_us.value_or(0), 900ull);
  const auto pinned = (*registry)->GetClass(QoSClassId{"net.voice"}, Generation{1});
  QOS_REQUIRE(pinned.has_value());
  QOS_CHECK_EQ(pinned->max_latency_us.value_or(0), 900ull);
  QOS_REQUIRE((*registry)->Close().has_value());
}

// ---------------------------------------------------------------------------
// Provenance
// ---------------------------------------------------------------------------
QOS_TEST(authority_names_who_published_also_after_a_restart) {
  qostest::TempDir directory("contract-provenance");
  std::uint64_t sequence = 0;
  for (int round = 0; round < 2; ++round) {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    if (round == 0) {
      const auto published =
          (*registry)->PublishClass(make_class("net.voice", 1), "publisher-a");
      QOS_REQUIRE(published.has_value());
      sequence = published->sequence.value();
      QOS_REQUIRE((*registry)->PublishPolicy(make_policy(), "operator").has_value());
      QOS_REQUIRE((*registry)->PublishPath(make_path(), "planner").has_value());
      QOS_REQUIRE(claim(**registry, 1).has_value());
      QOS_REQUIRE((*registry)
                      ->PublishCapability(
                          make_capability(1, 1, (*registry)->current_epoch(), kNow))
                      .has_value());
    }
    const auto klass = (*registry)->LatestClass(QoSClassId{"net.voice"});
    QOS_REQUIRE(klass.has_value());
    QOS_CHECK_EQ(klass->provenance.origin(), std::string("publisher-a"));
    QOS_CHECK_EQ(klass->provenance.sequence().value(), sequence);
    const auto capability = (*registry)->LatestCapability(ResourceId{"r1"});
    QOS_REQUIRE(capability.has_value());
    QOS_CHECK_EQ(capability->provenance.origin(), std::string("bus-1"));
    const auto decision = (*registry)->Evaluate(make_request("c1", 1));
    QOS_REQUIRE(decision.has_value());
    const AuthorityEntry* entry = authority_of(*decision, AuthorityEntry::Dimension::Policy);
    QOS_REQUIRE(entry != nullptr);
    QOS_CHECK_EQ(entry->source, std::string("operator"));
    QOS_REQUIRE((*registry)->Close().has_value());
  }
}

// ---------------------------------------------------------------------------
// Registries without authority
// ---------------------------------------------------------------------------
QOS_TEST(observational_registry_refuses_every_change) {
  qostest::TempDir directory("contract-observer");
  {
    auto registry = Registry::Open(options_for(directory.path()));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  RegistryOptions observational = options_for(directory.path());
  observational.claim_authority = false;
  {
    auto registry = Registry::Open(observational);
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    QOS_CHECK_EQ((*registry)->PublishClass(make_class("net.voice", 1), "a").code(),
                 ErrorCode::Unauthorized);
    QOS_CHECK_EQ(claim(**registry, 1).code(), ErrorCode::Unauthorized);
    QOS_CHECK_EQ((*registry)->Evaluate(make_request("c1", 1)).code(), ErrorCode::Unauthorized);
    QOS_CHECK_EQ((*registry)->AdvanceEpoch("observer").code(), ErrorCode::Unauthorized);
    QOS_CHECK_EQ((*registry)->Compact().code(), ErrorCode::Unauthorized);
    QOS_CHECK((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(observational);
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK_EQ((*registry)->current_epoch().value(), 1ull);
  QOS_CHECK_EQ((*registry)->counts().classes, std::size_t{0});
  QOS_CHECK_EQ((*registry)->counts().publishers, std::size_t{0});
  QOS_CHECK((*registry)->Close().has_value());
}

QOS_TEST(closed_registry_does_not_compact_the_store) {
  qostest::TempDir directory("contract-closed");
  auto registry = Registry::Open(options_for(directory.path()));
  QOS_REQUIRE(registry.has_value());
  QOS_REQUIRE((*registry)->PublishClass(make_class("net.voice", 1), "a").has_value());
  QOS_REQUIRE((*registry)->Close().has_value());
  const std::uint64_t size = log_size(directory.path());
  QOS_CHECK_EQ((*registry)->Compact().code(), ErrorCode::ShuttingDown);
  QOS_CHECK_EQ((*registry)->PublishClass(make_class("net.voice", 2), "a").code(),
               ErrorCode::ShuttingDown);
  QOS_CHECK_EQ(log_size(directory.path()), size);
}
