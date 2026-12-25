// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Promises of the README and of the engine and decision headers, one case each.

#include "harness.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "qosfabric/qosfabric.hpp"

using namespace qosfabric;

namespace {

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

ResourceCapability capability_of(const std::string& resource, const std::string& domain) {
  ResourceCapability value;
  value.resource = ResourceId{resource};
  value.generation = Generation{1};
  value.epoch = FabricEpoch{1};
  value.publisher = PublisherId{"bus"};
  value.incarnation = PublisherIncarnation{1};
  value.published_at_ms = kNow - 1'000;
  value.expires_at_ms = kNow + 600'000;
  value.state = CapabilityState::Available;
  value.supported_rate_bps = 2'000'000;
  value.latency_bound_us = 600;
  value.jitter_bound_us = 80;
  value.loss_ppm = 20;
  value.max_isolation = IsolationLevel::ResourceIsolated;
  value.max_treatment = TreatmentMode::StrictPriorityLowLatency;
  value.max_priority_rank = 8;
  value.diversity_domain = DiversityDomain{domain};
  value.digest = compute_digest(value);
  return value;
}

Reservation reservation_of(const std::string& resource) {
  Reservation value;
  value.resource = ResourceId{resource};
  value.generation = Generation{1};
  value.class_id = QoSClassId{"voice"};
  value.class_generation = Generation{1};
  value.reserved_min_rate_bps = 1'500'000;
  value.epoch = FabricEpoch{1};
  value.publisher = PublisherId{"bus"};
  value.incarnation = PublisherIncarnation{1};
  value.expires_at_ms = kNow + 100'000;
  value.digest = compute_digest(value);
  return value;
}

// A clean SUPPORTED contract over components r1, r2, ... in domains d1, d2, ...
EvaluationInputs clean_inputs(std::size_t components = 2) {
  EvaluationInputs inputs;
  inputs.klass.id = QoSClassId{"voice"};
  inputs.klass.generation = Generation{1};
  inputs.klass.min_rate_bps = 1'000'000;
  inputs.klass.max_latency_us = 1'500;
  inputs.klass.max_jitter_us = 200;
  inputs.klass.max_loss_ppm = 100;
  inputs.klass.isolation = IsolationLevel::QueueIsolated;
  inputs.klass.treatment = TreatmentMode::RateLimited;
  inputs.klass.min_priority_rank = 3;
  inputs.klass.published_epoch = FabricEpoch{1};
  inputs.klass.digest = compute_digest(inputs.klass);

  inputs.policy.id = PolicyId{"strict"};
  inputs.policy.generation = Generation{1};
  inputs.policy.degrade_permitted = true;
  inputs.policy.max_relaxation_ppm = 200'000;
  inputs.policy.max_stale_epochs = 1;
  inputs.policy.capability_max_age_ms = 600'000;
  inputs.policy.published_epoch = FabricEpoch{1};
  inputs.policy.digest = compute_digest(inputs.policy);

  inputs.path.id = PathId{"p1"};
  inputs.path.generation = Generation{1};
  inputs.path.fixed_latency_us = 100;
  inputs.path.epoch = FabricEpoch{1};
  for (std::size_t i = 1; i <= components; ++i) {
    PathComponent component;
    component.resource = ResourceId{"r" + std::to_string(i)};
    component.capability_generation = Generation{1};
    component.diversity_domain = DiversityDomain{"d" + std::to_string(i)};
    inputs.path.components.push_back(component);
    inputs.capabilities.push_back(
        capability_of(component.resource.str(), component.diversity_domain.str()));
    inputs.reservations.push_back(std::nullopt);
  }
  inputs.path.digest = compute_digest(inputs.path);

  inputs.request.contract = QoSContractId{"c1"};
  inputs.request.contract_generation = Generation{1};
  inputs.request.subject = SubjectId{"svc-a"};
  inputs.request.subject_generation = Generation{1};
  inputs.request.class_id = inputs.klass.id;
  inputs.request.class_generation = Generation{1};
  inputs.request.path = inputs.path.id;
  inputs.request.path_generation = Generation{1};
  inputs.request.policy = inputs.policy.id;
  inputs.request.policy_generation = Generation{1};
  inputs.request.priority = PriorityClassId{"gold"};
  inputs.request.priority_generation = Generation{1};
  inputs.request.observed_epoch = FabricEpoch{1};
  inputs.request.request_ms = kNow;

  inputs.current_epoch = FabricEpoch{1};
  inputs.now_ms = kNow;
  inputs.evaluator = "contract-test";
  return inputs;
}

EvaluationInputs reserved_inputs() {
  EvaluationInputs inputs = clean_inputs();
  inputs.klass.requires_reservation = true;
  inputs.reservations = {reservation_of("r1"), reservation_of("r2")};
  return inputs;
}

void permit_degradation(EvaluationInputs& inputs, std::uint32_t window_ppm) {
  inputs.klass.allow_degrade = true;
  inputs.klass.degrade_max_relaxation_ppm = window_ppm;
  inputs.policy.degrade_permitted = true;
  inputs.policy.max_relaxation_ppm = window_ppm;
}

ContractDecision decide(const EvaluationInputs& inputs) {
  auto decision = evaluate(inputs);
  if (!decision.has_value()) {
    QOS_CHECK(decision.has_value());
    return ContractDecision{};
  }
  return std::move(decision).value();
}

std::string outcome_of(const EvaluationInputs& inputs) { return to_string(decide(inputs).outcome); }

ConflictMarker marker_for(ConflictMarker::Scope scope, const std::string& id,
                          std::uint64_t generation) {
  ConflictMarker marker;
  marker.scope = scope;
  marker.id = id;
  marker.generation = Generation{generation};
  marker.incumbent_digest = sha256("a");
  marker.challenger_digest = sha256("b");
  marker.epoch = FabricEpoch{1};
  return marker;
}

bool names(const ContractDecision& decision, AuthorityEntry::Dimension dimension) {
  return std::any_of(decision.authority.begin(), decision.authority.end(),
                     [&](const AuthorityEntry& entry) { return entry.dimension == dimension; });
}

std::string name_of(const std::optional<ResourceId>& resource) {
  return resource.has_value() ? resource->str() : std::string("(none)");
}

}  // namespace

