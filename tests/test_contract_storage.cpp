// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The durability promises of the store and of the record encoding: whatever was
// accepted can be read back, nothing acknowledged is lost, and an inspection
// changes nothing.

#include "harness.hpp"
#include "tempdir.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "qosfabric/qosfabric.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace qosfabric;

namespace {

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

std::vector<std::uint8_t> bytes_of(const std::string& text) {
  return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::vector<std::uint8_t> epoch_record(std::uint64_t epoch) {
  ByteWriter writer;
  writer.u64(epoch);
  return writer.data();
}

StoreOptions store_options(const std::string& directory) {
  StoreOptions options;
  options.directory = directory;
  return options;
}

RegistryOptions registry_options(const std::string& directory) {
  RegistryOptions options;
  options.directory = directory;
  return options;
}

bool holds(const Store& store, const std::string& payload) {
  const std::vector<LogRecord>& records = store.replayed();
  return std::any_of(records.begin(), records.end(), [&payload](const LogRecord& record) {
    return record.payload == bytes_of(payload);
  });
}

// Every file of a directory with its bytes.
std::map<std::string, std::vector<std::uint8_t>> contents(const std::string& directory) {
  std::map<std::string, std::vector<std::uint8_t>> out;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    std::ifstream file(entry.path(), std::ios::binary);
    out[entry.path().filename().string()] =
        bytes_of(std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()));
  }
  return out;
}

void put_file(const std::string& path, const std::string& text) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << text;
}

std::string snapshot_path(const std::string& directory) {
  for (const auto& entry : contents(directory)) {
    if (entry.first.rfind("SNAPSHOT-", 0) == 0) {
      return directory + "/" + entry.first;
    }
  }
  return {};
}

// A store with one record inside a snapshot and one in the log behind it.
std::string make_compacted_store(const std::string& directory) {
  auto store = Store::Open(store_options(directory));
  if (!store || !(*store)->Append(RecordType::EpochAdvance, epoch_record(7)) ||
      !(*store)->WriteSnapshot(bytes_of("snapshot-body")) ||
      !(*store)->Append(RecordType::PublishClass, bytes_of("after-snapshot")) ||
      !(*store)->Close()) {
    return {};
  }
  return (*store)->store_id();
}

Policy make_policy(std::uint64_t generation) {
  Policy value;
  value.id = PolicyId{"strict"};
  value.generation = Generation{generation};
  return value;
}

ResourceCapability make_capability(FabricEpoch epoch, std::uint64_t incarnation) {
  ResourceCapability value;
  value.resource = ResourceId{"r1"};
  value.generation = Generation{1};
  value.epoch = epoch;
  value.publisher = PublisherId{"bus-1"};
  value.incarnation = PublisherIncarnation{incarnation};
  value.published_at_ms = kNow;
  value.expires_at_ms = kNow + 600'000;
  value.state = CapabilityState::Available;
  value.supported_rate_bps = 5'000'000;
  value.diversity_domain = DiversityDomain{"d1"};
  return value;
}

#if defined(_WIN32)
// Another program holds a file so that it can be replaced but not read.
class UnreadableFile {
 public:
  explicit UnreadableFile(const std::string& path)
      : handle_(::CreateFileW(std::filesystem::path(path).wstring().c_str(), GENERIC_READ,
                              FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr)) {}
  ~UnreadableFile() {
    if (handle_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(handle_);
    }
  }
  UnreadableFile(const UnreadableFile&) = delete;
  UnreadableFile& operator=(const UnreadableFile&) = delete;
  [[nodiscard]] bool held() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

 private:
  HANDLE handle_;
};
#endif

}  // namespace

// ---------------------------------------------------------------------------
// Definitions
// ---------------------------------------------------------------------------

