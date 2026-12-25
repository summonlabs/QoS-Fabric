// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.

#include "qosfabric/engine.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "qosfabric/checked.hpp"

namespace qosfabric {
namespace {

constexpr std::uint64_t kPpm = 1'000'000ull;
constexpr std::uint64_t kStateAvailable = 3;

// ---------------------------------------------------------------------------
// Obligation plan
// ---------------------------------------------------------------------------
class ObligationPlan {
 public:
  ObligationKind kind{ObligationKind::Isolation};
  ObligationId id{};
  CapabilityKey predicate{};
  std::uint64_t required{0};
  bool binding{true};
};

[[nodiscard]] bool plan_less(const ObligationPlan& a, const ObligationPlan& b) noexcept {
  if (a.kind != b.kind) {
    return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
  }
  return a.id.view() < b.id.view();
}

[[nodiscard]] ObligationId make_id(ObligationKind kind, std::string_view suffix = {}) {
  std::string text(obligation_name(kind));
  if (!suffix.empty()) {
    text += '.';
    text += suffix;
  }
  if (text.size() > limits::kMaxIdentifierLen) {
    text.resize(limits::kMaxIdentifierLen);
  }
  return ObligationId{std::move(text)};
}

[[nodiscard]] std::vector<CapabilityKey> merged_predicates(const QoSClass& klass,
                                                           const Policy& policy) {
  std::vector<CapabilityKey> merged = klass.required_predicates;
  for (const CapabilityKey& key : policy.required_predicates) {
    bool found = false;
    for (const CapabilityKey& existing : merged) {
      if (existing == key) {
        found = true;
        break;
      }
    }
    if (!found) {
      merged.push_back(key);
    }
  }
  std::sort(merged.begin(), merged.end(),
            [](const CapabilityKey& a, const CapabilityKey& b) { return a.view() < b.view(); });
  return merged;
}

// Builds the canonical obligation set the class and policy imply. The set is
// sorted by (kind, identifier) so that two equal inputs always produce the
// same obligation ordering, and therefore the same decision digest.
[[nodiscard]] std::vector<ObligationPlan> build_plan(const QoSClass& klass, const Policy& policy) {
  std::vector<ObligationPlan> plan;
  plan.reserve(32);
  auto push = [&plan](ObligationKind kind, std::uint64_t required_value) {
    ObligationPlan item;
    item.kind = kind;
    item.id = make_id(kind);
    item.required = required_value;
    plan.push_back(std::move(item));
  };

  if (klass.min_rate_bps.has_value()) {
    push(ObligationKind::MinRate, *klass.min_rate_bps);
  }
  if (klass.max_rate_bps.has_value()) {
    push(ObligationKind::MaxRate, *klass.max_rate_bps);
  }
  if (klass.peak_rate_bps.has_value()) {
    push(ObligationKind::PeakRate, *klass.peak_rate_bps);
  }
  if (klass.max_latency_us.has_value()) {
    push(ObligationKind::Latency, *klass.max_latency_us);
  }
  if (klass.max_jitter_us.has_value()) {
    push(ObligationKind::Jitter, *klass.max_jitter_us);
  }
  if (klass.max_loss_ppm.has_value()) {
    push(ObligationKind::Loss, *klass.max_loss_ppm);
  }
  if (klass.burst_bytes.has_value()) {
    push(ObligationKind::BurstBytes, *klass.burst_bytes);
  }
  if (klass.burst_interval_us.has_value()) {
    push(ObligationKind::BurstInterval, *klass.burst_interval_us);
  }
  if (klass.min_mtu_bytes.has_value()) {
    push(ObligationKind::Mtu, *klass.min_mtu_bytes);
  }
  push(ObligationKind::Isolation, rank(klass.isolation));
  push(ObligationKind::Treatment, rank(klass.treatment));
  push(ObligationKind::PriorityRank, klass.min_priority_rank);
  if (klass.requires_reservation && klass.min_rate_bps.has_value()) {
    push(ObligationKind::Reservation, *klass.min_rate_bps);
  }
  push(ObligationKind::DisjointPaths, klass.min_disjoint_paths);
  for (const CapabilityKey& key : merged_predicates(klass, policy)) {
    ObligationPlan item;
    item.kind = ObligationKind::Predicate;
    item.id = make_id(ObligationKind::Predicate, key.view());
    item.predicate = key;
    item.required = 1;
    plan.push_back(std::move(item));
  }
  push(ObligationKind::ResourceState, kStateAvailable);

  std::sort(plan.begin(), plan.end(), plan_less);
  plan.erase(std::unique(plan.begin(), plan.end(),
                         [](const ObligationPlan& a, const ObligationPlan& b) {
                           return a.kind == b.kind && a.id == b.id;
                         }),
             plan.end());
  // Never cut: an obligation that falls out of the set is a requirement that
  // was silently dropped. The budget covers one obligation per kind plus every
  // predicate a class and a policy may demand.
  static_assert(static_cast<std::size_t>(ObligationKind::Count) +
                        2 * limits::kMaxRequiredPredicates <=
                    limits::kMaxObligations,
                "the obligation budget must hold the largest valid obligation set");
  return plan;
}

// ---------------------------------------------------------------------------
// Per-component resolution
// ---------------------------------------------------------------------------
class Resolution {
 public:
  std::size_t index{0};
  ResourceId resource{};
  DiversityDomain declared_domain{};
  PathRole role{PathRole::Member};
  Generation bound_generation{};
  ComponentStatus status{ComponentStatus::Unknown};
  const ResourceCapability* capability{nullptr};
  const Reservation* reservation{nullptr};
  std::optional<Generation> observed_generation{};
  std::optional<PublisherIncarnation> observed_incarnation{};
  bool self_declared_degraded{false};
  bool domain_contradiction{false};
  std::string reason{};
};

class RawValue {
 public:
  bool present{false};
  // The evidence exists but is superseded or expired. Never set together with
  // present: stale evidence asserts nothing.
  bool stale{false};
  std::uint64_t value{0};
  std::string detail{};
};

// An assertion holds while the epoch it was made in is at most `window` epochs
// behind the fabric epoch. An epoch the fabric has not reached yet is not one an
// assertion can have been made in.
[[nodiscard]] bool epoch_is_current(FabricEpoch asserted, std::uint32_t window,
                                    FabricEpoch current) noexcept {
  return asserted <= current && current.value() - asserted.value() <= window;
}

// Evidence ends at its expiry instant, exactly like a publisher lease. Zero
// means that no expiry was declared.
[[nodiscard]] bool has_expired(std::uint64_t expires_at_ms, std::uint64_t now_ms) noexcept {
  return expires_at_ms != 0 && now_ms >= expires_at_ms;
}

// Reads one component's declared value for one obligation. A missing
// declaration is reported as absent, never as zero: an undeclared bound is
// missing evidence.
[[nodiscard]] RawValue component_value(const ObligationPlan& plan, const Resolution& resolution,
                                       const QoSClass& klass, const Policy& policy,
                                       FabricEpoch current_epoch, std::uint64_t now_ms) {
  RawValue out;
  const ResourceCapability* capability = resolution.capability;

  switch (plan.kind) {
    case ObligationKind::MinRate:
    case ObligationKind::MaxRate:
    case ObligationKind::PeakRate:
      if (capability->supported_rate_bps.has_value()) {
        out.present = true;
        out.value = *capability->supported_rate_bps;
      } else {
        out.detail = "resource declares no supported rate";
      }
      return out;
    case ObligationKind::Latency:
      if (capability->latency_bound_us.has_value()) {
        out.present = true;
        out.value = *capability->latency_bound_us;
      } else {
        out.detail = "resource declares no latency bound";
      }
      return out;
    case ObligationKind::Jitter:
      if (capability->jitter_bound_us.has_value()) {
        out.present = true;
        out.value = *capability->jitter_bound_us;
      } else {
        out.detail = "resource declares no jitter bound";
      }
      return out;
    case ObligationKind::Loss:
      if (capability->loss_ppm.has_value()) {
        out.present = true;
        out.value = *capability->loss_ppm;
      } else {
        out.detail = "resource declares no loss bound";
      }
      return out;
    case ObligationKind::BurstBytes:
      if (capability->max_burst_bytes.has_value()) {
        out.present = true;
        out.value = *capability->max_burst_bytes;
      } else {
        out.detail = "resource declares no burst capacity";
      }
      return out;
    case ObligationKind::BurstInterval:
      if (capability->burst_window_us.has_value()) {
        out.present = true;
        out.value = *capability->burst_window_us;
      } else {
        out.detail = "resource declares no burst window";
      }
      return out;
    case ObligationKind::Mtu:
      if (capability->mtu_bytes.has_value()) {
        out.present = true;
        out.value = *capability->mtu_bytes;
      } else {
        out.detail = "resource declares no MTU";
      }
      return out;
    case ObligationKind::Isolation:
      out.present = true;
      out.value = rank(capability->max_isolation);
      return out;
    case ObligationKind::Treatment:
      out.present = true;
      out.value = rank(capability->max_treatment);
      return out;
    case ObligationKind::PriorityRank:
      out.present = true;
      out.value = capability->max_priority_rank;
      return out;
    case ObligationKind::ResourceState:
      out.present = true;
      out.value = resolution.self_declared_degraded
                      ? static_cast<std::uint64_t>(CapabilityState::Degraded)
                      : static_cast<std::uint64_t>(CapabilityState::Available);
      return out;
    case ObligationKind::Reservation: {
      if (resolution.reservation == nullptr) {
        out.detail = "no reservation evidence for this resource";
        return out;
      }
      const Reservation& reservation = *resolution.reservation;
      if (reservation.class_id != klass.id) {
        out.detail = "reservation names a different class";
        return out;
      }
      if (reservation.class_generation != klass.generation) {
        out.stale = true;
        out.detail = "reservation names a different generation of the class";
        return out;
      }
      if (has_expired(reservation.expires_at_ms, now_ms)) {
        out.stale = true;
        out.detail = "reservation expired";
        return out;
      }
      if (!epoch_is_current(reservation.epoch, policy.max_stale_epochs, current_epoch)) {
        out.stale = true;
        out.detail = "reservation epoch does not match the fabric epoch";
        return out;
      }
      out.present = true;
      out.value = reservation.reserved_min_rate_bps;
      return out;
    }
    case ObligationKind::Predicate: {
      for (const CapabilityKey& key : capability->predicates) {
        if (key == plan.predicate) {
          out.present = true;
          out.value = 1;
          return out;
        }
      }
      out.detail = "resource does not declare the required capability predicate";
      return out;
    }
    case ObligationKind::DisjointPaths:
    case ObligationKind::Count:
      out.detail = "obligation is evaluated at path level";
      return out;
  }
  out.detail = "unknown obligation";
  return out;
}

// ---------------------------------------------------------------------------
// End-to-end composition
// ---------------------------------------------------------------------------
class Composition {
 public:
  bool overflow{false};
  std::optional<std::uint64_t> value{};
  std::size_t binding_index{0};
  std::size_t weakest_index{0};
  std::string detail{};
};

[[nodiscard]] Composition compose_values(const AggregateKind aggregate,
                                         const std::vector<RawValue>& values,
                                         std::uint64_t fixed_overhead) {
  Composition out;
  if (values.empty()) {
    out.detail = "no components to compose";
    return out;
  }
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (!values[i].present) {
      out.binding_index = i;
      out.detail = values[i].detail;
      return out;
    }
  }

