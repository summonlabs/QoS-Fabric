// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.

#include "qosfabric/store.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "qosfabric/checked.hpp"
#include "qosfabric/serialize.hpp"
#include "qosfabric/version.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#include <share.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace qosfabric {
namespace {

constexpr char kManifestMagic[8] = {'Q', 'O', 'S', 'F', 'M', 'N', 'F', '1'};
constexpr char kSnapshotMagic[8] = {'Q', 'O', 'S', 'F', 'S', 'N', 'P', '1'};
constexpr std::uint16_t kFrameVersion = 1;
constexpr std::size_t kFrameHeaderBytes = 8;    // length + checksum
constexpr std::size_t kRecordHeaderBytes = 25;  // version, type, flags, seq, attempt, body length
constexpr std::uint16_t kSnapshotVersion = 2;  // 1 did not carry the store identity and epoch
constexpr std::size_t kSnapshotOverheadBytes = 8 + 2 + 2 + 8 + Digest256::kBytes + 8 + 4 + 4;
// What every other frame leaves free in the log budget, so that a mutation whose
// intent was accepted can always be committed and the log can always be closed.
constexpr std::size_t kCommitFrameBytes =
    kFrameHeaderBytes + kRecordHeaderBytes + 8 + Digest256::kBytes;
constexpr std::size_t kShutdownFrameBytes = kFrameHeaderBytes + kRecordHeaderBytes;
constexpr std::size_t kMaxWalScanBytes = limits::kMaxSnapshotBytes + (1u << 20);

enum FrameFlags : std::uint8_t {
  kFlagNone = 0,
  kFlagHasAttempt = 1u << 0,
};

std::string manifest_file_name() { return "MANIFEST.qfm"; }
std::string wal_file_name() { return "WAL.qwl"; }
std::string snapshot_prefix() { return "SNAPSHOT-"; }
std::string snapshot_suffix() { return ".qsn"; }

std::string snapshot_file_name(std::uint64_t sequence) {
  return snapshot_prefix() + std::to_string(sequence) + snapshot_suffix();
}

// Recognizes the snapshot names this store writes, and nothing else.
bool parse_snapshot_name(const std::string& name, std::uint64_t& sequence) {
  const std::size_t affixes = snapshot_prefix().size() + snapshot_suffix().size();
  if (name.size() <= affixes) {
    return false;
  }
  const std::string digits = name.substr(snapshot_prefix().size(), name.size() - affixes);
  if (digits.find_first_not_of("0123456789") != std::string::npos) {
    return false;
  }
  sequence = std::strtoull(digits.c_str(), nullptr, 10);
  return name == snapshot_file_name(sequence);
}

#ifdef _WIN32
std::wstring widen(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length);
  return out;
}

std::string narrow(const std::wstring& text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0, nullptr,
                                           nullptr);
  if (length <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length,
                        nullptr, nullptr);
  return out;
}
#endif

// Normalizes a UTF-8 path to the platform-native separator form.
std::string native_path(const std::string& utf8) {
#ifdef _WIN32
  std::wstring wide = widen(utf8);
  for (wchar_t& ch : wide) {
    if (ch == L'/') {
      ch = L'\\';
    }
  }
  return narrow(wide);
#else
  return utf8;
#endif
}

// Builds a native filesystem path from a UTF-8 string. Using the platform
// path type avoids the deprecated std::filesystem::u8path overloads while
// still round-tripping non-ASCII store directories on Windows.
std::filesystem::path fs_path(const std::string& utf8) {
#ifdef _WIN32
  return std::filesystem::path(widen(utf8));
#else
  return std::filesystem::path(utf8);
#endif
}

std::FILE* open_file(const std::string& path, const char* mode) {
#ifdef _WIN32
  const std::wstring wide = widen(path);
  std::wstring wide_mode;
  for (const char* p = mode; *p != 0; ++p) {
    wide_mode.push_back(static_cast<wchar_t>(*p));
  }
  // Share both ways: the store keeps the write-ahead log open for appending
  // for the whole lifetime of the process, and verification must still be able
  // to read it back without a second handle being denied.
  return ::_wfsopen(wide.c_str(), wide_mode.c_str(), _SH_DENYNO);
#else
  return std::fopen(path.c_str(), mode);
#endif
}

int file_descriptor(std::FILE* handle) {
#ifdef _WIN32
  return ::_fileno(handle);
#else
  return ::fileno(handle);
#endif
}

std::string join_path(const std::string& directory, const std::string& leaf) {
  if (directory.empty()) {
    return leaf;
  }
  const char last = directory.back();
  if (last == '/' || last == '\\') {
    return directory + leaf;
  }
  return directory + "/" + leaf;
}

void store_le(std::uint64_t value, std::uint8_t* out, std::size_t width) {
  for (std::size_t i = 0; i < width; ++i) {
    out[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
  }
}

std::uint64_t load_le(const std::uint8_t* in, std::size_t width) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i) {
    value |= static_cast<std::uint64_t>(in[i]) << (i * 8);
  }
  return value;
}

}  // namespace
}  // namespace qosfabric