QOS_TEST(unavailable_capability_without_a_domain_survives_a_restart) {
  qostest::TempDir directory("contract-domain");
  {
    auto registry = Registry::Open(registry_options(directory.path()));
    QOS_REQUIRE(registry.has_value());
    (*registry)->set_now_millis(kNow);
    QOS_REQUIRE((*registry)
                    ->RegisterPublisher(PublisherId{"bus-1"}, PublisherIncarnation{1},
                                        BootId::generate(), 60'000, "boot-1")
                    .has_value());
    ResourceCapability gone = make_capability((*registry)->current_epoch(), 1);
    gone.state = CapabilityState::Unavailable;
    gone.diversity_domain = DiversityDomain{};
    QOS_REQUIRE((*registry)->PublishCapability(gone).has_value());
    QOS_REQUIRE((*registry)->Close().has_value());
  }
  auto registry = Registry::Open(registry_options(directory.path()));
  QOS_REQUIRE(registry.has_value());
  const auto held = (*registry)->LatestCapability(ResourceId{"r1"});
  QOS_REQUIRE(held.has_value());
  QOS_CHECK(held->state == CapabilityState::Unavailable);
  QOS_CHECK(held->diversity_domain.empty());
}

QOS_TEST(the_order_of_denied_classes_is_not_equivocation) {
  qostest::TempDir directory("contract-denied");
  auto registry = Registry::Open(registry_options(directory.path()));
  QOS_REQUIRE(registry.has_value());
  Policy first = make_policy(1);
  first.denied_classes = {QoSClassId{"net.bulk"}, QoSClassId{"net.voice"}};
  Policy second = make_policy(1);
  second.denied_classes = {QoSClassId{"net.voice"}, QoSClassId{"net.bulk"}};
  QOS_REQUIRE((*registry)->PublishPolicy(first, "unit-test").has_value());
  QOS_CHECK((*registry)->PublishPolicy(second, "unit-test").has_value());
  QOS_CHECK((*registry)->conflicts().empty());
  second.denied_classes.pop_back();
  QOS_CHECK_EQ((*registry)->PublishPolicy(second, "unit-test").code(), ErrorCode::Conflict);
}

QOS_TEST(a_restarted_publisher_may_repeat_its_declaration) {
  qostest::TempDir directory("contract-reassert");
  auto registry = Registry::Open(registry_options(directory.path()));
  QOS_REQUIRE(registry.has_value());
  (*registry)->set_now_millis(kNow);
  for (std::uint64_t incarnation = 1; incarnation <= 2; ++incarnation) {
    QOS_REQUIRE((*registry)
                    ->RegisterPublisher(PublisherId{"bus-1"}, PublisherIncarnation{incarnation},
                                        BootId::generate(), 60'000, "boot")
                    .has_value());
    QOS_CHECK((*registry)
                  ->PublishCapability(make_capability((*registry)->current_epoch(), incarnation))
                  .has_value());
  }
  QOS_CHECK((*registry)->conflicts().empty());
  // Different content at the same generation is still equivocation.
  ResourceCapability other = make_capability((*registry)->current_epoch(), 2);
  other.supported_rate_bps = 1;
  QOS_CHECK_EQ((*registry)->PublishCapability(other).code(), ErrorCode::Conflict);

  Reservation reservation;
  reservation.incarnation = PublisherIncarnation{1};
  Reservation repeated = reservation;
  repeated.incarnation = PublisherIncarnation{2};
  QOS_CHECK(compute_digest(reservation) == compute_digest(repeated));
}

QOS_TEST(undefined_enum_values_do_not_validate) {
  QoSClass klass;
  klass.id = QoSClassId{"net.voice"};
  klass.generation = Generation{1};
  QOS_CHECK(validate(klass).has_value());
  klass.isolation = static_cast<IsolationLevel>(9);
  QOS_CHECK(!validate(klass).has_value());
  klass.isolation = IsolationLevel::None;
  klass.treatment = static_cast<TreatmentMode>(9);
  QOS_CHECK(!validate(klass).has_value());

  ResourceCapability capability = make_capability(FabricEpoch{1}, 1);
  QOS_CHECK(validate(capability).has_value());
  capability.state = static_cast<CapabilityState>(9);
  QOS_CHECK(!validate(capability).has_value());

  Path path;
  path.id = PathId{"p1"};
  path.generation = Generation{1};
  PathComponent component;
  component.resource = ResourceId{"r1"};
  component.capability_generation = Generation{1};
  component.diversity_domain = DiversityDomain{"d1"};
  path.components.push_back(component);
  QOS_CHECK(validate(path).has_value());
  path.components.front().role = static_cast<PathRole>(9);
  QOS_CHECK(!validate(path).has_value());
}

// ---------------------------------------------------------------------------
// Recovery
// ---------------------------------------------------------------------------

QOS_TEST(a_manifest_rebuilt_after_compaction_keeps_identity_and_epoch) {
  qostest::TempDir directory("contract-rebuild");
  const std::string path = directory.child("s");
  const std::string identity = make_compacted_store(path);
  QOS_REQUIRE(!identity.empty());
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_CHECK_EQ((*store)->durable_epoch().value(), std::uint64_t{7});
    QOS_REQUIRE((*store)->Close().has_value());
  }
  QOS_REQUIRE(remove_file(path + "/MANIFEST.qfm").has_value());
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_CHECK((*store)->recovery().manifest_rebuilt);
    QOS_CHECK_EQ((*store)->store_id(), identity);
    QOS_CHECK_EQ((*store)->durable_epoch().value(), std::uint64_t{7});
    QOS_CHECK((*store)->snapshot_bytes() == bytes_of("snapshot-body"));
    QOS_CHECK(holds(**store, "after-snapshot"));
    QOS_REQUIRE((*store)->Close().has_value());
  }

  // A snapshot written by version 1 of the format still loads.
  const std::string old_path = directory.child("old");
  QOS_REQUIRE(ensure_directory(old_path).has_value());
  const std::vector<std::uint8_t> payload = bytes_of("first-format");
  ByteWriter writer;
  writer.raw("QOSFSNP1", 8);
  writer.u16(1);
  writer.u16(0);
  writer.u64(5);
  writer.bytes(payload);
  writer.u32(crc32c(payload.data(), payload.size()));
  QOS_REQUIRE(write_file_atomic(old_path + "/SNAPSHOT-5.qsn", writer.data()).has_value());
  auto store = Store::Open(store_options(old_path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK((*store)->snapshot_bytes() == payload);
}

QOS_TEST(a_lost_snapshot_is_refused_not_opened_as_an_empty_store) {
  qostest::TempDir directory("contract-lost-snapshot");
  // The manifest references a snapshot that is gone.
  const std::string first = directory.child("a");
  QOS_REQUIRE(!make_compacted_store(first).empty());
  QOS_REQUIRE(remove_file(snapshot_path(first)).has_value());
  QOS_CHECK_EQ(Store::Open(store_options(first)).code(), ErrorCode::Corrupt);

  // The manifest is gone and the only snapshot is damaged: it is not removed.
  const std::string second = directory.child("b");
  QOS_REQUIRE(!make_compacted_store(second).empty());
  QOS_REQUIRE(remove_file(second + "/MANIFEST.qfm").has_value());
  const std::string damaged = snapshot_path(second);
  auto bytes = read_file(damaged, 1u << 20);
  QOS_REQUIRE(bytes.has_value());
  bytes->back() = static_cast<std::uint8_t>(bytes->back() ^ 0x01u);
  QOS_REQUIRE(write_file_atomic(damaged, *bytes).has_value());
  QOS_CHECK_EQ(Store::Open(store_options(second)).code(), ErrorCode::Corrupt);
  QOS_CHECK_EQ(snapshot_path(second), damaged);
}

QOS_TEST(a_missing_log_is_refused_not_opened_as_an_empty_store) {
  qostest::TempDir directory("contract-lost-log");
  const std::string path = directory.child("s");
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_REQUIRE((*store)->Append(RecordType::PublishClass, bytes_of("kept")).has_value());
    QOS_REQUIRE((*store)->Close().has_value());
  }
  QOS_REQUIRE(remove_file(path + "/WAL.qwl").has_value());
  QOS_CHECK_EQ(Store::Open(store_options(path)).code(), ErrorCode::Corrupt);
}

QOS_TEST(a_smaller_record_budget_does_not_discard_long_records) {
  qostest::TempDir directory("contract-budget");
  const std::string path = directory.child("s");
  const std::string record(1000, 'x');
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_REQUIRE((*store)->Append(RecordType::PublishClass, bytes_of(record)).has_value());
  }
  StoreOptions smaller = store_options(path);
  smaller.max_record_bytes = 256;
  auto store = Store::Open(smaller);
  QOS_REQUIRE(store.has_value());
  QOS_CHECK_EQ((*store)->recovery().truncated_tail_bytes, std::uint64_t{0});
  QOS_CHECK(holds(**store, record));
}