// "A definitive negative from one required component is conclusive, so
// UNSUPPORTED dominates UNKNOWN."
QOS_TEST(definitive_shortfall_outranks_missing_evidence) {
  QOS_REQUIRE(outcome_of(clean_inputs()) == "SUPPORTED");

  EvaluationInputs rate = clean_inputs();
  rate.capabilities[0]->supported_rate_bps = 1;
  rate.capabilities[1].reset();
  const ContractDecision decision = decide(rate);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("UNSUPPORTED"));
  QOS_REQUIRE(decision.binding_obligation.has_value());
  QOS_CHECK(*decision.binding_obligation == ObligationKind::MinRate);
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r1"));
  // The end-to-end value itself stays unknown.
  QOS_REQUIRE(decision.find(ObligationKind::MinRate) != nullptr);
  QOS_CHECK(!decision.find(ObligationKind::MinRate)->composed_value.has_value());

  EvaluationInputs latency = clean_inputs();
  latency.capabilities[0]->latency_bound_us.reset();
  latency.capabilities[1]->latency_bound_us = 1'401;
  QOS_CHECK_EQ(outcome_of(latency), std::string("UNSUPPORTED"));

  EvaluationInputs loss = clean_inputs();
  loss.capabilities[0]->loss_ppm = 101;
  loss.capabilities[1]->loss_ppm.reset();
  QOS_CHECK_EQ(outcome_of(loss), std::string("UNSUPPORTED"));

  EvaluationInputs isolation = clean_inputs();
  isolation.capabilities[0]->max_isolation = IsolationLevel::None;
  isolation.capabilities[1].reset();
  QOS_CHECK_EQ(outcome_of(isolation), std::string("UNSUPPORTED"));

  EvaluationInputs state = clean_inputs();
  state.capabilities[0]->state = CapabilityState::Degraded;
  state.capabilities[1].reset();
  QOS_CHECK_EQ(outcome_of(state), std::string("UNSUPPORTED"));

  // What the missing component could still decide stays unknown.
  EvaluationInputs open = clean_inputs();
  open.capabilities[1].reset();
  QOS_CHECK_EQ(outcome_of(open), std::string("UNKNOWN"));
  EvaluationInputs relaxed = clean_inputs();
  permit_degradation(relaxed, 100'000);
  relaxed.capabilities[0]->supported_rate_bps = 950'000;
  relaxed.capabilities[1].reset();
  QOS_CHECK_EQ(outcome_of(relaxed), std::string("UNKNOWN"));
}