namespace qosfabric {
namespace {

Result<void> sync_handle(std::FILE* handle) {
  if (handle == nullptr) {
    return make_error(ErrorCode::Internal, "no file handle to synchronize");
  }
  if (std::fflush(handle) != 0) {
    return make_error(ErrorCode::IoError, "flush failed");
  }
#ifdef _WIN32
  if (::_commit(file_descriptor(handle)) != 0) {
    return make_error(ErrorCode::IoError, "commit failed");
  }
#else
  if (::fsync(file_descriptor(handle)) != 0) {
    return make_error(ErrorCode::IoError, "fsync failed");
  }
#endif
  return {};
}

// Directory metadata durability. Windows has no equivalent primitive: every
// metadata file is published with an atomic replace, and that replace is the
// durability boundary there. This is therefore a documented no-op on Windows.
Result<void> sync_directory(const std::string& directory) {
#ifdef _WIN32
  (void)directory;
  return {};
#else
  const int fd = ::open(directory.c_str(), O_RDONLY);
  if (fd < 0) {
    return make_error(ErrorCode::IoError, "cannot open directory for sync");
  }
  const int rc = ::fsync(fd);
  ::close(fd);
  if (rc != 0) {
    return make_error(ErrorCode::IoError, "directory fsync failed");
  }
  return {};
#endif
}

Result<void> cut_file(std::FILE* handle, std::uint64_t size) {
#ifdef _WIN32
  if (::_chsize_s(file_descriptor(handle), static_cast<__int64>(size)) != 0) {
    return make_error(ErrorCode::IoError, "cannot cut the write-ahead log");
  }
#else
  if (::ftruncate(file_descriptor(handle), static_cast<off_t>(size)) != 0) {
    return make_error(ErrorCode::IoError, "cannot cut the write-ahead log");
  }
#endif
  return sync_handle(handle);
}

// Tries to take the ownership of the log behind a handle. The operating system
// gives it back when the handle closes, also when the process dies. Returns false
// only when another owner holds it; on Windows the locked byte lies far beyond any
// log, so readers are never disturbed.
bool try_own_log(std::FILE* handle) {
#ifdef _WIN32
  OVERLAPPED region{};
  region.OffsetHigh = 0x40000000u;
  const HANDLE file = reinterpret_cast<HANDLE>(::_get_osfhandle(file_descriptor(handle)));
  if (::LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &region) !=
      0) {
    return true;
  }
  const DWORD code = ::GetLastError();
  return code != ERROR_LOCK_VIOLATION && code != ERROR_IO_PENDING;
#else
  return ::flock(file_descriptor(handle), LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK;
#endif
}

Result<void> atomic_replace(const std::string& from, const std::string& to) {
#ifdef _WIN32
  // While a reader has the target open (an inspection, an antivirus or
  // indexing scan) the replacement fails until the reader closes the file, so
  // it is retried for a bounded time (about 2 s) instead of failing the write.
  // A directory in the way is not transient and fails at once.
  const std::wstring source = widen(from);
  const std::wstring target = widen(to);
  for (int attempt = 0;; ++attempt) {
    if (::MoveFileExW(source.c_str(), target.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return {};
    }
    const DWORD code = ::GetLastError();
    const DWORD attributes = ::GetFileAttributesW(target.c_str());
    const bool directory =
        attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool transient = (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION ||
                            code == ERROR_LOCK_VIOLATION) &&
                           !directory;
    if (!transient || attempt >= 100) {
      return make_error(ErrorCode::IoError, "atomic replace failed");
    }
    ::Sleep(20);
  }
#else
  if (::rename(from.c_str(), to.c_str()) != 0) {
    return make_error(ErrorCode::IoError, "atomic replace failed");
  }
  const std::string parent = std::filesystem::path(to).parent_path().string();
  return sync_directory(parent.empty() ? std::string(".") : parent);
#endif
}

class FrameView {
 public:
  bool ok{false};
  bool incomplete{false};
  // The checksum matches, but a newer runtime wrote the frame.
  bool unsupported{false};
  std::size_t next_offset{0};
  RecordType type{RecordType::Unknown};
  std::uint8_t flags{0};
  Sequence sequence{};
  AttemptId attempt{};
  std::string_view body{};
};

// Parses one frame starting at an offset. A frame that runs past the end of
// the file is reported as incomplete, which distinguishes a torn tail write
// from a complete frame whose checksum does not match.
// The bound is the budget of the format: a smaller budget configured later must
// not turn a record that was accepted before into a damaged one.
FrameView parse_frame(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
  FrameView view;
  if (offset + kFrameHeaderBytes > bytes.size()) {
    view.incomplete = true;
    return view;
  }
  const std::uint32_t length = static_cast<std::uint32_t>(load_le(bytes.data() + offset, 4));
  const std::uint32_t expected_crc =
      static_cast<std::uint32_t>(load_le(bytes.data() + offset + 4, 4));
  if (length > limits::kMaxWalRecordBytes) {
    return view;
  }
  if (offset + kFrameHeaderBytes + length > bytes.size()) {
    view.incomplete = true;
    return view;
  }
  const auto* payload = bytes.data() + offset + kFrameHeaderBytes;
  if (crc32c(payload, length) != expected_crc) {
    return view;
  }
  if (length < kRecordHeaderBytes) {
    return view;
  }
  ByteReader reader(payload, length);
  const std::uint16_t version = reader.u16();
  const std::uint16_t raw_type = reader.u16();
  const std::uint8_t flags = reader.u8();
  const std::uint64_t sequence = reader.u64();
  const std::uint64_t attempt = reader.u64();
  const std::uint32_t body_length = reader.u32();
  if (reader.failed()) {
    return view;
  }
  if (version != kFrameVersion ||
      raw_type > static_cast<std::uint16_t>(RecordType::CleanShutdown)) {
    view.unsupported = true;
    return view;
  }
  if (body_length > length - kRecordHeaderBytes) {
    return view;
  }
  const std::string_view body_view(
      reinterpret_cast<const char*>(payload) + kRecordHeaderBytes, body_length);
  view.ok = true;
  view.next_offset = offset + kFrameHeaderBytes + length;
  view.type = static_cast<RecordType>(raw_type);
  view.flags = flags;
  view.sequence = Sequence{sequence};
  view.attempt = AttemptId{attempt};
  view.body = body_view;
  return view;
}

// Looks for any well-formed frame strictly after an offset. Its presence means
// a checksum failure is not a torn tail but mid-log corruption, which must
// never be silently discarded.
bool any_valid_frame_after(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
  for (std::size_t probe = offset + 1; probe + kFrameHeaderBytes <= bytes.size(); ++probe) {
    if (parse_frame(bytes, probe).ok) {
      return true;
    }
  }
  return false;
}

class SnapshotFile {
 public:
  std::uint64_t sequence{0};
  // Zero in a snapshot of version 1, which did not carry them.
  Digest256 store_id{};
  FabricEpoch epoch{};
  std::vector<std::uint8_t> payload{};
};

std::vector<std::uint8_t> encode_snapshot(std::uint64_t sequence, const Digest256& store_id,
                                          FabricEpoch epoch,
                                          const std::vector<std::uint8_t>& payload) {
  ByteWriter writer(limits::kMaxSnapshotBytes + kSnapshotOverheadBytes);
  writer.raw(kSnapshotMagic, sizeof(kSnapshotMagic));
  writer.u16(kSnapshotVersion);
  writer.u16(0);
  writer.u64(sequence);
  // The log that carried the identity and the epoch is retired by the snapshot,
  // so the snapshot has to carry them for a manifest to be rebuilt from it.
  writer.raw(store_id.bytes().data(), Digest256::kBytes);
  writer.u64(epoch.value());
  writer.u32(static_cast<std::uint32_t>(payload.size()));
  writer.raw(payload.data(), payload.size());
  writer.u32(crc32c(writer.data().data(), writer.size()));
  if (!writer.ok()) {
    return {};
  }
  return writer.data();
}

Result<SnapshotFile> decode_snapshot(const std::vector<std::uint8_t>& bytes) {
  constexpr std::size_t kMinimum = sizeof(kSnapshotMagic) + 2 + 2 + 8 + 4 + 4;
  if (bytes.size() < kMinimum) {
    return make_error(ErrorCode::Corrupt, "snapshot is too small to be valid");
  }
  ByteReader reader(bytes);
  const std::string_view magic = reader.raw(sizeof(kSnapshotMagic));
  if (reader.failed() || std::memcmp(magic.data(), kSnapshotMagic, sizeof(kSnapshotMagic)) != 0) {
    return make_error(ErrorCode::Corrupt, "snapshot magic mismatch");
  }
  const std::uint16_t version = reader.u16();
  (void)reader.u16();
  if (version != 1 && version != kSnapshotVersion) {
    return make_error(ErrorCode::VersionMismatch, "snapshot format version is not supported");
  }
  SnapshotFile file;
  file.sequence = reader.u64();
  if (version == kSnapshotVersion) {
    std::array<std::uint8_t, Digest256::kBytes> id_bytes{};
    const std::string_view id = reader.raw(Digest256::kBytes);
    std::copy(id.begin(), id.end(), id_bytes.begin());
    file.store_id = Digest256{id_bytes};
    file.epoch = FabricEpoch{reader.u64()};
  }
  const std::uint32_t length = reader.u32();
  if (!reader.failed() && length > limits::kMaxSnapshotBytes) {
    return make_error(ErrorCode::TooLarge, "snapshot payload exceeds budget");
  }
  const std::string_view payload = reader.raw(length);
  const std::size_t covered = reader.position();
  const std::uint32_t expected_crc = reader.u32();
  if (reader.failed()) {
    return make_error(ErrorCode::Corrupt, "snapshot is truncated");
  }
  const std::uint32_t actual_crc = version == kSnapshotVersion
                                       ? crc32c(bytes.data(), covered)
                                       : crc32c(payload.data(), payload.size());
  if (actual_crc != expected_crc) {
    return make_error(ErrorCode::Corrupt, "snapshot checksum mismatch");
  }
  if (!reader.at_end()) {
    return make_error(ErrorCode::Corrupt, "snapshot carries trailing bytes");
  }
  file.payload.assign(payload.begin(), payload.end());
  return file;
}

// Records the store itself must be able to read back; anything else would be
// taken for damage at the next open.
bool is_journalable(RecordType type, std::size_t payload_size) {
  switch (type) {
    case RecordType::PublishClass:
    case RecordType::PublishPolicy:
    case RecordType::PublishPath:
    case RecordType::PublishCapability:
    case RecordType::PublishReservation:
    case RecordType::RegisterPublisher:
    case RecordType::RevokePublisher:
    case RecordType::RecordDecision:
    case RecordType::ConflictRecord:
    case RecordType::PublisherLeaseCleared:
      return true;
    case RecordType::EpochAdvance:
      return payload_size >= 8;
    case RecordType::Unknown:
    case RecordType::StoreHeader:
    case RecordType::MutationIntent:
    case RecordType::MutationCommit:
    case RecordType::MutationAbort:
    case RecordType::CleanShutdown:
      return false;
  }
  return false;
}

}  // namespace

const char* to_string(RecordType value) noexcept {
  switch (value) {
    case RecordType::Unknown: return "unknown";
    case RecordType::StoreHeader: return "store-header";
    case RecordType::EpochAdvance: return "epoch-advance";
    case RecordType::PublishClass: return "publish-class";
    case RecordType::PublishPolicy: return "publish-policy";
    case RecordType::PublishPath: return "publish-path";
    case RecordType::PublishCapability: return "publish-capability";
    case RecordType::PublishReservation: return "publish-reservation";
    case RecordType::RegisterPublisher: return "register-publisher";
    case RecordType::RevokePublisher: return "revoke-publisher";
    case RecordType::RecordDecision: return "record-decision";
    case RecordType::MutationIntent: return "mutation-intent";
    case RecordType::MutationCommit: return "mutation-commit";
    case RecordType::ConflictRecord: return "conflict-record";
    case RecordType::PublisherLeaseCleared: return "publisher-lease-cleared";
    case RecordType::MutationAbort: return "mutation-abort";
    case RecordType::CleanShutdown: return "clean-shutdown";
  }
  return "invalid";
}

}  // namespace qosfabric

namespace qosfabric {

// ---------------------------------------------------------------------------
// Filesystem helpers
// ---------------------------------------------------------------------------
Result<bool> path_exists(const std::string& path) {
  std::error_code ec;
  const bool exists = std::filesystem::exists(fs_path(path), ec);
  if (ec) {
    return make_error(ErrorCode::IoError, "existence check failed");
  }
  return exists;
}

Result<void> ensure_directory(const std::string& path) {
  std::error_code ec;
  std::filesystem::create_directories(fs_path(path), ec);
  if (ec) {
    std::error_code probe;
    if (!std::filesystem::is_directory(fs_path(path), probe) || probe) {
      return make_error(ErrorCode::IoError, "cannot create store directory");
    }
  }
  return {};
}

Result<std::vector<std::uint8_t>> read_file(const std::string& path, std::size_t max_bytes) {
  errno = 0;
  std::FILE* handle = open_file(path, "rb");
  if (handle == nullptr) {
    // A file that is locked or may not be read is not a missing file.
    const ErrorCode code = errno == ENOENT ? ErrorCode::NotFound : ErrorCode::IoError;
    std::string detail = "cannot open file for reading: ";
    detail += path;
    if (detail.size() > limits::kMaxErrorDetailBytes) {
      detail.resize(limits::kMaxErrorDetailBytes);
    }
    return make_error(code, detail);
  }
  if (std::fseek(handle, 0, SEEK_END) != 0) {
    std::fclose(handle);
    return make_error(ErrorCode::IoError, "seek failed");
  }
  const long end = std::ftell(handle);
  if (end < 0) {
    std::fclose(handle);
    return make_error(ErrorCode::IoError, "tell failed");
  }
  const std::uint64_t size = static_cast<std::uint64_t>(end);
  if (size > max_bytes) {
    std::fclose(handle);
    return make_error(ErrorCode::TooLarge, "file exceeds the configured read budget");
  }
  if (std::fseek(handle, 0, SEEK_SET) != 0) {
    std::fclose(handle);
    return make_error(ErrorCode::IoError, "seek failed");
  }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  if (size > 0 && std::fread(bytes.data(), 1, bytes.size(), handle) != bytes.size()) {
    std::fclose(handle);
    return make_error(ErrorCode::IoError, "short read");
  }
  std::fclose(handle);
  return bytes;
}

Result<void> write_file_atomic(const std::string& path, const std::vector<std::uint8_t>& bytes) {
  const std::string temp = path + ".tmp";
  std::FILE* handle = open_file(temp, "wb");
  if (handle == nullptr) {
    return make_error(ErrorCode::IoError, "cannot open temporary file for writing");
  }
  if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), handle) != bytes.size()) {
    std::fclose(handle);
    (void)remove_file(temp);
    return make_error(ErrorCode::IoError, "short write");
  }
  const auto synced = sync_handle(handle);
  std::fclose(handle);
  if (!synced) {
    (void)remove_file(temp);
    return synced.error();
  }
  return atomic_replace(temp, path);
}