QOS_TEST(a_record_of_a_newer_format_is_never_cut_away) {
  qostest::TempDir directory("contract-newer");
  const std::string path = directory.child("s");
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_REQUIRE((*store)->Append(RecordType::PublishClass, bytes_of("kept")).has_value());
  }
  ByteWriter body;
  body.u16(2);
  body.u16(static_cast<std::uint16_t>(RecordType::PublishClass));
  body.u8(0);
  body.u64(3);
  body.u64(0);
  body.bytes(bytes_of("newer"));
  ByteWriter frame;
  frame.u32(static_cast<std::uint32_t>(body.size()));
  frame.u32(crc32c(body.data().data(), body.size()));
  frame.raw(body.data().data(), body.size());
  const std::string log = path + "/WAL.qwl";
  auto bytes = read_file(log, 1u << 20);
  QOS_REQUIRE(bytes.has_value());
  bytes->insert(bytes->end(), frame.data().begin(), frame.data().end());
  QOS_REQUIRE(write_file_atomic(log, *bytes).has_value());

  StoreOptions repair = store_options(path);
  repair.repair_truncate_corrupt_tail = true;
  QOS_CHECK_EQ(Store::Open(repair).code(), ErrorCode::VersionMismatch);
  const auto after = read_file(log, 1u << 20);
  QOS_REQUIRE(after.has_value());
  QOS_CHECK(*after == *bytes);
}