  switch (aggregate) {
    case AggregateKind::WeakestLink:
    case AggregateKind::AllPresent: {
      std::uint64_t best = values[0].value;
      std::size_t best_index = 0;
      for (std::size_t i = 1; i < values.size(); ++i) {
        if (values[i].value < best) {
          best = values[i].value;
          best_index = i;
        }
      }
      out.value = best;
      out.binding_index = best_index;
      out.weakest_index = best_index;
      return out;
    }
    case AggregateKind::WorstCase: {
      std::uint64_t worst = values[0].value;
      std::size_t worst_index = 0;
      for (std::size_t i = 1; i < values.size(); ++i) {
        if (values[i].value > worst) {
          worst = values[i].value;
          worst_index = i;
        }
      }
      out.value = worst;
      out.binding_index = worst_index;
      out.weakest_index = worst_index;
      return out;
    }
    case AggregateKind::Additive: {
      std::uint64_t total = fixed_overhead;
      std::size_t worst_index = 0;
      std::uint64_t worst = 0;
      for (std::size_t i = 0; i < values.size(); ++i) {
        if (!checked_add<std::uint64_t>(total, values[i].value, total)) {
          out.overflow = true;
          out.detail = "aggregation overflow";
          return out;
        }
        if (i == 0 || values[i].value > worst) {
          worst = values[i].value;
          worst_index = i;
        }
      }
      out.value = total;
      out.binding_index = worst_index;
      out.weakest_index = worst_index;
      return out;
    }
    case AggregateKind::LossCompose: {
      // Independent loss composition, in parts per million:
      //   delivery = product over components of (1 - loss_i)
      //   composed loss = 1 - delivery
      // The product is carried a million times finer than the result, so that
      // the roundings of a whole path stay far below one part per million; the
      // result itself is rounded up once.
      constexpr std::uint64_t kDeliveryScale = kPpm * kPpm;
      std::uint64_t delivery = kDeliveryScale;
      std::size_t worst_index = 0;
      std::uint64_t worst = 0;
      for (std::size_t i = 0; i < values.size(); ++i) {
        const std::uint64_t loss = values[i].value > kPpm ? kPpm : values[i].value;
        std::uint64_t product = 0;
        if (!checked_mul<std::uint64_t>(delivery, kPpm - loss, product)) {
          out.overflow = true;
          out.detail = "loss aggregation overflow";
          return out;
        }
        delivery = product / kPpm;
        if (i == 0 || loss > worst) {
          worst = loss;
          worst_index = i;
        }
      }
      out.value = (kDeliveryScale - delivery + kPpm - 1) / kPpm;
      out.binding_index = worst_index;
      out.weakest_index = worst_index;
      return out;
    }
    case AggregateKind::PathDiversity:
      out.detail = "diversity is evaluated at path level";
      return out;
  }
  return out;
}

[[nodiscard]] std::uint32_t compute_headroom(CompareDirection direction, std::uint64_t required,
                                             std::uint64_t composed) {
  if (required == 0 && direction == CompareDirection::AtLeast) {
    return 1000000u;
  }
  std::uint64_t numerator = 0;
  if (direction == CompareDirection::AtLeast) {
    if (composed <= required) {
      return 0;
    }
    numerator = composed - required;
  } else {
    if (composed >= required) {
      return 0;
    }
    numerator = required - composed;
  }
  std::uint64_t scaled = 0;
  if (!checked_mul<std::uint64_t>(numerator, kPpm, scaled)) {
    return 1000000u;
  }
  const std::uint64_t ppm = scaled / required;
  return static_cast<std::uint32_t>(ppm > kPpm ? kPpm : ppm);
}

// How one value stands against one requirement, the permitted relaxation
// included. A window of zero means that no relaxation is permitted.
[[nodiscard]] ObligationStatus judge(const ObligationPlan& item, std::uint64_t value,
                                     std::uint32_t window_ppm, bool report_only) {
  const bool at_least = obligation_direction(item.kind) == CompareDirection::AtLeast;
  if (at_least ? (value >= item.required) : (value <= item.required)) {
    return ObligationStatus::Satisfied;
  }
  if (!obligation_relaxable(item.kind) || window_ppm == 0) {
    return ObligationStatus::Violated;
  }
  if (report_only || item.kind == ObligationKind::ResourceState) {
    return ObligationStatus::Degraded;
  }
  std::uint64_t delta = 0;
  if (!checked_mul<std::uint64_t>(item.required, window_ppm, delta)) {
    return ObligationStatus::Violated;
  }
  delta /= kPpm;
  const bool within = at_least ? (value >= item.required - std::min(delta, item.required))
                               : (value <= item.required + delta);
  return within ? ObligationStatus::Degraded : ObligationStatus::Violated;
}

[[nodiscard]] std::string short_text(std::string_view text) {
  return std::string(text.substr(0, std::min(text.size(), limits::kMaxDetailLen)));
}

[[nodiscard]] std::vector<std::string> denied_class_text(const Policy& policy) {
  std::vector<std::string> ids;
  ids.reserve(policy.denied_classes.size());
  for (const QoSClassId& id : policy.denied_classes) {
    ids.push_back(id.str());
  }
  return ids;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public: obligation derivation
// ---------------------------------------------------------------------------
Result<std::vector<ObligationAssessment>> derive_obligations(const QoSClass& klass,
                                                             const Policy& policy) {
  const auto class_valid = validate(klass);
  if (!class_valid) {
    return class_valid.error();
  }
  const auto policy_valid = validate(policy);
  if (!policy_valid) {
    return policy_valid.error();
  }
  const std::vector<ObligationPlan> plan = build_plan(klass, policy);
  std::vector<ObligationAssessment> out;
  out.reserve(plan.size());
  for (const ObligationPlan& item : plan) {
    ObligationAssessment assessment;
    assessment.kind = item.kind;
    assessment.id = item.id;
    assessment.binding = item.binding;
    assessment.relaxable = obligation_relaxable(item.kind);
    assessment.direction = obligation_direction(item.kind);
    assessment.aggregate = obligation_aggregate(item.kind);
    assessment.path_level = item.kind == ObligationKind::DisjointPaths;
    assessment.required_value = item.required;
    assessment.effective_limit = item.required;
    if (item.kind == ObligationKind::Predicate) {
      assessment.detail = short_text(item.predicate.view());
    }
    out.push_back(std::move(assessment));
  }
  return out;
}

// ---------------------------------------------------------------------------
// Public: pure end-to-end evaluation
// ---------------------------------------------------------------------------
Result<ContractDecision> evaluate(const EvaluationInputs& inputs) {
  const ContractRequest& request = inputs.request;
  const QoSClass& klass = inputs.klass;
  const Policy& policy = inputs.policy;
  const Path& path = inputs.path;

  ContractDecision decision;
  decision.contract = request.contract;
  decision.contract_generation = request.contract_generation;
  decision.class_id = klass.id;
  decision.class_generation = klass.generation;
  decision.class_digest = klass.digest;
  decision.subject = request.subject;
  decision.subject_generation = request.subject_generation;
  decision.path = path.id;
  decision.path_generation = path.generation;
  decision.path_digest = path.digest;
  decision.policy = policy.id;
  decision.policy_generation = policy.generation;
  decision.policy_digest = policy.digest;
  decision.priority = request.priority;
  decision.priority_generation = request.priority_generation;
  decision.fabric_epoch = inputs.current_epoch;
  decision.observed_epoch = request.observed_epoch;
  decision.decided_at_ms = inputs.now_ms;
  decision.request_digest = compute_digest(request);
  decision.provenance = Provenance{inputs.evaluator.empty() ? std::string("qosfabric.engine")
                                                            : inputs.evaluator,
                                   inputs.current_epoch, Generation{1}, Sequence{1}};

  Outcome outcome = Outcome::Supported;
  std::string reason;

  auto note = [&reason](std::string text) {
    if (reason.empty()) {
      reason = short_text(text);
    }
  };

  // -------------------------------------------------------------------------
  // 1. Structural validation. A contract that cannot be formed is REJECTED.
  // -------------------------------------------------------------------------
  const auto request_valid = validate(request);
  if (!request_valid) {
    note(std::string("request invalid: ") + request_valid.error().detail());
    merge(outcome, Outcome::Rejected);
  }
  const auto class_valid = validate(klass);
  if (!class_valid) {
    note(std::string("class invalid: ") + class_valid.error().detail());
    merge(outcome, Outcome::Rejected);
  }
  const auto policy_valid = validate(policy);
  if (!policy_valid) {
    note(std::string("policy invalid: ") + policy_valid.error().detail());
    merge(outcome, Outcome::Rejected);
  }
  const auto path_valid = validate(path);
  if (!path_valid) {
    note(std::string("path invalid: ") + path_valid.error().detail());
    merge(outcome, Outcome::Rejected);
  }
  if (klass.id != request.class_id) {
    note("resolved class does not match the requested class identifier");
    merge(outcome, Outcome::Rejected);
  }
  if (policy.id != request.policy) {
    note("resolved policy does not match the requested policy identifier");
    merge(outcome, Outcome::Rejected);
  }
  if (path.id != request.path) {
    note("resolved path does not match the requested path identifier");
    merge(outcome, Outcome::Rejected);
  }
  // A pin on a generation nobody published names a definition that does not
  // exist. A pin on a generation older than the resolved one names a superseded
  // definition, which is STALE and is reported with the currency findings.
  if (request.class_generation > klass.generation) {
    note("resolved class generation does not match the requested generation");
    merge(outcome, Outcome::Rejected);
  }
  if (request.policy_generation > policy.generation) {
    note("resolved policy generation does not match the requested generation");
    merge(outcome, Outcome::Rejected);
  }
  if (request.path_generation > path.generation) {
    note("resolved path generation does not match the requested generation");
    merge(outcome, Outcome::Rejected);
  }
  if (inputs.capabilities.size() != path.components.size()) {
    note("capability vector does not cover every path component");
    merge(outcome, Outcome::Rejected);
  }
  if (!inputs.reservations.empty() && inputs.reservations.size() != path.components.size()) {
    note("reservation vector does not cover every path component");
    merge(outcome, Outcome::Rejected);
  }

  // One entry per authority dimension the request references. Emitted for a
  // rejected request as well, so that an operator can see which definitions it
  // referenced.
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::Class, klass.id.str(),
                                              klass.generation, klass.digest.hex(),
                                              klass.published_epoch, klass.provenance.origin()});
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::Subject, request.subject.str(),
                                              request.subject_generation, std::string{},
                                              inputs.current_epoch, request.provenance.origin()});
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::Path, path.id.str(),
                                              path.generation, path.digest.hex(), path.epoch,
                                              path.provenance.origin()});
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::Policy, policy.id.str(),
                                              policy.generation, policy.digest.hex(),
                                              policy.published_epoch, policy.provenance.origin()});
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::Priority,
                                              request.priority.str(), request.priority_generation,
                                              std::string{}, inputs.current_epoch, std::string{}});
  decision.authority.push_back(AuthorityEntry{AuthorityEntry::Dimension::FabricEpoch, "fabric",
                                              Generation{inputs.current_epoch.value()},
                                              std::string{}, inputs.current_epoch,
                                              std::string("registry")});

  if (outcome == Outcome::Rejected) {
    decision.outcome = Outcome::Rejected;
    decision.primary_reason = reason.empty() ? std::string("rejected at intake") : reason;
    decision.decision_digest = compute_decision_digest(decision);
    return decision;
  }

  // -------------------------------------------------------------------------
  // 2. Conflicts. Contradiction outranks every other finding short of a
  //    malformed request, because no per-resource evidence can resolve a
  //    definition that disagrees with itself.
  // -------------------------------------------------------------------------
  // The obligation and the resource a contradiction binds to, where it has one.
  std::optional<ObligationKind> conflict_obligation;
  std::optional<ResourceId> conflict_resource;
  for (const std::string& denied : denied_class_text(policy)) {
    if (denied == klass.id.view()) {
      note("policy denies the referenced service class");
      merge(outcome, Outcome::Conflict);
      break;
    }
  }

  // A marker speaks about one generation of one definition: it reaches every
  // contract that depends on exactly that generation and ends when the
  // definition is superseded.
  for (const ConflictMarker& marker : inputs.conflicts) {
    bool applies = false;
    switch (marker.scope) {
      case ConflictMarker::Scope::Class:
        applies = marker.id == klass.id.view() && marker.generation == klass.generation;
        break;
      case ConflictMarker::Scope::Policy:
        applies = marker.id == policy.id.view() && marker.generation == policy.generation;
        break;
      case ConflictMarker::Scope::Path:
        applies = marker.id == path.id.view() && marker.generation == path.generation;
        break;
      case ConflictMarker::Scope::Capability:
      case ConflictMarker::Scope::Reservation:
        for (std::size_t i = 0; i < path.components.size(); ++i) {
          const PathComponent& component = path.components[i];
          if (marker.id != component.resource.view()) {
            continue;
          }
          if (marker.scope == ConflictMarker::Scope::Capability) {
            applies = marker.generation == component.capability_generation;
          } else {
            applies = klass.requires_reservation && !inputs.reservations.empty() &&
                      inputs.reservations[i].has_value() &&
                      marker.generation == inputs.reservations[i]->generation;
          }
          if (applies && outcome != Outcome::Conflict) {
            conflict_obligation = marker.scope == ConflictMarker::Scope::Capability
                                      ? ObligationKind::ResourceState
                                      : ObligationKind::Reservation;
            conflict_resource = component.resource;
          }
          break;
        }
        break;
      case ConflictMarker::Scope::Count:
        break;
    }
    if (applies) {
      std::string text = "equivocated ";
      text += to_string(marker.scope);
      text += " definition ";
      text += marker.id;
      text += "@";
      text += std::to_string(marker.generation.value());
      note(text);
      merge(outcome, Outcome::Conflict);
      break;
    }
  }

  // -------------------------------------------------------------------------
  // 3. Per-component capability resolution.
  // -------------------------------------------------------------------------
  std::vector<Resolution> resolutions;
  resolutions.reserve(path.components.size());
  for (std::size_t i = 0; i < path.components.size(); ++i) {
    const PathComponent& component = path.components[i];
    Resolution resolution;
    resolution.index = i;
    resolution.resource = component.resource;
    resolution.declared_domain = component.diversity_domain;
    resolution.role = component.role;
    resolution.bound_generation = component.capability_generation;
    // Consulted only when the class demands a reservation, and only when the
    // record speaks about this resource.
    if (klass.requires_reservation && !inputs.reservations.empty() &&
        inputs.reservations[i].has_value() &&
        inputs.reservations[i]->resource == component.resource) {
      resolution.reservation = &(*inputs.reservations[i]);
    }

    const std::optional<ResourceCapability>& slot = inputs.capabilities[i];
    if (!slot.has_value()) {
      resolution.status = ComponentStatus::Unknown;
      resolution.reason = "no capability evidence is held for this resource";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    const ResourceCapability& capability = *slot;
    if (capability.resource != component.resource) {
      resolution.status = ComponentStatus::Unknown;
      resolution.reason = "capability record names a different resource";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    resolution.capability = &capability;
    resolution.observed_generation = capability.generation;
    resolution.observed_incarnation = capability.incarnation;

    if (capability.generation != component.capability_generation) {
      resolution.status = ComponentStatus::Stale;
      resolution.reason = "capability generation differs from the generation the path bound";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (!epoch_is_current(capability.epoch, policy.max_stale_epochs, inputs.current_epoch)) {
      resolution.status = ComponentStatus::Stale;
      resolution.reason = capability.epoch > inputs.current_epoch
                              ? "capability epoch is ahead of the fabric epoch"
                              : "capability epoch is behind the fabric epoch";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (has_expired(capability.expires_at_ms, inputs.now_ms)) {
      resolution.status = ComponentStatus::Stale;
      resolution.reason = "capability declaration has expired";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (capability.published_at_ms > inputs.now_ms) {
      resolution.status = ComponentStatus::Stale;
      resolution.reason = "capability declaration is dated in the future";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (inputs.now_ms - capability.published_at_ms > policy.capability_max_age_ms) {
      resolution.status = ComponentStatus::Stale;
      resolution.reason = "capability declaration is older than the policy freshness window";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    // The contradiction is examined before the declared state: a resource that is
    // current but unavailable still disagrees with the path.
    if (!capability.diversity_domain.empty() &&
        capability.diversity_domain != component.diversity_domain) {
      resolution.domain_contradiction = true;
      resolution.status = ComponentStatus::Violated;
      resolution.reason = "path and resource disagree about the failure domain";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (capability.state == CapabilityState::Unavailable) {
      resolution.status = ComponentStatus::Unavailable;
      resolution.reason = "resource declared itself unavailable";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (capability.state == CapabilityState::Unknown) {
      resolution.status = ComponentStatus::Unknown;
      resolution.reason = "resource declared an unknown state";
      resolutions.push_back(std::move(resolution));
      continue;
    }
    if (capability.state == CapabilityState::Degraded) {
      resolution.self_declared_degraded = true;
    }
    resolution.status = resolution.self_declared_degraded ? ComponentStatus::Degraded
                                                          : ComponentStatus::Satisfied;
    resolutions.push_back(std::move(resolution));
  }

  for (const Resolution& resolution : resolutions) {
    if (resolution.domain_contradiction) {
      note(std::string("failure-domain contradiction for resource ") +
           resolution.resource.str());
      if (outcome != Outcome::Conflict) {
        conflict_obligation = ObligationKind::DisjointPaths;
        conflict_resource = resolution.resource;
      }
      merge(outcome, Outcome::Conflict);
    }
  }

  // -------------------------------------------------------------------------
  // 4. Currency. Superseded authority invalidates applicability.
  // -------------------------------------------------------------------------
  const auto pins_older = [](Generation pinned, Generation resolved) {
    return !pinned.is_zero() && pinned < resolved;
  };
  if (pins_older(request.class_generation, klass.generation) ||
      (inputs.currency.latest_class_generation.has_value() &&
       *inputs.currency.latest_class_generation != klass.generation)) {
    note("class generation has been superseded");
    merge(outcome, Outcome::Stale);
  }
  if (pins_older(request.policy_generation, policy.generation) ||
      (inputs.currency.latest_policy_generation.has_value() &&
       *inputs.currency.latest_policy_generation != policy.generation)) {
    note("policy generation has been superseded");
    merge(outcome, Outcome::Stale);
  }
  if (pins_older(request.path_generation, path.generation) ||
      (inputs.currency.latest_path_generation.has_value() &&
       *inputs.currency.latest_path_generation != path.generation)) {
    note("path generation has been superseded");
    merge(outcome, Outcome::Stale);
  }
  if (!request.observed_epoch.is_zero() && request.observed_epoch < inputs.current_epoch &&
      !epoch_is_current(request.observed_epoch, policy.max_stale_epochs, inputs.current_epoch)) {
    note("request observed an epoch that is behind the current fabric epoch");
    merge(outcome, Outcome::Stale);
  }

  // -------------------------------------------------------------------------
  // 5. Obligation composition.
  // -------------------------------------------------------------------------
  const std::vector<ObligationPlan> plan = build_plan(klass, policy);
  // Class and policy must both permit degradation, and both with a non-zero
  // window. Without that no relaxation of any kind is applied: not a measured
  // one, not a declared degraded state, not a report-only finding.
  std::uint32_t relaxation_window_ppm = 0;
  if (klass.allow_degrade && policy.degrade_permitted &&
      klass.violation_policy != ViolationPolicy::Reject) {
    relaxation_window_ppm = std::min(klass.degrade_max_relaxation_ppm, policy.max_relaxation_ppm);
  }
  const bool degradation_permitted = relaxation_window_ppm != 0;
  const bool report_only =
      klass.violation_policy == ViolationPolicy::ReportOnly && degradation_permitted;

  std::vector<RawValue> scratch;
  scratch.reserve(resolutions.size());

  for (const ObligationPlan& item : plan) {
    ObligationAssessment assessment;
    assessment.kind = item.kind;
    assessment.id = item.id;
    assessment.binding = item.binding;
    assessment.relaxable = obligation_relaxable(item.kind);
    assessment.direction = obligation_direction(item.kind);
    assessment.aggregate = obligation_aggregate(item.kind);
    assessment.path_level = item.kind == ObligationKind::DisjointPaths;
    assessment.required_value = item.required;
    assessment.effective_limit = item.required;
    if (item.kind == ObligationKind::Predicate) {
      assessment.detail = short_text(item.predicate.view());
    }

    if (item.kind == ObligationKind::DisjointPaths) {
      std::vector<std::string_view> domains;
      // Domains that could still be added once missing evidence arrives.
      std::vector<std::string_view> open_domains;
      // The first component of each kind that adds no domain of its own.
      std::optional<std::size_t> stale_component;
      std::optional<std::size_t> unknown_component;
      std::optional<std::size_t> failed_component;
      std::optional<std::size_t> repeated_component;
      const auto keep_first = [](std::optional<std::size_t>& slot, std::size_t index) {
        if (!slot.has_value()) {
          slot = index;
        }
      };
      for (std::size_t i = 0; i < resolutions.size(); ++i) {
        const Resolution& resolution = resolutions[i];
        if (resolution.status == ComponentStatus::Unknown) {
          keep_first(unknown_component, i);
          open_domains.push_back(resolution.declared_domain.view());
          continue;
        }
        if (resolution.status == ComponentStatus::Stale) {
          keep_first(stale_component, i);
          continue;
        }
        if (resolution.status != ComponentStatus::Satisfied &&
            resolution.status != ComponentStatus::Degraded) {
          keep_first(failed_component, i);
          continue;
        }
        bool ok = true;
        bool missing_evidence = false;
        bool stale_evidence = false;
        for (const ObligationPlan& other : plan) {
          if (other.kind == ObligationKind::DisjointPaths) {
            continue;
          }
          const RawValue value = component_value(other, resolution, klass, policy,
                                                 inputs.current_epoch, inputs.now_ms);
          if (!value.present) {
            // The component might qualify perfectly well once the evidence
            // exists. Redundancy therefore cannot be reported as definitively
            // lost while a required declaration is simply absent.
            // A later requirement can still disqualify it for certain.
            ok = false;
            missing_evidence = missing_evidence || !value.stale;
            stale_evidence = stale_evidence || value.stale;
            continue;
          }
          if (judge(other, value.value, relaxation_window_ppm, report_only) ==
              ObligationStatus::Violated) {
            ok = false;
            missing_evidence = false;
            stale_evidence = false;
            break;
          }
        }
        if (ok) {
          if (std::find(domains.begin(), domains.end(), resolution.declared_domain.view()) ==
              domains.end()) {
            domains.push_back(resolution.declared_domain.view());
          } else {
            keep_first(repeated_component, i);
          }
        } else if (stale_evidence) {
          keep_first(stale_component, i);
        } else if (missing_evidence) {
          keep_first(unknown_component, i);
          open_domains.push_back(resolution.declared_domain.view());
        } else {
          keep_first(failed_component, i);
        }
      }

      const std::uint64_t diversity = static_cast<std::uint64_t>(domains.size());
      // Even with every missing declaration in hand the path cannot offer more
      // failure domains than this.
      for (const std::string_view& domain : open_domains) {
        if (std::find(domains.begin(), domains.end(), domain) == domains.end()) {
          domains.push_back(domain);
        }
      }
      const std::uint64_t reachable = static_cast<std::uint64_t>(domains.size());
      std::uint64_t floor_value = assessment.required_value;
      if (degradation_permitted && floor_value > 1) {
        std::uint64_t delta = 0;
        if (!checked_mul<std::uint64_t>(assessment.required_value, relaxation_window_ppm, delta)) {
          delta = 0;
        }
        floor_value -= std::min(delta / kPpm, assessment.required_value - 1);
      }

      assessment.composed_value = diversity;
      const std::size_t binding_component =
          failed_component.value_or(repeated_component.value_or(0));
      assessment.binding_resource = resolutions[binding_component].resource;
      if (diversity >= assessment.required_value) {
        assessment.status = ObligationStatus::Satisfied;
        assessment.headroom_ppm =
            compute_headroom(CompareDirection::AtLeast, assessment.required_value, diversity);
        assessment.detail = short_text(std::to_string(diversity) + " disjoint domains available");
      } else if (stale_component.has_value()) {
        assessment.status = ObligationStatus::Stale;
        assessment.binding_resource = resolutions[*stale_component].resource;
        assessment.detail =
            "diversity cannot be concluded while the evidence of a required component is stale";
      } else if (unknown_component.has_value() && (reachable >= floor_value || report_only)) {
        assessment.status = ObligationStatus::Unknown;
        assessment.binding_resource = resolutions[*unknown_component].resource;
        assessment.detail =
            "diversity cannot be concluded while a required component offers no evidence";
      } else if (degradation_permitted) {
        std::uint32_t applied_ppm = 0;
        if (!relative_ppm(assessment.required_value, assessment.required_value - diversity,
                          applied_ppm)) {
          applied_ppm = static_cast<std::uint32_t>(kPpm);
        }
        if (diversity >= floor_value) {
          assessment.status = ObligationStatus::Degraded;
          assessment.effective_limit = floor_value;
          assessment.relaxation_applied_ppm = applied_ppm;
          assessment.detail = short_text(std::to_string(diversity) + " of " +
                                         std::to_string(assessment.required_value) +
                                         " disjoint domains, inside the permitted window");
        } else if (report_only) {
          assessment.status = ObligationStatus::Degraded;
          assessment.relaxation_reported_only = true;
          assessment.effective_limit = diversity;
          assessment.relaxation_applied_ppm = applied_ppm;
          assessment.detail = short_text(std::to_string(diversity) + " of " +
                                         std::to_string(assessment.required_value) +
                                         " disjoint domains reported under a report-only policy");
        } else {
          assessment.status = ObligationStatus::Violated;
          assessment.effective_limit = floor_value;
          assessment.detail = short_text(std::to_string(diversity) + " of " +
                                         std::to_string(assessment.required_value) +
                                         " disjoint domains, outside the permitted window");
        }
      } else {
        assessment.status = ObligationStatus::Violated;
        assessment.detail = short_text(std::to_string(diversity) + " of " +
                                       std::to_string(assessment.required_value) +
                                       " required disjoint domains");
      }
      assessment.weakest_resource = assessment.binding_resource;
      if (diversity < assessment.required_value) {
        decision.unsatisfied_diversity_domains =
            static_cast<std::uint32_t>(assessment.required_value - diversity);
      }
      decision.obligations.push_back(std::move(assessment));
      continue;
    }

    // Ordinary per-component composition.
    bool any_stale = false;
    bool any_unavailable = false;
    bool any_unknown = false;
    std::size_t stale_index = 0;
    std::size_t unavailable_index = 0;
    std::size_t unknown_index = 0;
    std::string stale_detail;
    std::string unknown_detail;
    scratch.clear();
    for (std::size_t i = 0; i < resolutions.size(); ++i) {
      const Resolution& resolution = resolutions[i];
      if (resolution.status == ComponentStatus::Stale) {
        if (!any_stale) {
          stale_index = i;
          stale_detail = resolution.reason;
        }
        any_stale = true;
        scratch.push_back(RawValue{});
        continue;
      }
      if (resolution.status == ComponentStatus::Unavailable ||
          resolution.status == ComponentStatus::Violated) {
        if (!any_unavailable) {
          unavailable_index = i;
        }
        any_unavailable = true;
        scratch.push_back(RawValue{});
        continue;
      }
      if (resolution.status == ComponentStatus::Unknown) {
        if (!any_unknown) {
          unknown_index = i;
          unknown_detail = resolution.reason;
        }
        any_unknown = true;
        scratch.push_back(RawValue{});
        continue;
      }
      scratch.push_back(component_value(item, resolution, klass, policy, inputs.current_epoch,
                                        inputs.now_ms));
      if (scratch.back().stale && !any_stale) {
        any_stale = true;
        stale_index = i;
        stale_detail = scratch.back().detail;
      } else if (!scratch.back().stale && !scratch.back().present && !any_unknown) {
        any_unknown = true;
        unknown_index = i;
        unknown_detail = scratch.back().detail;
      }
    }

    if (item.kind == ObligationKind::ResourceState) {
      std::uint64_t worst = kStateAvailable;
      std::size_t worst_index = 0;
      bool degraded_seen = false;
      for (std::size_t i = 0; i < scratch.size(); ++i) {
        if (scratch[i].present && scratch[i].value < worst) {
          worst = scratch[i].value;
          worst_index = i;
        }
        if (resolutions[i].self_declared_degraded) {
          degraded_seen = true;
        }
      }
      assessment.binding_resource = resolutions.empty() ? std::optional<ResourceId>{}
                                                        : std::optional<ResourceId>{resolutions[worst_index].resource};
      assessment.weakest_resource = assessment.binding_resource;
      if (any_stale) {
        assessment.status = ObligationStatus::Stale;
        assessment.binding_resource = resolutions[stale_index].resource;
        assessment.weakest_resource = assessment.binding_resource;
        assessment.detail = short_text(stale_detail);
      } else if (any_unavailable) {
        assessment.status = ObligationStatus::Unavailable;
        assessment.binding_resource = resolutions[unavailable_index].resource;
        assessment.weakest_resource = assessment.binding_resource;
        assessment.detail = short_text(resolutions[unavailable_index].reason);
      } else if (any_unknown && (worst >= kStateAvailable || degradation_permitted)) {
        assessment.status = ObligationStatus::Unknown;
        assessment.binding_resource = resolutions[unknown_index].resource;
        assessment.weakest_resource = assessment.binding_resource;
        assessment.detail = short_text(unknown_detail);
      } else {
        if (!any_unknown) {
          assessment.composed_value = worst;
        }
        if (worst >= kStateAvailable) {
          assessment.status = ObligationStatus::Satisfied;
          assessment.headroom_ppm = 1000000u;
        } else if (degradation_permitted && degraded_seen) {
          assessment.status = ObligationStatus::Degraded;
          assessment.effective_limit = worst;
          assessment.binding_resource = resolutions[worst_index].resource;
          assessment.weakest_resource = assessment.binding_resource;
          assessment.detail = short_text(resolutions[worst_index].resource.str() +
                                         " declared a degraded capability state");
        } else {
          assessment.status = ObligationStatus::Violated;
          assessment.binding_resource = resolutions[worst_index].resource;
          assessment.weakest_resource = assessment.binding_resource;
          assessment.detail =
              degraded_seen
                  ? "a required resource declared a degraded state with no permitted degradation"
                  : "a required resource did not declare an available state";
        }
      }
      decision.obligations.push_back(std::move(assessment));
      continue;
    }

    if (any_stale) {
      assessment.status = ObligationStatus::Stale;
      assessment.binding_resource = resolutions[stale_index].resource;
      assessment.weakest_resource = assessment.binding_resource;
      assessment.detail = short_text(stale_detail);
      decision.obligations.push_back(std::move(assessment));
      continue;
    }
    if (any_unavailable) {
      assessment.status = ObligationStatus::Unavailable;
      assessment.binding_resource = resolutions[unavailable_index].resource;
      assessment.weakest_resource = assessment.binding_resource;
      assessment.detail = short_text(resolutions[unavailable_index].reason);
      decision.obligations.push_back(std::move(assessment));
      continue;
    }
    if (any_unknown) {
      // Every composition only gets worse with each further component. A
      // missing declaration therefore stands in at its best conceivable value:
      // what is violated even then is violated for certain.
      const std::uint64_t best = assessment.direction == CompareDirection::AtLeast
                                     ? std::numeric_limits<std::uint64_t>::max()
                                     : 0;
      for (RawValue& value : scratch) {
        if (!value.present) {
          value.present = true;
          value.value = best;
        }
      }
    }

    const Composition composition =
        compose_values(obligation_aggregate(item.kind), scratch,
                       (item.kind == ObligationKind::Latency)    ? path.fixed_latency_us
                       : (item.kind == ObligationKind::Jitter)   ? path.fixed_jitter_us
                                                                 : 0);
    if (composition.overflow) {
      assessment.status = ObligationStatus::Unknown;
      assessment.detail = "aggregation overflow";
      decision.obligations.push_back(std::move(assessment));
      // This finding decides the verdict, so it also gives the reason.
      reason.clear();
      note("end-to-end aggregation overflowed the representable domain");
      merge(outcome, Outcome::Rejected);
      continue;
    }
    if (!composition.value.has_value()) {
      assessment.status = ObligationStatus::Unknown;
      assessment.detail = short_text(composition.detail);
      decision.obligations.push_back(std::move(assessment));
      continue;
    }

    const std::uint64_t composed = *composition.value;
    if (any_unknown && judge(item, composed, relaxation_window_ppm, report_only) !=
                           ObligationStatus::Violated) {
      assessment.status = ObligationStatus::Unknown;
      assessment.binding_resource = resolutions[unknown_index].resource;
      assessment.weakest_resource = assessment.binding_resource;
      assessment.detail = short_text(unknown_detail);
      decision.obligations.push_back(std::move(assessment));
      continue;
    }
    if (!any_unknown) {
      assessment.composed_value = composed;
    }
    assessment.binding_resource = resolutions[composition.binding_index].resource;
    assessment.weakest_resource = resolutions[composition.weakest_index].resource;

    const bool compliant = (assessment.direction == CompareDirection::AtLeast)
                               ? (composed >= assessment.required_value)
                               : (composed <= assessment.required_value);
    if (compliant) {
      assessment.status = ObligationStatus::Satisfied;
      assessment.headroom_ppm =
          compute_headroom(assessment.direction, assessment.required_value, composed);
      decision.obligations.push_back(std::move(assessment));
      continue;
    }

    if (!assessment.relaxable) {
      assessment.status = ObligationStatus::Violated;
      assessment.detail = "structural requirement is not met and is never relaxable";
      decision.obligations.push_back(std::move(assessment));
      continue;
    }
    if (!degradation_permitted) {
      assessment.status = ObligationStatus::Violated;
      assessment.detail = "no degradation permission covers this obligation";
      decision.obligations.push_back(std::move(assessment));
      continue;
    }

    std::uint64_t delta = 0;
    if (!checked_mul<std::uint64_t>(assessment.required_value, relaxation_window_ppm, delta)) {
      assessment.status = ObligationStatus::Violated;
      assessment.detail = "relaxation window overflowed";
      decision.obligations.push_back(std::move(assessment));
      continue;
    }
    delta /= kPpm;
    const std::uint64_t effective =
        (assessment.direction == CompareDirection::AtLeast)
            ? (assessment.required_value - std::min(delta, assessment.required_value))
            : (assessment.required_value + delta);
    const bool within = (assessment.direction == CompareDirection::AtLeast)
                            ? (composed >= effective)
                            : (composed <= effective);
    const std::uint64_t shortfall = (assessment.direction == CompareDirection::AtLeast)
                                        ? (assessment.required_value - composed)
                                        : (composed - assessment.required_value);
    std::uint32_t applied_ppm = 0;
    if (!relative_ppm(assessment.required_value, shortfall, applied_ppm)) {
      applied_ppm = 1000000u;
    }
    if (within) {
      assessment.status = ObligationStatus::Degraded;
      assessment.effective_limit = effective;
      assessment.relaxation_applied_ppm = applied_ppm;
      assessment.detail = "requirement met inside the permitted relaxation window";
    } else if (report_only) {
      assessment.status = ObligationStatus::Degraded;
      assessment.relaxation_reported_only = true;
      assessment.effective_limit = composed;
      assessment.relaxation_applied_ppm = applied_ppm;
      assessment.detail = "violation reported under a report-only violation policy";
    } else {
      assessment.status = ObligationStatus::Violated;
      assessment.effective_limit = effective;
      assessment.detail = "shortfall exceeds the permitted relaxation window";
    }
    decision.obligations.push_back(std::move(assessment));
  }

  // -------------------------------------------------------------------------
  // 6. Roll per-obligation findings into per-resource statuses and the final
  //    outcome.
  // -------------------------------------------------------------------------
  for (const Resolution& resolution : resolutions) {
    ComponentStatus status = resolution.status;
    std::string status_reason = resolution.reason;
    bool lacks_evidence = status == ComponentStatus::Unknown;
    if (status == ComponentStatus::Satisfied || status == ComponentStatus::Degraded) {
      // The enumerator order is the severity order; the first finding of the
      // highest severity gives the reason.
      const auto raise = [&status, &status_reason](ComponentStatus value, std::string text) {
        if (static_cast<std::uint8_t>(value) > static_cast<std::uint8_t>(status)) {
          status = value;
          status_reason = std::move(text);
        }
      };
      for (std::size_t i = 0; i < plan.size(); ++i) {
        const ObligationPlan& item = plan[i];
        const ObligationAssessment& assessment = decision.obligations[i];
        if (item.kind == ObligationKind::DisjointPaths) {
          continue;
        }
        const RawValue value = component_value(item, resolution, klass, policy,
                                               inputs.current_epoch, inputs.now_ms);
        if (value.stale) {
          raise(ComponentStatus::Stale, value.detail);
          continue;
        }
        if (!value.present) {
          lacks_evidence = true;
          raise(ComponentStatus::Unknown, value.detail);
          continue;
        }
        ObligationStatus finding = judge(item, value.value, relaxation_window_ppm, report_only);
        // A sum can fail although every summand is small enough on its own: the
        // component that binds the obligation carries its status.
        if (finding == ObligationStatus::Satisfied &&
            assessment.binding_resource == resolution.resource) {
          finding = assessment.status;
        }
        if (finding == ObligationStatus::Violated) {
          raise(ComponentStatus::Violated, item.id.str() + " is violated");
        } else if (finding == ObligationStatus::Degraded) {
          raise(ComponentStatus::Degraded, item.id.str() + " is met only by relaxation");
        }
      }
    }
    if (lacks_evidence) {
      ++decision.unknown_components;
    }

    ResourceAssessment resource;
    resource.resource = resolution.resource;
    resource.diversity_domain = resolution.declared_domain;
    resource.role = resolution.role;
    resource.bound_capability_generation = resolution.bound_generation;
    resource.observed_capability_generation = resolution.observed_generation;
    resource.observed_incarnation = resolution.observed_incarnation;
    resource.self_declared_degraded = resolution.self_declared_degraded;
    resource.status = status;
    resource.reason = short_text(status_reason);
    decision.resources.push_back(std::move(resource));
  }

  for (const ObligationAssessment& assessment : decision.obligations) {
    switch (assessment.status) {
      case ObligationStatus::Satisfied:
      case ObligationStatus::NotApplicable:
        break;
      case ObligationStatus::Degraded: {
        DegradationReason degradation;
        degradation.kind = assessment.kind;
        degradation.id = assessment.id;
        degradation.resource = assessment.binding_resource;
        degradation.relaxation_ppm = assessment.relaxation_applied_ppm;
        degradation.reported_only = assessment.relaxation_reported_only;
        degradation.detail = assessment.detail;
        decision.degradations.push_back(std::move(degradation));
        if (decision.degradations.size() > limits::kMaxDegradations) {
          decision.degradations.resize(limits::kMaxDegradations);
        }
        merge(outcome, Outcome::SupportedDegraded);
        break;
      }
      case ObligationStatus::Violated:
        ++decision.violated_obligations;
        merge(outcome, Outcome::Unsupported);
        break;
      case ObligationStatus::Unknown:
        merge(outcome, Outcome::Unknown);
        break;
      case ObligationStatus::Unavailable:
        merge(outcome, Outcome::Unsupported);
        break;
      case ObligationStatus::Stale:
        merge(outcome, Outcome::Stale);
        break;
    }
  }

  // The policy budget for unknown components is a reporting tolerance only:
  // it can never turn UNKNOWN into a positive verdict, so no branch here may
  // remove Outcome::Unknown from the merged outcome.

  // -------------------------------------------------------------------------
  // 7. Binding obligation selection and explanation.
  // -------------------------------------------------------------------------
  auto select = [&decision](ObligationStatus status) -> const ObligationAssessment* {
    for (const ObligationAssessment& assessment : decision.obligations) {
      if (assessment.status == status) {
        return &assessment;
      }
    }
    return nullptr;
  };

  const ObligationAssessment* binding = nullptr;
  switch (outcome) {
    case Outcome::Stale:
      binding = select(ObligationStatus::Stale);
      break;
    case Outcome::Unsupported:
      binding = select(ObligationStatus::Unavailable);
      if (binding == nullptr) {
        binding = select(ObligationStatus::Violated);
      }
      break;
    case Outcome::Unknown:
      binding = select(ObligationStatus::Unknown);
      break;
    case Outcome::SupportedDegraded:
      for (const ObligationAssessment& assessment : decision.obligations) {
        if (assessment.status != ObligationStatus::Degraded) {
          continue;
        }
        if (binding == nullptr ||
            assessment.relaxation_applied_ppm > binding->relaxation_applied_ppm) {
          binding = &assessment;
        }
      }
      break;
    case Outcome::Supported:
      for (const ObligationAssessment& assessment : decision.obligations) {
        if (assessment.status != ObligationStatus::Satisfied) {
          continue;
        }
        if (binding == nullptr || assessment.headroom_ppm < binding->headroom_ppm) {
          binding = &assessment;
        }
      }
      break;
    case Outcome::Conflict:
      decision.binding_obligation = conflict_obligation;
      decision.binding_resource = conflict_resource;
      break;
    case Outcome::Rejected:
      break;
  }

  if (binding != nullptr) {
    decision.binding_obligation = binding->kind;
    decision.binding_resource = binding->binding_resource;
    if (reason.empty()) {
      reason = binding->id.str();
      reason += " is the binding obligation on this path";
    }
  }

  // -------------------------------------------------------------------------
  // 8. Authority vector, continued: the evidence that justified the verdict.
  // -------------------------------------------------------------------------
  for (const Resolution& resolution : resolutions) {
    if (resolution.capability != nullptr) {
      decision.authority.push_back(
          AuthorityEntry{AuthorityEntry::Dimension::Capability, resolution.resource.str(),
                         resolution.capability->generation, resolution.capability->digest.hex(),
                         resolution.capability->epoch,
                         resolution.capability->provenance.origin()});
    }
    if (resolution.reservation != nullptr) {
      decision.authority.push_back(
          AuthorityEntry{AuthorityEntry::Dimension::Reservation, resolution.resource.str(),
                         resolution.reservation->generation, resolution.reservation->digest.hex(),
                         resolution.reservation->epoch,
                         resolution.reservation->provenance.origin()});
    }
  }
  if (decision.authority.size() > limits::kMaxAuthorityEntries) {
    decision.authority.resize(limits::kMaxAuthorityEntries);
  }

  decision.outcome = outcome;
  decision.primary_reason =
      reason.empty() ? (is_positive(outcome) ? std::string("all required obligations are satisfied")
                                             : std::string("no binding finding"))
                     : short_text(reason);
  decision.decision_digest = compute_decision_digest(decision);
  return decision;
}



}  // namespace qosfabric