// "Structural obligations are never relaxable: they cannot be silently dropped."
QOS_TEST(full_predicate_lists_keep_every_obligation) {
  EvaluationInputs inputs = clean_inputs();
  for (std::size_t i = 0; i < limits::kMaxRequiredPredicates; ++i) {
    inputs.klass.required_predicates.emplace_back("class" + std::to_string(i));
    inputs.policy.required_predicates.emplace_back("policy" + std::to_string(i));
  }
  const auto derived = derive_obligations(inputs.klass, inputs.policy);
  QOS_REQUIRE(derived.has_value());
  std::size_t predicates = 0;
  bool state = false;
  for (const ObligationAssessment& item : *derived) {
    predicates += item.kind == ObligationKind::Predicate ? 1u : 0u;
    state = state || item.kind == ObligationKind::ResourceState;
  }
  QOS_CHECK_EQ(predicates, 2 * limits::kMaxRequiredPredicates);
  QOS_CHECK(state);

  // A degraded resource without permission is a definitive negative here too.
  inputs.capabilities[0]->state = CapabilityState::Degraded;
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("UNSUPPORTED"));
  QOS_CHECK_EQ(decision.obligations.size(), derived->size());

  ByteWriter writer;
  canonical_encode(decision, writer);
  QOS_REQUIRE(writer.ok());
  ByteReader reader(writer.data());
  ContractDecision decoded;
  QOS_REQUIRE(canonical_decode(reader, decoded).has_value());
  QOS_CHECK(compute_decision_digest(decoded) == decision.decision_digest);
}

// STALE is superseded or expired evidence, UNKNOWN is absent evidence.
QOS_TEST(expired_or_superseded_reservation_is_stale) {
  QOS_REQUIRE(outcome_of(reserved_inputs()) == "SUPPORTED");

  EvaluationInputs expired = reserved_inputs();
  expired.reservations[1]->expires_at_ms = kNow - 1;
  const ContractDecision decision = decide(expired);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("STALE"));
  QOS_REQUIRE(decision.binding_obligation.has_value());
  QOS_CHECK(*decision.binding_obligation == ObligationKind::Reservation);
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r2"));

  EvaluationInputs superseded = reserved_inputs();
  superseded.klass.generation = Generation{2};
  superseded.request.class_generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(superseded), std::string("STALE"));

  EvaluationInputs old_epoch = reserved_inputs();
  old_epoch.current_epoch = FabricEpoch{3};
  old_epoch.request.observed_epoch = FabricEpoch{3};
  for (auto& item : old_epoch.capabilities) {
    item->epoch = FabricEpoch{3};
  }
  QOS_CHECK_EQ(outcome_of(old_epoch), std::string("STALE"));

  EvaluationInputs absent = reserved_inputs();
  absent.reservations[1].reset();
  QOS_CHECK_EQ(outcome_of(absent), std::string("UNKNOWN"));
}

QOS_TEST(reservation_of_another_resource_is_no_commitment) {
  EvaluationInputs inputs = reserved_inputs();
  inputs.reservations[1] = reservation_of("r9");
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("UNKNOWN"));
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r2"));
}

// Evidence ends at its expiry instant, like a publisher lease.
QOS_TEST(evidence_ends_at_its_expiry_instant) {
  EvaluationInputs capability = clean_inputs();
  capability.capabilities[0]->expires_at_ms = kNow + 1;
  QOS_CHECK_EQ(outcome_of(capability), std::string("SUPPORTED"));
  capability.capabilities[0]->expires_at_ms = kNow;
  QOS_CHECK_EQ(outcome_of(capability), std::string("STALE"));

  EvaluationInputs reservation = reserved_inputs();
  reservation.reservations[0]->expires_at_ms = kNow + 1;
  QOS_CHECK_EQ(outcome_of(reservation), std::string("SUPPORTED"));
  reservation.reservations[0]->expires_at_ms = kNow;
  QOS_CHECK_EQ(outcome_of(reservation), std::string("STALE"));
}