Result<void> remove_file(const std::string& path) {
  std::error_code ec;
  std::filesystem::remove(fs_path(path), ec);
  if (ec) {
    return make_error(ErrorCode::IoError, "cannot remove file");
  }
  return {};
}

Result<std::vector<std::string>> list_directory(const std::string& path) {
  std::vector<std::string> entries;
  std::error_code ec;
  std::filesystem::directory_iterator cursor(fs_path(path), ec);
  while (!ec && cursor != std::filesystem::directory_iterator()) {
#ifdef _WIN32
    // Names outside the active code page would make path::string() throw.
    entries.push_back(narrow(cursor->path().filename().wstring()));
#else
    entries.push_back(cursor->path().filename().string());
#endif
    if (entries.size() > 4096) {
      return make_error(ErrorCode::TooLarge, "directory holds more entries than the budget allows");
    }
    cursor.increment(ec);
  }
  if (ec) {
    return make_error(ErrorCode::IoError, "directory iteration failed");
  }
  std::sort(entries.begin(), entries.end());
  return entries;
}

// ---------------------------------------------------------------------------
// Store lifecycle
// ---------------------------------------------------------------------------
Store::~Store() {
  if (wal_handle_ != nullptr) {
    std::fclose(wal_handle_);
    wal_handle_ = nullptr;
  }
}