QOS_TEST(files_that_are_not_the_stores_stay_where_they_are) {
  qostest::TempDir directory("contract-foreign");
  const std::string path = directory.child("s");
  QOS_REQUIRE(!make_compacted_store(path).empty());
  put_file(path + "/notes.tmp", "mine");
  put_file(path + "/SNAPSHOT-copy.qsn", "mine");
  put_file(path + "/MANIFEST.qfm.tmp", "left by a crash");
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  const auto files = contents(path);
  QOS_CHECK_EQ(files.count("notes.tmp"), std::size_t{1});
  QOS_CHECK_EQ(files.count("SNAPSHOT-copy.qsn"), std::size_t{1});
  QOS_CHECK_EQ(files.count("MANIFEST.qfm.tmp"), std::size_t{0});
}

QOS_TEST(a_file_name_outside_the_code_page_does_not_end_the_program) {
  qostest::TempDir directory("contract-names");
  const std::string path = directory.child("s");
  QOS_REQUIRE(ensure_directory(path).has_value());
  const std::u8string name = u8"\u65E5\u672C\u8A9E.txt";
  std::ofstream(std::filesystem::path(path) / std::filesystem::path(name)) << "x";
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  const auto entries = list_directory(path);
  QOS_REQUIRE(entries.has_value());
  const std::string expected(name.begin(), name.end());
  QOS_CHECK(std::find(entries->begin(), entries->end(), expected) != entries->end());
}