QOS_TEST(epoch_checks_hold_at_the_limits) {
  const FabricEpoch last{std::numeric_limits<std::uint64_t>::max()};
  EvaluationInputs inputs = reserved_inputs();
  inputs.current_epoch = last;
  inputs.request.observed_epoch = last;
  for (auto& item : inputs.capabilities) {
    item->epoch = last;
  }
  for (auto& item : inputs.reservations) {
    item->epoch = last;
  }
  QOS_CHECK_EQ(outcome_of(inputs), std::string("SUPPORTED"));

  // An epoch the fabric has not reached is not one evidence was asserted in.
  EvaluationInputs ahead = clean_inputs();
  ahead.capabilities[1]->epoch = FabricEpoch{2};
  QOS_CHECK_EQ(outcome_of(ahead), std::string("STALE"));
}

// "Every later contract that depends on the equivocated definition is CONFLICT
// until the definition is superseded."
QOS_TEST(conflict_ends_when_the_definition_is_superseded) {
  EvaluationInputs klass = clean_inputs();
  klass.conflicts = {marker_for(ConflictMarker::Scope::Class, "voice", 1)};
  QOS_CHECK_EQ(outcome_of(klass), std::string("CONFLICT"));
  klass.klass.generation = Generation{2};
  klass.request.class_generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(klass), std::string("SUPPORTED"));

  EvaluationInputs policy = clean_inputs();
  policy.conflicts = {marker_for(ConflictMarker::Scope::Policy, "strict", 1)};
  QOS_CHECK_EQ(outcome_of(policy), std::string("CONFLICT"));
  policy.policy.generation = Generation{2};
  policy.request.policy_generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(policy), std::string("SUPPORTED"));

  EvaluationInputs path = clean_inputs();
  path.conflicts = {marker_for(ConflictMarker::Scope::Path, "p1", 1)};
  QOS_CHECK_EQ(outcome_of(path), std::string("CONFLICT"));
  path.path.generation = Generation{2};
  path.request.path_generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(path), std::string("SUPPORTED"));

  EvaluationInputs capability = clean_inputs();
  capability.conflicts = {marker_for(ConflictMarker::Scope::Capability, "r2", 1)};
  const ContractDecision decision = decide(capability);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("CONFLICT"));
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r2"));
  capability.path.components[1].capability_generation = Generation{2};
  capability.capabilities[1]->generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(capability), std::string("SUPPORTED"));
}

// Reservations are "consulted only when the class demands a reservation".
QOS_TEST(unused_reservation_does_not_touch_the_contract) {
  const ContractDecision without = decide(clean_inputs());
  EvaluationInputs inputs = clean_inputs();
  inputs.reservations = {reservation_of("r1"), reservation_of("r2")};
  inputs.conflicts = {marker_for(ConflictMarker::Scope::Reservation, "r1", 1)};
  const ContractDecision with = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(with.outcome)), std::string("SUPPORTED"));
  QOS_CHECK(!names(with, AuthorityEntry::Dimension::Reservation));
  QOS_CHECK(with.decision_digest == without.decision_digest);

  EvaluationInputs demanded = reserved_inputs();
  demanded.conflicts = inputs.conflicts;
  QOS_CHECK_EQ(outcome_of(demanded), std::string("CONFLICT"));
}

// "A path and resource that disagree about a safety-relevant property" is a
// CONFLICT, which outranks UNSUPPORTED and UNKNOWN.
QOS_TEST(contradicting_domain_outranks_the_declared_state) {
  for (const CapabilityState state : {CapabilityState::Unavailable, CapabilityState::Unknown}) {
    EvaluationInputs inputs = clean_inputs();
    inputs.capabilities[1]->state = state;
    inputs.capabilities[1]->diversity_domain = DiversityDomain{"d9"};
    const ContractDecision decision = decide(inputs);
    QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("CONFLICT"));
    // "The output names the binding obligation and the binding resource."
    QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r2"));
    QOS_CHECK(decision.binding_obligation.has_value());
  }
}