Result<std::unique_ptr<Store>> Store::Open(const StoreOptions& options) {
  if (options.directory.empty()) {
    return make_error(ErrorCode::InvalidArgument, "store directory is required");
  }
  if (options.format_version != kStoreFormatVersion) {
    return make_error(ErrorCode::VersionMismatch, "requested store format version is not supported");
  }
  if (options.max_record_bytes == 0 || options.max_record_bytes > limits::kMaxWalRecordBytes) {
    return make_error(ErrorCode::InvalidArgument, "record budget outside the supported range");
  }
  // A log beyond this size could be written but never be read back.
  if (options.max_wal_bytes == 0 || options.max_wal_bytes > limits::kMaxSnapshotBytes) {
    return make_error(ErrorCode::InvalidArgument, "log budget outside the supported range");
  }
  for (int attempt = 0;; ++attempt) {
    std::unique_ptr<Store> store(new Store());
    const auto opened = store->open_impl(options);
    if (opened) {
      return store;
    }
    // An observer may read while the owner is in the middle of a write or of a
    // compaction, so it looks again before it reports damage.
    const ErrorCode code = opened.error().code();
    if (!options.observational || attempt >= 10 ||
        (code != ErrorCode::Corrupt && code != ErrorCode::IoError)) {
      return opened.error();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

bool Store::has_identity() const {
  Digest256 parsed;
  return Digest256::parse_hex(store_id_, parsed) && !parsed.is_zero();
}

Result<void> Store::open_impl(const StoreOptions& options) {
  options_ = options;
  options_.directory = native_path(options.directory);
  manifest_path_ = join_path(options_.directory, manifest_file_name());
  wal_path_ = join_path(options_.directory, wal_file_name());

  const auto exists = path_exists(options_.directory);
  if (!exists) {
    return exists.error();
  }
  if (!*exists) {
    if (!options.create_if_missing || options.observational) {
      return make_error(ErrorCode::NotFound, "store directory does not exist");
    }
    const auto created = ensure_directory(options_.directory);
    if (!created) {
      return created.error();
    }
    recovery_.store_created = true;
  }

  // Own the log before anything is read, so that no other owner can still change
  // what is read here.
  const auto log_exists = path_exists(wal_path_);
  if (!log_exists) {
    return log_exists.error();
  }
  if (*log_exists && !options.observational) {
    const auto owned = reopen_wal();
    if (!owned) {
      return owned.error();
    }
  }

  const auto seen = options.observational ? read_file(manifest_path_, 64u << 10)
                                          : Result<std::vector<std::uint8_t>>(
                                                std::vector<std::uint8_t>{});
  const auto manifest = load_manifest(options);
  if (!manifest) {
    // Only a missing or damaged manifest is rebuilt. One that cannot be read, or
    // that a newer runtime wrote, is neither.
    const ErrorCode code = manifest.error().code();
    if (code != ErrorCode::NotFound && code != ErrorCode::Corrupt && code != ErrorCode::TooLarge) {
      return manifest.error();
    }
    const auto rebuilt = rebuild_manifest(options);
    if (!rebuilt) {
      return rebuilt.error();
    }
    recovery_.manifest_rebuilt = true;
  }

  const auto snapshot = load_snapshot();
  if (!snapshot) {
    return snapshot.error();
  }

  const auto log = replay_log(options);
  if (!log) {
    return log.error();
  }

  recovery_.last_sequence = last_sequence_.value();
  if (options.observational) {
    const auto now = read_file(manifest_path_, 64u << 10);
    if (seen.has_value() != now.has_value() || (seen && *seen != *now)) {
      return make_error(ErrorCode::IoError, "the store changed while it was being read");
    }
    return {};
  }

  retire_orphans();

  if (wal_handle_ == nullptr) {
    const auto reopened = reopen_wal();
    if (!reopened) {
      return reopened.error();
    }
  }

  // A store that has never been opened has no durable identity. Mint one and
  // publish it as the first durable record so later boots can recognise it.
  if (!has_identity()) {
    const BootId fresh = BootId::generate();
    const Digest256 minted = sha256(fresh.bytes().data(), fresh.bytes().size());
    const auto identity = minted.bytes();
    store_id_ = minted.hex();
    Sequence sequence{};
    const auto appended =
        append_frame(RecordType::StoreHeader, kFlagNone, AttemptId{},
                     std::vector<std::uint8_t>(identity.begin(), identity.end()), sequence);
    if (!appended) {
      return appended.error();
    }
    const auto published = write_manifest(options);
    if (!published) {
      return published.error();
    }
  }
  recovery_.last_sequence = last_sequence_.value();
  return {};
}

// Removes what a crash can leave behind: temporary files of this store, and
// snapshots the manifest does not reference (written, but never published). Files
// with any other name are not the store's.
void Store::retire_orphans() {
  const auto entries = list_directory(options_.directory);
  if (!entries) {
    return;
  }
  for (const std::string& name : *entries) {
    std::string target = name;
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
      target.resize(name.size() - 4);
    }
    std::uint64_t sequence = 0;
    const bool is_snapshot = parse_snapshot_name(target, sequence);
    const std::string full = join_path(options_.directory, name);
    const bool orphan = target != name ? is_snapshot || target == manifest_file_name() ||
                                             target == wal_file_name()
                                       : is_snapshot && full != snapshot_path_;
    if (orphan) {
      (void)remove_file(full);
    }
  }
}

Result<void> Store::load_manifest(const StoreOptions& options) {
  const auto exists = path_exists(manifest_path_);
  if (!exists) {
    return exists.error();
  }
  if (!*exists) {
    return make_error(ErrorCode::NotFound, "manifest is absent");
  }
  const auto bytes = read_file(manifest_path_, 64u << 10);
  if (!bytes) {
    return bytes.error();
  }
  const std::vector<std::uint8_t>& raw = *bytes;
  constexpr std::size_t kMinimum = 8 + 2 + 2 + Digest256::kBytes + 8 + 8 + 8 + 4 + 4;
  if (raw.size() < kMinimum) {
    return make_error(ErrorCode::Corrupt, "manifest is too small");
  }
  const std::uint32_t expected_crc =
      static_cast<std::uint32_t>(load_le(raw.data() + raw.size() - 4, 4));
  if (crc32c(raw.data(), raw.size() - 4) != expected_crc) {
    return make_error(ErrorCode::Corrupt, "manifest checksum mismatch");
  }
  if (std::memcmp(raw.data(), kManifestMagic, sizeof(kManifestMagic)) != 0) {
    return make_error(ErrorCode::Corrupt, "manifest magic mismatch");
  }
  std::size_t offset = sizeof(kManifestMagic);
  const std::uint16_t version = static_cast<std::uint16_t>(load_le(raw.data() + offset, 2));
  offset += 4;  // version and reserved
  if (version != kStoreFormatVersion || options.format_version != version) {
    return make_error(ErrorCode::VersionMismatch, "store format version is not supported");
  }
  std::array<std::uint8_t, Digest256::kBytes> id_bytes{};
  std::memcpy(id_bytes.data(), raw.data() + offset, Digest256::kBytes);
  offset += Digest256::kBytes;
  store_id_ = Digest256{id_bytes}.hex();
  durable_epoch_ = FabricEpoch{load_le(raw.data() + offset, 8)};
  offset += 8;
  snapshot_sequence_ = load_le(raw.data() + offset, 8);
  offset += 8;
  last_sequence_ = Sequence{load_le(raw.data() + offset, 8)};
  offset += 8;
  const std::uint32_t name_length = static_cast<std::uint32_t>(load_le(raw.data() + offset, 4));
  offset += 4;
  if (name_length > 64 || offset + name_length + 4 > raw.size()) {
    return make_error(ErrorCode::Corrupt, "manifest snapshot name is malformed");
  }
  const std::string name(reinterpret_cast<const char*>(raw.data() + offset), name_length);
  offset += name_length;
  if (offset + 4 != raw.size()) {
    return make_error(ErrorCode::Corrupt, "manifest length is inconsistent");
  }
  if (name.empty()) {
    snapshot_path_.clear();
    snapshot_sequence_ = 0;
    return {};
  }
  if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
      name.find("..") != std::string::npos) {
    return make_error(ErrorCode::Corrupt, "manifest snapshot name escapes the store directory");
  }
  snapshot_path_ = join_path(options_.directory, name);
  return {};
}

Result<void> Store::rebuild_manifest(const StoreOptions& options) {
  // Reconstruct the manifest from whatever durable artifacts exist. The
  // highest fully valid snapshot wins, and the log is then replayed over it.
  const auto entries = list_directory(options_.directory);
  if (!entries) {
    return entries.error();
  }
  std::uint64_t damaged_sequence = 0;
  std::string best_name;
  SnapshotFile best;
  for (const std::string& name : *entries) {
    std::uint64_t sequence = 0;
    if (!parse_snapshot_name(name, sequence)) {
      continue;
    }
    const auto bytes = read_file(join_path(options_.directory, name),
                                 limits::kMaxSnapshotBytes + kSnapshotOverheadBytes);
    if (!bytes && bytes.error().code() != ErrorCode::TooLarge) {
      return bytes.error();
    }
    auto decoded = bytes ? decode_snapshot(*bytes) : Result<SnapshotFile>(bytes.error());
    if (!decoded && decoded.error().code() == ErrorCode::VersionMismatch) {
      return decoded.error();
    }
    if (!decoded || decoded->sequence != sequence) {
      damaged_sequence = std::max(damaged_sequence, sequence);
      continue;
    }
    if (best_name.empty() || sequence > best.sequence) {
      best = std::move(*decoded);
      best_name = name;
    }
  }

  // A missing manifest is not a reason to trust anything: every field below is
  // rebuilt from checksummed artifacts, and a store identity is only adopted
  // once it has been read back from one of them or freshly minted.
  store_id_ = best.store_id.hex();
  durable_epoch_ = best.epoch;
  last_sequence_ = Sequence{best.sequence};
  snapshot_sequence_ = best.sequence;
  snapshot_path_.clear();
  if (!best_name.empty()) {
    snapshot_path_ = join_path(options_.directory, best_name);
  }

  const auto wal_exists = path_exists(wal_path_);
  if (!wal_exists) {
    return wal_exists.error();
  }
  std::uint64_t first_logged = 0;
  if (*wal_exists) {
    const auto bytes = read_file(wal_path_, kMaxWalScanBytes);
    if (!bytes) {
      return bytes.error();
    }
    std::size_t offset = 0;
    while (offset + kFrameHeaderBytes <= bytes->size()) {
      const FrameView frame = parse_frame(*bytes, offset);
      if (!frame.ok) {
        break;
      }
      if (first_logged == 0) {
        first_logged = frame.sequence.value();
      }
      if (frame.sequence.value() > last_sequence_.value()) {
        last_sequence_ = frame.sequence;
      }
      if (frame.type == RecordType::EpochAdvance && frame.body.size() >= 8) {
        durable_epoch_ = FabricEpoch{load_le(
            reinterpret_cast<const std::uint8_t*>(frame.body.data()), 8)};
      }
      if (frame.type == RecordType::StoreHeader &&
          frame.body.size() >= Digest256::kBytes) {
        std::array<std::uint8_t, Digest256::kBytes> id_bytes{};
        std::memcpy(id_bytes.data(), frame.body.data(), Digest256::kBytes);
        store_id_ = Digest256{id_bytes}.hex();
      }
      offset = frame.next_offset;
    }
  } else if (best_name.empty() && damaged_sequence == 0 &&
             (!options.create_if_missing || options.observational)) {
    return make_error(ErrorCode::NotFound, "the directory holds no store");
  }
  // The log continues exactly where its snapshot ends. When it starts later, or
  // ends before a snapshot that is damaged, the records in between are lost, and
  // that is never passed over silently.
  if (first_logged > best.sequence + 1 || damaged_sequence > last_sequence_.value()) {
    return make_error(ErrorCode::Corrupt,
                      "the snapshot the write-ahead log continues is missing or damaged");
  }

  recovery_.detail += "manifest rebuilt from durable artifacts; ";
  return options.observational ? Result<void>{} : write_manifest(options);
}

Result<void> Store::write_manifest(const StoreOptions& options) {
  ByteWriter writer(64u << 10);
  writer.raw(kManifestMagic, sizeof(kManifestMagic));
  writer.u16(kStoreFormatVersion);
  writer.u16(0);
  std::array<std::uint8_t, Digest256::kBytes> id_bytes{};
  Digest256 parsed;
  if (Digest256::parse_hex(store_id_, parsed)) {
    id_bytes = parsed.bytes();
  }
  writer.raw(id_bytes.data(), id_bytes.size());
  writer.u64(durable_epoch_.value());
  writer.u64(snapshot_sequence_);
  writer.u64(last_sequence_.value());
  const std::string name =
      snapshot_path_.empty() ? std::string{} : snapshot_file_name(snapshot_sequence_);
  writer.u32(static_cast<std::uint32_t>(name.size()));
  writer.raw(name.data(), name.size());
  if (!writer.ok()) {
    return make_error(ErrorCode::TooLarge, "manifest exceeds its budget");
  }
  std::vector<std::uint8_t> bytes = writer.data();
  const std::uint32_t crc = crc32c(bytes.data(), bytes.size());
  std::uint8_t crc_bytes[4];
  store_le(crc, crc_bytes, 4);
  bytes.insert(bytes.end(), crc_bytes, crc_bytes + 4);
  const auto written = write_file_atomic(manifest_path_, bytes);
  if (!written) {
    return written.error();
  }
  return sync_directory(options.directory);
}

Result<void> Store::load_snapshot() {
  if (snapshot_path_.empty()) {
    return {};
  }
  const auto bytes =
      read_file(snapshot_path_, limits::kMaxSnapshotBytes + kSnapshotOverheadBytes);
  if (!bytes) {
    if (bytes.error().code() == ErrorCode::NotFound) {
      return make_error(ErrorCode::Corrupt, "manifest references a snapshot that is absent");
    }
    return bytes.error();
  }
  auto decoded = decode_snapshot(*bytes);
  if (!decoded) {
    return decoded.error();
  }
  if (decoded->sequence != snapshot_sequence_) {
    return make_error(ErrorCode::Corrupt, "snapshot sequence does not match the manifest");
  }
  snapshot_bytes_ = std::move(decoded->payload);
  recovery_.snapshot_loaded = true;
  recovery_.snapshot_sequence = snapshot_sequence_;
  return {};
}

Result<void> Store::replay_log(const StoreOptions& options) {
  const auto exists = path_exists(wal_path_);
  if (!exists) {
    return exists.error();
  }
  // Every store with an identity has a log. A log that is gone, or empty although
  // the manifest saw records in it, is lost data and not a new store.
  const bool expects_log = !recovery_.manifest_rebuilt && has_identity();
  if (!*exists) {
    if (expects_log) {
      return make_error(ErrorCode::Corrupt, "the write-ahead log is missing");
    }
    wal_bytes_ = 0;
    return {};
  }
  const auto bytes = read_file(wal_path_, kMaxWalScanBytes);
  if (!bytes) {
    return bytes.error();
  }
  if (expects_log && bytes->empty() && last_sequence_.value() > snapshot_sequence_) {
    return make_error(ErrorCode::Corrupt, "the write-ahead log lost its records");
  }
  wal_bytes_ = bytes->size();

  std::vector<std::pair<AttemptId, LogRecord>> staged;
  std::size_t offset = 0;
  std::size_t good_end = 0;
  std::size_t frame_start = 0;
  std::size_t bad_offset = 0;
  bool saw_bad = false;
  bool saw_clean_shutdown = false;

  while (offset + kFrameHeaderBytes <= bytes->size()) {
    const FrameView frame = parse_frame(*bytes, offset);
    if (frame.unsupported) {
      return make_error(ErrorCode::VersionMismatch,
                        "the write-ahead log holds a record of an unsupported format version");
    }
    if (!frame.ok) {
      saw_bad = true;
      bad_offset = offset;
      break;
    }
    frame_start = offset;
    offset = frame.next_offset;
    good_end = offset;
    saw_clean_shutdown = false;

    if (frame.sequence.value() <= snapshot_sequence_) {
      continue;
    }
    if (frame.sequence.value() > last_sequence_.value()) {
      last_sequence_ = frame.sequence;
    }

    bool body_malformed = false;
    switch (frame.type) {
      case RecordType::MutationIntent: {
        ByteReader reader(frame.body);
        const std::uint16_t raw_type = reader.u16();
        const std::uint64_t attempt = reader.u64();
        const std::uint32_t body_length = reader.u32();
        if (reader.failed() || body_length > reader.remaining() ||
            raw_type > static_cast<std::uint16_t>(RecordType::CleanShutdown)) {
          body_malformed = true;
          break;
        }
        const std::string_view body = reader.raw(body_length);
        if (reader.failed()) {
          body_malformed = true;
          break;
        }
        LogRecord record;
        record.type = static_cast<RecordType>(raw_type);
        record.payload.assign(body.begin(), body.end());
        staged.emplace_back(AttemptId{attempt}, std::move(record));
        break;
      }
      case RecordType::MutationCommit: {
        ByteReader reader(frame.body);
        const std::uint64_t attempt = reader.u64();
        if (reader.failed()) {
          body_malformed = true;
          break;
        }
        const auto found =
            std::find_if(staged.begin(), staged.end(), [attempt](const auto& item) {
              return item.first.value() == attempt;
            });
        if (found == staged.end()) {
          break;
        }
        LogRecord record = found->second;
        record.sequence = frame.sequence;
        replayed_.push_back(std::move(record));
        staged.erase(found);
        break;
      }
      case RecordType::MutationAbort: {
        ByteReader reader(frame.body);
        const std::uint64_t attempt = reader.u64();
        if (reader.failed()) {
          body_malformed = true;
          break;
        }
        const auto found =
            std::find_if(staged.begin(), staged.end(), [attempt](const auto& item) {
              return item.first.value() == attempt;
            });
        if (found != staged.end()) {
          staged.erase(found);
          ++recovery_.discarded_intents;
        }
        break;
      }
      case RecordType::EpochAdvance: {
        if (frame.body.size() < 8) {
          body_malformed = true;
          break;
        }
        durable_epoch_ =
            FabricEpoch{load_le(reinterpret_cast<const std::uint8_t*>(frame.body.data()), 8)};
        ++recovery_.epoch_advances;
        LogRecord record;
        record.type = frame.type;
        record.sequence = frame.sequence;
        record.payload.assign(frame.body.begin(), frame.body.end());
        replayed_.push_back(std::move(record));
        break;
      }
      case RecordType::CleanShutdown:
        saw_clean_shutdown = true;
        break;
      case RecordType::StoreHeader:
        // Store identity is durable metadata, not application state: it is
        // reported through the store itself and never replayed as work.
        if (frame.body.size() < Digest256::kBytes) {
          body_malformed = true;
        } else if (!has_identity()) {
          // The crash came between this record and the manifest that repeats it.
          std::array<std::uint8_t, Digest256::kBytes> id_bytes{};
          std::memcpy(id_bytes.data(), frame.body.data(), Digest256::kBytes);
          store_id_ = Digest256{id_bytes}.hex();
        }
        break;
      case RecordType::Unknown:
        body_malformed = true;
        break;
      default: {
        LogRecord record;
        record.type = frame.type;
        record.sequence = frame.sequence;
        record.payload.assign(frame.body.begin(), frame.body.end());
        replayed_.push_back(std::move(record));
        break;
      }
    }
    if (body_malformed) {
      saw_bad = true;
      bad_offset = frame_start;
      break;
    }
  }

  recovery_.unfinished_intents += static_cast<std::uint64_t>(staged.size());

  const bool trailing_partial = !saw_bad && offset < bytes->size();
  if (saw_bad || trailing_partial) {
    const std::size_t cutoff = saw_bad ? bad_offset : offset;
    bool complete_frame_bad = false;
    if (saw_bad && cutoff + kFrameHeaderBytes <= bytes->size()) {
      const std::uint64_t declared = load_le(bytes->data() + cutoff, 4);
      if (declared <= limits::kMaxWalRecordBytes &&
          cutoff + kFrameHeaderBytes + static_cast<std::size_t>(declared) <= bytes->size()) {
        complete_frame_bad = true;
      }
    }
    const bool valid_frame_follows =
        saw_bad && any_valid_frame_after(*bytes, cutoff);
    if (complete_frame_bad || valid_frame_follows) {
      recovery_.mid_log_corruption = true;
      if (!options.repair_truncate_corrupt_tail || valid_frame_follows) {
        return make_error(ErrorCode::Corrupt,
                          "write-ahead log holds a corrupted frame; the store refuses to "
                          "interpret or discard it silently");
      }
    }
    recovery_.truncated_tail_bytes = static_cast<std::uint64_t>(bytes->size() - good_end);
    wal_bytes_ = good_end;
    if (options.observational) {
      recovery_.detail += "a torn write-ahead log tail was left in place; ";
    } else {
      // Anything appended behind a tail that is still there would be lost.
      const auto truncated = cut_file(wal_handle_, good_end);
      if (!truncated) {
        return truncated.error();
      }
      recovery_.detail += "truncated a torn write-ahead log tail; ";
    }
  }

  recovery_.opened_clean = saw_clean_shutdown && !saw_bad && !trailing_partial &&
                           recovery_.truncated_tail_bytes == 0;
  recovery_.replayed_records = replayed_.size();
  return {};
}

Result<void> Store::reopen_wal(int attempts) {
  if (wal_handle_ != nullptr) {
    std::fclose(wal_handle_);
    wal_handle_ = nullptr;
  }
  wal_handle_ = open_file(wal_path_, "ab");
  if (wal_handle_ == nullptr) {
    return make_error(ErrorCode::IoError, "cannot open the write-ahead log for appending");
  }
  // The system may take a moment to release what a killed process held.
  for (int attempt = 1; !try_own_log(wal_handle_); ++attempt) {
    if (attempt >= attempts) {
      std::fclose(wal_handle_);
      wal_handle_ = nullptr;
      return make_error(ErrorCode::Conflict, "the store is in use by another owner");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return {};
}

// Takes back what a failed append may have left in the log. Left there, it would
// turn every later frame into mid-log corruption, and a frame that reached the
// file although it was reported as failed would be replayed. When the log cannot
// be restored the store accepts no further appends.
void Store::drop_partial_frame(std::uint64_t start) {
  if (!reopen_wal()) {
    return;
  }
  if (!cut_file(wal_handle_, start)) {
    std::fclose(wal_handle_);
    wal_handle_ = nullptr;
  }
}

Result<void> Store::fsync_wal() { return sync_handle(wal_handle_); }

Result<void> Store::append_frame(RecordType type, std::uint8_t flags, AttemptId attempt,
                                 const std::vector<std::uint8_t>& payload,
                                 Sequence& out_sequence) {
  if (wal_handle_ == nullptr) {
    return options_.observational
               ? make_error(ErrorCode::Unauthorized, "an observational open cannot write")
               : make_error(ErrorCode::ShuttingDown, "store is closed");
  }
  Sequence next = last_sequence_;
  if (!next.try_increment()) {
    return make_error(ErrorCode::Overflow, "durable sequence space is exhausted");
  }
  if (payload.size() > options_.max_record_bytes) {
    return make_error(ErrorCode::TooLarge, "record body exceeds the configured budget");
  }

  ByteWriter body_writer(options_.max_record_bytes);
  body_writer.u16(kFrameVersion);
  body_writer.u16(static_cast<std::uint16_t>(type));
  body_writer.u8(flags);
  body_writer.u64(next.value());
  body_writer.u64(attempt.value());
  body_writer.u32(static_cast<std::uint32_t>(payload.size()));
  body_writer.raw(payload.data(), payload.size());
  if (!body_writer.ok()) {
    return make_error(ErrorCode::TooLarge, "record exceeds the configured budget");
  }
  const std::vector<std::uint8_t>& body = body_writer.data();

  std::uint64_t frame_bytes = 0;
  if (!checked_add<std::uint64_t>(static_cast<std::uint64_t>(kFrameHeaderBytes + body.size()),
                                  wal_bytes_, frame_bytes)) {
    return make_error(ErrorCode::Overflow, "write-ahead log size accounting overflowed");
  }
  std::uint64_t reserved = 0;
  // An epoch record may use the reserved room: without it a store with a full log
  // could not be opened to be compacted.
  if (type != RecordType::MutationCommit && type != RecordType::MutationAbort &&
      type != RecordType::CleanShutdown && type != RecordType::EpochAdvance) {
    const std::size_t open_intents =
        staged_.size() + (type == RecordType::MutationIntent ? 1u : 0u);
    reserved = static_cast<std::uint64_t>(kShutdownFrameBytes + open_intents * kCommitFrameBytes);
  }
  if (frame_bytes > options_.max_wal_bytes || reserved > options_.max_wal_bytes - frame_bytes) {
    return make_error(ErrorCode::CapacityExhausted,
                      "write-ahead log budget exhausted; compaction is required");
  }

  std::uint8_t header[kFrameHeaderBytes];
  store_le(static_cast<std::uint64_t>(body.size()), header, 4);
  store_le(static_cast<std::uint64_t>(crc32c(body.data(), body.size())), header + 4, 4);

  const long start = std::fseek(wal_handle_, 0, SEEK_END) == 0 ? std::ftell(wal_handle_) : -1L;
  if (start < 0) {
    return make_error(ErrorCode::IoError, "cannot find the end of the write-ahead log");
  }
  if (std::fwrite(header, 1, kFrameHeaderBytes, wal_handle_) != kFrameHeaderBytes ||
      (!body.empty() && std::fwrite(body.data(), 1, body.size(), wal_handle_) != body.size())) {
    drop_partial_frame(static_cast<std::uint64_t>(start));
    return make_error(ErrorCode::IoError, "failed to append a frame to the write-ahead log");
  }
  const auto synced = fsync_wal();
  if (!synced) {
    drop_partial_frame(static_cast<std::uint64_t>(start));
    return synced.error();
  }
  wal_bytes_ = frame_bytes;
  last_sequence_ = next;
  if (type == RecordType::EpochAdvance) {
    durable_epoch_ = FabricEpoch{load_le(payload.data(), 8)};
  }
  out_sequence = next;
  return {};
}

Result<Sequence> Store::Append(RecordType type, const std::vector<std::uint8_t>& payload) {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!is_journalable(type, payload.size())) {
    return make_error(ErrorCode::InvalidArgument, "record type or payload cannot be journalled");
  }
  Sequence sequence{};
  const auto appended = append_frame(type, kFlagNone, AttemptId{}, payload, sequence);
  if (!appended) {
    return appended.error();
  }
  return sequence;
}

Result<AttemptId> Store::Stage(RecordType type, const std::vector<std::uint8_t>& payload) {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!is_journalable(type, payload.size()) || type == RecordType::EpochAdvance) {
    return make_error(ErrorCode::InvalidArgument, "record type or payload cannot be journalled");
  }
  if (staged_.size() >= limits::kMaxJournalIntentsInFlight) {
    return make_error(ErrorCode::CapacityExhausted, "too many journalled intents are in flight");
  }
  const AttemptId attempt{last_sequence_.value() + 1};
  ByteWriter writer(options_.max_record_bytes);
  writer.u16(static_cast<std::uint16_t>(type));
  writer.u64(attempt.value());
  writer.u32(static_cast<std::uint32_t>(payload.size()));
  writer.raw(payload.data(), payload.size());
  if (!writer.ok()) {
    return make_error(ErrorCode::TooLarge, "journalled intent exceeds the configured budget");
  }
  Sequence sequence{};
  const auto appended =
      append_frame(RecordType::MutationIntent, kFlagHasAttempt, attempt, writer.data(), sequence);
  if (!appended) {
    return appended.error();
  }
  staged_.push_back(attempt);
  return attempt;
}

std::size_t Store::find_staged(AttemptId attempt) const {
  return static_cast<std::size_t>(std::find(staged_.begin(), staged_.end(), attempt) -
                                  staged_.begin());
}

Result<void> Store::Commit(AttemptId attempt, const Digest256& applied_digest) {
  std::lock_guard<std::mutex> guard(mutex_);
  const std::size_t staged = find_staged(attempt);
  if (staged == staged_.size()) {
    return make_error(ErrorCode::InvalidArgument, "the attempt has no intent in the log");
  }
  ByteWriter writer(256);
  writer.u64(attempt.value());
  writer.raw(applied_digest.bytes().data(), Digest256::kBytes);
  if (!writer.ok()) {
    return make_error(ErrorCode::TooLarge, "commit record exceeds the configured budget");
  }
  Sequence sequence{};
  const auto appended = append_frame(RecordType::MutationCommit, kFlagHasAttempt, attempt,
                                     writer.data(), sequence);
  if (!appended) {
    return appended.error();
  }
  staged_.erase(staged_.begin() + static_cast<std::ptrdiff_t>(staged));
  return {};
}

Result<void> Store::Abort(AttemptId attempt, std::string_view reason) {
  std::lock_guard<std::mutex> guard(mutex_);
  const std::size_t staged = find_staged(attempt);
  if (staged == staged_.size()) {
    return make_error(ErrorCode::InvalidArgument, "the attempt has no intent in the log");
  }
  ByteWriter writer(512);
  writer.u64(attempt.value());
  writer.str(reason.substr(0, limits::kMaxReasonLen), limits::kMaxReasonLen);
  if (!writer.ok()) {
    return make_error(ErrorCode::TooLarge, "abort record exceeds the configured budget");
  }
  Sequence sequence{};
  const auto appended = append_frame(RecordType::MutationAbort, kFlagHasAttempt, attempt,
                                     writer.data(), sequence);
  if (!appended) {
    return appended.error();
  }
  staged_.erase(staged_.begin() + static_cast<std::ptrdiff_t>(staged));
  return {};
}

Result<void> Store::AdoptStoreIdentity(const std::string& store_id) {
  std::lock_guard<std::mutex> guard(mutex_);
  Digest256 parsed;
  if (!Digest256::parse_hex(store_id, parsed) || parsed.is_zero()) {
    return make_error(ErrorCode::InvalidArgument, "a store identity is a non-zero SHA-256 digest");
  }
  // The log carries the identity too, for a manifest that has to be rebuilt.
  Sequence sequence{};
  const auto appended = append_frame(
      RecordType::StoreHeader, kFlagNone, AttemptId{},
      std::vector<std::uint8_t>(parsed.bytes().begin(), parsed.bytes().end()), sequence);
  if (!appended) {
    return appended.error();
  }
  store_id_ = parsed.hex();
  return write_manifest(options_);
}

Result<void> Store::Close() {
  std::lock_guard<std::mutex> guard(mutex_);
  return close_locked();
}

Result<void> Store::close_locked() {
  if (read_only_) {
    return {};
  }
  if (options_.observational) {
    read_only_ = true;
    record_clean_shutdown();
    return {};
  }
  if (wal_handle_ != nullptr) {
    Sequence ignored{};
    const auto closed = append_frame(RecordType::CleanShutdown, kFlagNone, AttemptId{}, {},
                                     ignored);
    if (!closed) {
      std::fclose(wal_handle_);
      wal_handle_ = nullptr;
      read_only_ = true;
      return closed.error();
    }
    std::fclose(wal_handle_);
    wal_handle_ = nullptr;
  }
  read_only_ = true;
  return {};
}

// An inspection leaves the clean shutdown marker the next open looks for, but only
// in a complete log that nobody owns and that did not grow since it was read.
void Store::record_clean_shutdown() {
  if (recovery_.opened_clean || recovery_.manifest_rebuilt ||
      recovery_.truncated_tail_bytes != 0 || wal_bytes_ == 0) {
    return;
  }
  if (!reopen_wal(1)) {
    return;
  }
  if (std::fseek(wal_handle_, 0, SEEK_END) == 0 &&
      std::ftell(wal_handle_) == static_cast<long>(wal_bytes_)) {
    Sequence ignored{};
    (void)append_frame(RecordType::CleanShutdown, kFlagNone, AttemptId{}, {}, ignored);
  }
  if (wal_handle_ != nullptr) {
    std::fclose(wal_handle_);
    wal_handle_ = nullptr;
  }
}

Result<void> Store::WriteSnapshot(const std::vector<std::uint8_t>& snapshot) {
  std::lock_guard<std::mutex> guard(mutex_);
  if (wal_handle_ == nullptr) {
    return options_.observational
               ? make_error(ErrorCode::Unauthorized, "an observational open cannot write")
               : make_error(ErrorCode::ShuttingDown, "store is closed");
  }
  if (snapshot.size() > limits::kMaxSnapshotBytes) {
    return make_error(ErrorCode::TooLarge, "snapshot exceeds the configured budget");
  }
  const std::uint64_t sequence = last_sequence_.value();
  Digest256 identity;
  (void)Digest256::parse_hex(store_id_, identity);
  const std::vector<std::uint8_t> encoded =
      encode_snapshot(sequence, identity, durable_epoch_, snapshot);
  if (encoded.empty()) {
    return make_error(ErrorCode::TooLarge, "snapshot encoding exceeded its budget");
  }
  const std::string target = join_path(options_.directory, snapshot_file_name(sequence));
  const std::string previous_path = snapshot_path_;

  const auto written = write_file_atomic(target, encoded);
  if (!written) {
    return written.error();
  }

  snapshot_path_ = target;
  snapshot_sequence_ = sequence;
  // From here on the snapshot covers the intents still in flight, so a commit for
  // one of them could not be replayed any more and is refused.
  staged_.clear();
  const auto manifest = write_manifest(options_);
  if (!manifest) {
    return manifest.error();
  }

  // Retire the log prefix the snapshot now covers. A crash before this point
  // is harmless: replay skips every record at or below the snapshot sequence,
  // and the snapshot file is checksummed and referenced by the manifest. The log
  // is cut in place, so its ownership is held without interruption.
  const auto truncated = cut_file(wal_handle_, 0);
  if (!truncated) {
    return truncated.error();
  }
  wal_bytes_ = 0;
  if (!previous_path.empty() && previous_path != target) {
    (void)remove_file(previous_path);
  }
  return {};
}

Result<void> Store::Verify() const {
  std::lock_guard<std::mutex> guard(mutex_);
  if (options_.observational) {
    // The owner may have moved on since this open, so everything is read afresh.
    // A torn tail is not damage: the next owner cuts it.
    const auto probe = Open(options_);
    if (!probe) {
      return probe.error();
    }
    if ((*probe)->recovery_.manifest_rebuilt) {
      return make_error(ErrorCode::Corrupt, "manifest is missing or damaged");
    }
    return {};
  }
  const auto manifest = read_file(manifest_path_, 64u << 10);
  if (!manifest) {
    return manifest.error();
  }
  if (manifest->size() < 12) {
    return make_error(ErrorCode::Corrupt, "manifest is too small");
  }
  const std::uint32_t expected_crc =
      static_cast<std::uint32_t>(load_le(manifest->data() + manifest->size() - 4, 4));
  if (crc32c(manifest->data(), manifest->size() - 4) != expected_crc) {
    return make_error(ErrorCode::Corrupt, "manifest checksum mismatch");
  }
  if (!snapshot_path_.empty()) {
    const auto bytes =
        read_file(snapshot_path_, limits::kMaxSnapshotBytes + kSnapshotOverheadBytes);
    if (!bytes) {
      return bytes.error();
    }
    const auto decoded = decode_snapshot(*bytes);
    if (!decoded) {
      return decoded.error();
    }
    if (decoded->sequence != snapshot_sequence_) {
      return make_error(ErrorCode::Corrupt, "snapshot sequence mismatch during verification");
    }
  }
  const auto wal_exists = path_exists(wal_path_);
  if (!wal_exists) {
    return wal_exists.error();
  }
  if (*wal_exists) {
    const auto bytes = read_file(wal_path_, kMaxWalScanBytes);
    if (!bytes) {
      return bytes.error();
    }
    std::size_t offset = 0;
    while (offset + kFrameHeaderBytes <= bytes->size()) {
      const FrameView frame = parse_frame(*bytes, offset);
      if (!frame.ok) {
        return make_error(ErrorCode::Corrupt, "write-ahead log frame failed verification");
      }
      offset = frame.next_offset;
    }
    if (offset != bytes->size()) {
      return make_error(ErrorCode::Corrupt, "write-ahead log has a torn tail");
    }
  }
  return {};
}

}  // namespace qosfabric