#if defined(_WIN32)
QOS_TEST(a_manifest_that_cannot_be_read_is_not_a_missing_manifest) {
  qostest::TempDir directory("contract-held-manifest");
  const std::string path = directory.child("s");
  QOS_REQUIRE(!make_compacted_store(path).empty());
  const auto before = contents(path);
  {
    UnreadableFile held(path + "/MANIFEST.qfm");
    QOS_REQUIRE(held.held());
    QOS_CHECK_EQ(read_file(path + "/MANIFEST.qfm", 1u << 20).code(), ErrorCode::IoError);
    QOS_CHECK_EQ(Store::Open(store_options(path)).code(), ErrorCode::IoError);
  }
  QOS_CHECK(contents(path) == before);
}

QOS_TEST(artifacts_that_cannot_be_read_are_not_passed_over) {
  qostest::TempDir directory("contract-held-artifacts");
  for (const bool snapshot : {true, false}) {
    const std::string path = directory.child(snapshot ? "snapshot" : "log");
    const std::string identity = make_compacted_store(path);
    QOS_REQUIRE(!identity.empty());
    QOS_REQUIRE(remove_file(path + "/MANIFEST.qfm").has_value());
    {
      UnreadableFile held(snapshot ? snapshot_path(path) : path + "/WAL.qwl");
      QOS_REQUIRE(held.held());
      QOS_CHECK(!Store::Open(store_options(path)).has_value());
    }
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_CHECK_EQ((*store)->store_id(), identity);
    QOS_CHECK((*store)->snapshot_bytes() == bytes_of("snapshot-body"));
    QOS_CHECK(holds(**store, "after-snapshot"));
  }
}
#endif

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