// A relaxation needs a non-zero class window and a non-zero policy ceiling.
QOS_TEST(no_relaxation_without_a_window) {
  EvaluationInputs degraded = clean_inputs();
  permit_degradation(degraded, 100'000);
  degraded.capabilities[0]->state = CapabilityState::Degraded;
  QOS_CHECK_EQ(outcome_of(degraded), std::string("SUPPORTED_DEGRADED"));

  EvaluationInputs no_window = degraded;
  no_window.klass.degrade_max_relaxation_ppm = 0;
  QOS_CHECK_EQ(outcome_of(no_window), std::string("UNSUPPORTED"));
  EvaluationInputs no_ceiling = degraded;
  no_ceiling.policy.max_relaxation_ppm = 0;
  QOS_CHECK_EQ(outcome_of(no_ceiling), std::string("UNSUPPORTED"));

  EvaluationInputs report_only = clean_inputs();
  permit_degradation(report_only, 100'000);
  report_only.klass.violation_policy = ViolationPolicy::ReportOnly;
  report_only.klass.min_disjoint_paths = 3;
  QOS_CHECK_EQ(outcome_of(report_only), std::string("SUPPORTED_DEGRADED"));
  report_only.policy.max_relaxation_ppm = 0;
  QOS_CHECK_EQ(outcome_of(report_only), std::string("UNSUPPORTED"));
}

// loss = 1 - product(1 - loss_i)
QOS_TEST(loss_composition_is_a_product_not_a_sum) {
  EvaluationInputs inputs = clean_inputs(200);
  inputs.klass.max_loss_ppm = 9'960;
  inputs.klass.max_latency_us.reset();
  inputs.klass.max_jitter_us.reset();
  for (auto& item : inputs.capabilities) {
    item->loss_ppm = 50;
  }
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("SUPPORTED"));
  QOS_REQUIRE(decision.find(ObligationKind::Loss) != nullptr);
  QOS_REQUIRE(decision.find(ObligationKind::Loss)->composed_value.has_value());
  QOS_CHECK_EQ(*decision.find(ObligationKind::Loss)->composed_value, 9'951ull);

  // The result does not depend on the order of the components.
  std::vector<std::uint32_t> losses = {250'000, 1, 1, 1, 1, 1};
  for (int pass = 0; pass < 2; ++pass) {
    EvaluationInputs ordered = clean_inputs(losses.size());
    for (std::size_t i = 0; i < losses.size(); ++i) {
      ordered.capabilities[i]->loss_ppm = losses[i];
    }
    const ContractDecision result = decide(ordered);
    QOS_REQUIRE(result.find(ObligationKind::Loss) != nullptr);
    QOS_REQUIRE(result.find(ObligationKind::Loss)->composed_value.has_value());
    QOS_CHECK_EQ(*result.find(ObligationKind::Loss)->composed_value, 250'004ull);
    std::reverse(losses.begin(), losses.end());
  }
}

// "A request that pins a superseded generation is STALE"; one that pins a
// generation nobody published is REJECTED.
QOS_TEST(superseded_pin_is_stale_and_absent_pin_is_rejected) {
  EvaluationInputs klass = clean_inputs();
  klass.klass.generation = Generation{2};
  klass.currency.latest_class_generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(klass), std::string("STALE"));
  klass.request.class_generation = Generation{3};
  QOS_CHECK_EQ(outcome_of(klass), std::string("REJECTED"));

  EvaluationInputs policy = clean_inputs();
  policy.policy.generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(policy), std::string("STALE"));

  EvaluationInputs path = clean_inputs();
  path.path.generation = Generation{2};
  QOS_CHECK_EQ(outcome_of(path), std::string("STALE"));
}

// "The applied relaxation, the affected obligation, the resource it binds to,
// and the resulting effective limit are always reported"; the relaxation is
// ceil(shortfall * 1e6 / R).
QOS_TEST(diversity_relaxation_names_its_size_and_resource) {
  EvaluationInputs inputs = clean_inputs(3);
  inputs.klass.max_latency_us = 5'000;
  inputs.klass.max_jitter_us = 1'000;
  inputs.klass.min_disjoint_paths = 3;
  permit_degradation(inputs, 100'000);
  inputs.klass.violation_policy = ViolationPolicy::ReportOnly;
  inputs.path.components[2].diversity_domain = DiversityDomain{"d2"};
  inputs.capabilities[2]->diversity_domain = DiversityDomain{"d2"};
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("SUPPORTED_DEGRADED"));
  QOS_REQUIRE(decision.degradations.size() == 1);
  QOS_CHECK_EQ(decision.degradations.front().relaxation_ppm, 333'334u);
  QOS_CHECK_EQ(name_of(decision.degradations.front().resource), std::string("r3"));
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r3"));
}

QOS_TEST(diversity_status_follows_the_evidence) {
  // Both components share the only domain of the path: no missing declaration
  // can add a second one.
  EvaluationInputs lost = clean_inputs();
  lost.klass.min_disjoint_paths = 2;
  lost.path.components[1].diversity_domain = DiversityDomain{"d1"};
  lost.capabilities[1].reset();
  QOS_CHECK_EQ(outcome_of(lost), std::string("UNSUPPORTED"));

  // Stale evidence asserts nothing, not even a negative.
  EvaluationInputs stale = clean_inputs();
  stale.klass.min_disjoint_paths = 2;
  stale.capabilities[1]->generation = Generation{2};
  const ContractDecision decision = decide(stale);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("STALE"));
  QOS_CHECK_EQ(decision.violated_obligations, 0u);
  QOS_REQUIRE(decision.find(ObligationKind::DisjointPaths) != nullptr);
  QOS_CHECK(decision.find(ObligationKind::DisjointPaths)->status == ObligationStatus::Stale);

  // A degraded component without permission does not satisfy resource.state and
  // therefore offers no domain.
  EvaluationInputs degraded = clean_inputs();
  degraded.klass.min_disjoint_paths = 2;
  degraded.capabilities[1]->state = CapabilityState::Degraded;
  QOS_CHECK_EQ(decide(degraded).unsatisfied_diversity_domains, 1u);
}

QOS_TEST(first_stale_component_is_the_binding_one) {
  EvaluationInputs inputs = clean_inputs(3);
  inputs.klass.max_latency_us = 5'000;
  inputs.klass.max_jitter_us = 1'000;
  inputs.capabilities[1]->generation = Generation{2};
  inputs.capabilities[2]->generation = Generation{2};
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("STALE"));
  QOS_CHECK_EQ(name_of(decision.binding_resource), std::string("r2"));
}

// ResourceAssessment is the "rolled-up status of one required path component".
QOS_TEST(resource_statuses_follow_their_obligations) {
  EvaluationInputs slow = clean_inputs();
  slow.capabilities[1]->supported_rate_bps = 10;
  ContractDecision decision = decide(slow);
  QOS_REQUIRE(decision.resources.size() == 2);
  QOS_CHECK(decision.resources[0].status == ComponentStatus::Satisfied);
  QOS_CHECK(decision.resources[1].status == ComponentStatus::Violated);
  QOS_CHECK(decision.resources[1].reason.find("rate.min_bps") != std::string::npos);

  EvaluationInputs silent = clean_inputs();
  silent.capabilities[0]->jitter_bound_us.reset();
  decision = decide(silent);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("UNKNOWN"));
  QOS_CHECK(decision.resources[0].status == ComponentStatus::Unknown);
  QOS_CHECK_EQ(decision.unknown_components, 1u);

  EvaluationInputs relaxed = clean_inputs();
  permit_degradation(relaxed, 100'000);
  relaxed.capabilities[0]->latency_bound_us = 900;
  decision = decide(relaxed);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("SUPPORTED_DEGRADED"));
  QOS_CHECK(decision.resources[0].status == ComponentStatus::Degraded);
  QOS_CHECK(decision.resources[1].status == ComponentStatus::Satisfied);
}