#if defined(_WIN32)
QOS_TEST(a_failed_append_leaves_nothing_in_the_log) {
  qostest::TempDir directory("contract-partial");
  const std::string path = directory.child("s");
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    // The disk refuses everything beyond the first 20,000 bytes of the frame.
    HANDLE disk = ::CreateFileW(std::filesystem::path(path + "/WAL.qwl").wstring().c_str(),
                                GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    QOS_REQUIRE(disk != INVALID_HANDLE_VALUE);
    OVERLAPPED region{};
    region.Offset = static_cast<DWORD>((*store)->wal_bytes() + 20'000);
    const bool locked = ::LockFileEx(disk, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                                     1u << 24, 0, &region) != 0;
    const bool refused =
        !(*store)->Append(RecordType::PublishClass, bytes_of(std::string(100'000, 'x')));
    ::UnlockFileEx(disk, 0, 1u << 24, 0, &region);
    ::CloseHandle(disk);
    QOS_REQUIRE(locked);
    QOS_REQUIRE(refused);
    QOS_REQUIRE((*store)->Append(RecordType::PublishClass, bytes_of("acknowledged")).has_value());
  }
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK_EQ((*store)->replayed().size(), std::size_t{1});
  QOS_CHECK(holds(**store, "acknowledged"));
}
#endif

QOS_TEST(the_largest_snapshot_can_be_loaded_again) {
  qostest::TempDir directory("contract-largest");
  const std::string path = directory.child("s");
  const std::vector<std::uint8_t> largest(limits::kMaxSnapshotBytes, 0x5A);
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_REQUIRE((*store)->WriteSnapshot(largest).has_value());
    QOS_CHECK((*store)->Verify().has_value());
    QOS_REQUIRE((*store)->Close().has_value());
  }
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK((*store)->snapshot_bytes() == largest);
}

QOS_TEST(a_log_budget_that_is_accepted_can_be_read_back) {
  qostest::TempDir directory("contract-log-budget");
  StoreOptions options = store_options(directory.child("s"));
  options.max_wal_bytes = std::uint64_t{1} << 30;
  {
    auto store = Store::Open(options);
    if (!store) {
      QOS_CHECK_EQ(store.code(), ErrorCode::InvalidArgument);
      return;
    }
    const std::vector<std::uint8_t> record(limits::kMaxWalRecordBytes - 64, 0x41);
    for (int i = 0; i < 17; ++i) {
      QOS_REQUIRE((*store)->Append(RecordType::PublishClass, record).has_value());
    }
  }
  QOS_CHECK(Store::Open(options).has_value());
}

QOS_TEST(a_staged_mutation_always_has_room_for_its_commit) {
  qostest::TempDir directory("contract-reserve");
  StoreOptions options = store_options(directory.child("s"));
  options.max_wal_bytes = 4096;
  for (std::size_t size = 40; size < 100; size += 9) {
    options.directory = directory.child(("s" + std::to_string(size)).c_str());
    auto store = Store::Open(options);
    QOS_REQUIRE(store.has_value());
    bool exhausted = false;
    while (!exhausted) {
      const auto attempt =
          (*store)->Stage(RecordType::PublishClass, std::vector<std::uint8_t>(size, 0x41));
      if (!attempt) {
        QOS_CHECK_EQ(attempt.code(), ErrorCode::CapacityExhausted);
        exhausted = true;
        continue;
      }
      QOS_REQUIRE((*store)->Commit(*attempt, sha256("applied")).has_value());
    }
    QOS_CHECK((*store)->wal_bytes() <= options.max_wal_bytes);
    QOS_REQUIRE((*store)->Close().has_value());
  }
}

QOS_TEST(a_commit_that_could_not_be_replayed_is_refused) {
  qostest::TempDir directory("contract-retired");
  const std::string path = directory.child("s");
  bool acknowledged = false;
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    const auto attempt = (*store)->Stage(RecordType::PublishClass, bytes_of("in-flight"));
    QOS_REQUIRE(attempt.has_value());
    QOS_REQUIRE((*store)->WriteSnapshot(bytes_of("without it")).has_value());
    acknowledged = (*store)->Commit(*attempt, sha256("applied")).has_value();
    QOS_CHECK(!(*store)->Commit(AttemptId{9999}, sha256("applied")).has_value());
    QOS_REQUIRE((*store)->Close().has_value());
    // A closed store accepts nothing more, a snapshot included.
    QOS_CHECK(!(*store)->WriteSnapshot(bytes_of("late")).has_value());
  }
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK_EQ(holds(**store, "in-flight"), acknowledged);
}

QOS_TEST(a_record_the_next_open_would_refuse_is_not_accepted) {
  qostest::TempDir directory("contract-journalable");
  const std::string path = directory.child("s");
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_CHECK(!(*store)->Append(RecordType::EpochAdvance, bytes_of("short")).has_value());
    QOS_CHECK(!(*store)->Append(RecordType::Unknown, bytes_of("x")).has_value());
    QOS_CHECK(!(*store)->Append(RecordType::MutationCommit, bytes_of("x")).has_value());
    QOS_CHECK((*store)->Append(RecordType::PublishClass, bytes_of("good")).has_value());
  }
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK(holds(**store, "good"));
}

QOS_TEST(an_adopted_identity_outlives_the_manifest) {
  qostest::TempDir directory("contract-adopt");
  const std::string path = directory.child("s");
  const std::string adopted = sha256("adopted").hex();
  {
    auto store = Store::Open(store_options(path));
    QOS_REQUIRE(store.has_value());
    QOS_CHECK(!(*store)->AdoptStoreIdentity("not a digest").has_value());
    QOS_REQUIRE((*store)->AdoptStoreIdentity(adopted).has_value());
    QOS_REQUIRE((*store)->Close().has_value());
  }
  QOS_REQUIRE(remove_file(path + "/MANIFEST.qfm").has_value());
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK_EQ((*store)->store_id(), adopted);
}

// ---------------------------------------------------------------------------
// Owners and observers
// ---------------------------------------------------------------------------

QOS_TEST(a_second_owner_cannot_lose_what_the_first_acknowledged) {
  qostest::TempDir directory("contract-owner");
  const std::string path = directory.child("s");
  {
    auto first = Store::Open(store_options(path));
    QOS_REQUIRE(first.has_value());
    {
      // What a compaction of a store that is being served does.
      auto second = Store::Open(store_options(path));
      QOS_CHECK_EQ(second.code(), ErrorCode::Conflict);
      if (second) {
        (void)(*second)->Append(RecordType::EpochAdvance, epoch_record(2));
        (void)(*second)->WriteSnapshot(bytes_of("snapshot of the second"));
      }
    }
    const auto attempt = (*first)->Stage(RecordType::PublishClass, bytes_of("acknowledged"));
    QOS_REQUIRE(attempt.has_value());
    QOS_REQUIRE((*first)->Commit(*attempt, sha256("applied")).has_value());
  }
  auto store = Store::Open(store_options(path));
  QOS_REQUIRE(store.has_value());
  QOS_CHECK(holds(**store, "acknowledged"));
}

QOS_TEST(an_observer_leaves_a_running_store_alone) {
  qostest::TempDir directory("contract-observer");
  const std::string path = directory.child("s");
  auto owner = Registry::Open(registry_options(path));
  QOS_REQUIRE(owner.has_value());
  QOS_REQUIRE((*owner)->PublishPolicy(make_policy(1), "unit-test").has_value());
  // The owner is in the middle of a compaction: nothing here is an orphan yet.
  put_file(path + "/SNAPSHOT-900.qsn", "written, not published");
  put_file(path + "/MANIFEST.qfm.tmp", "being written");
  const auto before = contents(path);

  RegistryOptions options = registry_options(path);
  options.claim_authority = false;
  {
    auto observer = Registry::Open(options);
    QOS_REQUIRE(observer.has_value());
    QOS_CHECK_EQ((*observer)->counts().policies, std::size_t{1});
    QOS_CHECK((*observer)->Verify().has_value());
    QOS_CHECK(!(*observer)->PublishPolicy(make_policy(2), "unit-test").has_value());
    QOS_CHECK((*observer)->Close().has_value());
  }
  QOS_CHECK(contents(path) == before);
  QOS_CHECK((*owner)->PublishPolicy(make_policy(2), "unit-test").has_value());
}

QOS_TEST(an_observer_reports_a_torn_tail_and_leaves_it) {
  qostest::TempDir directory("contract-observed-tail");
  const std::string path = directory.child("s");
  {
    auto registry = Registry::Open(registry_options(path));
    QOS_REQUIRE(registry.has_value());
    QOS_REQUIRE((*registry)->PublishPolicy(make_policy(1), "unit-test").has_value());
    QOS_REQUIRE((*registry)->PublishPolicy(make_policy(2), "unit-test").has_value());
  }
  auto log = read_file(path + "/WAL.qwl", 1u << 20);
  QOS_REQUIRE(log.has_value());
  log->resize(log->size() - 5);
  QOS_REQUIRE(write_file_atomic(path + "/WAL.qwl", *log).has_value());
  const auto before = contents(path);

  RegistryOptions options = registry_options(path);
  options.claim_authority = false;
  {
    auto observer = Registry::Open(options);
    QOS_REQUIRE(observer.has_value());
    QOS_CHECK((*observer)->recovery().truncated_tail_bytes > 0);
    QOS_CHECK_EQ((*observer)->counts().policies, std::size_t{1});
    QOS_CHECK((*observer)->Verify().has_value());
    QOS_CHECK((*observer)->Close().has_value());
  }
  QOS_CHECK(contents(path) == before);
  auto owner = Registry::Open(registry_options(path));
  QOS_REQUIRE(owner.has_value());
  QOS_CHECK((*owner)->recovery().truncated_tail_bytes > 0);
}

QOS_TEST(an_observer_never_creates_a_store) {
  qostest::TempDir directory("contract-observed-nothing");
  RegistryOptions options = registry_options(directory.child("mistyped"));
  options.claim_authority = false;
  QOS_CHECK_EQ(Registry::Open(options).code(), ErrorCode::NotFound);
  QOS_CHECK(!std::filesystem::exists(directory.child("mistyped")));
  options.directory = directory.path();
  QOS_CHECK_EQ(Registry::Open(options).code(), ErrorCode::NotFound);
  QOS_CHECK(contents(directory.path()).empty());
}