QOS_TEST(authority_vector_is_complete_and_names_only_used_evidence) {
  EvaluationInputs rejected = clean_inputs();
  rejected.request.class_generation = Generation{9};
  const ContractDecision refusal = decide(rejected);
  QOS_CHECK_EQ(std::string(to_string(refusal.outcome)), std::string("REJECTED"));
  QOS_CHECK(names(refusal, AuthorityEntry::Dimension::Subject));
  QOS_CHECK(names(refusal, AuthorityEntry::Dimension::Priority));

  // The record of another resource is not evidence for this one.
  EvaluationInputs foreign = clean_inputs();
  foreign.capabilities[1] = capability_of("r9", "d2");
  const ContractDecision decision = decide(foreign);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("UNKNOWN"));
  std::size_t capabilities = 0;
  for (const AuthorityEntry& entry : decision.authority) {
    capabilities += entry.dimension == AuthorityEntry::Dimension::Capability ? 1u : 0u;
  }
  QOS_CHECK_EQ(capabilities, std::size_t{1});
  QOS_CHECK(!decision.resources[1].observed_capability_generation.has_value());
}

QOS_TEST(overflow_gives_the_reason_of_its_rejection) {
  EvaluationInputs inputs = clean_inputs();
  inputs.currency.latest_class_generation = Generation{2};
  inputs.capabilities[0]->latency_bound_us = std::numeric_limits<std::uint64_t>::max();
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("REJECTED"));
  QOS_CHECK(decision.primary_reason.find("overflow") != std::string::npos);
}

// A clean verdict is bound by "the obligation with the least relative headroom".
QOS_TEST(zero_limit_met_exactly_has_no_headroom) {
  EvaluationInputs inputs = clean_inputs();
  inputs.klass.max_loss_ppm = 0;
  inputs.klass.min_disjoint_paths = 1;
  for (auto& item : inputs.capabilities) {
    item->loss_ppm = 0;
  }
  const ContractDecision decision = decide(inputs);
  QOS_CHECK_EQ(std::string(to_string(decision.outcome)), std::string("SUPPORTED"));
  QOS_REQUIRE(decision.binding_obligation.has_value());
  QOS_CHECK(*decision.binding_obligation == ObligationKind::Loss);
}

// "The renderer obeys kMaxExplainBytes", the truncation mark included.
QOS_TEST(explanation_stays_inside_its_budget) {
  const ContractDecision decision = decide(clean_inputs());
  const std::size_t full = explain(decision).size();
  for (std::size_t budget = 1; budget <= full; ++budget) {
    ExplainOptions options;
    options.max_bytes = budget;
    const std::string text = explain(decision, options);
    if (text.size() > budget) {
      QOS_CHECK_EQ(text.size(), budget);
      break;
    }
    if (budget < full && budget >= 64 && text.find("truncated") == std::string::npos) {
      QOS_CHECK_EQ(budget, std::size_t{0});
      break;
    }
  }
}

QOS_TEST(explanation_lines_cannot_be_forged) {
  EvaluationInputs inputs = clean_inputs();
  inputs.capabilities[1].reset();
  inputs.request.provenance = Provenance{"svc\noutcome: SUPPORTED", FabricEpoch{1}, Generation{1},
                                         Sequence{1}};
  const std::string text = explain(decide(inputs));
  QOS_CHECK(text.find("outcome: UNKNOWN") == 0);
  QOS_CHECK(text.find("\noutcome: SUPPORTED") == std::string::npos);
}

QOS_TEST(explanation_separates_long_obligation_names) {
  EvaluationInputs inputs = clean_inputs();
  inputs.klass.required_predicates = {CapabilityKey{"tsn.tas"}};
  const std::string text = explain(decide(inputs));
  QOS_CHECK(text.find("capability.predicate.tsn.tas req>=1") != std::string::npos);
  QOS_CHECK(text.find("redundancy.disjoint_paths req>=1") != std::string::npos);
}

QOS_TEST(recorded_decision_refuses_an_undefined_dimension) {
  ContractDecision decision = decide(clean_inputs());
  QOS_REQUIRE(!decision.authority.empty());
  decision.authority.back().dimension = AuthorityEntry::Dimension::Count;
  ByteWriter writer;
  canonical_encode(decision, writer);
  QOS_REQUIRE(writer.ok());
  ByteReader reader(writer.data());
  ContractDecision decoded;
  QOS_CHECK(!canonical_decode(reader, decoded).has_value());
}
