// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Transport, wire format and command line promises, each one checked against
// the real programs and real loopback sockets.

#include "harness.hpp"
#include "tempdir.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "qosfabric/qosfabric.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#ifndef QOSFABRIC_CLI_PATH
#define QOSFABRIC_CLI_PATH "qosfabric_cli"
#endif
#ifndef QOSFABRIC_PUBLISHER_PATH
#define QOSFABRIC_PUBLISHER_PATH "qosfabric_publisher"
#endif

using namespace qosfabric;

namespace {

using Bytes = std::vector<std::uint8_t>;

#ifdef _WIN32
std::wstring widen(const std::string& utf8) {
  const int length = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                           nullptr, 0);
  std::wstring out(static_cast<std::size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), length);
  return out;
}

// Every child ends with this process, also when a case is stopped from outside.
HANDLE child_job() {
  static const HANDLE job = [] {
    const HANDLE created = ::CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
    return created;
  }();
  return job;
}
#endif

// A program of this repository, started with both output streams in one file.
class Child {
 public:
  Child(const std::string& program, const std::vector<std::string>& arguments,
        const std::string& output_path, bool output_writable = true) {
#ifdef _WIN32
    std::wstring command = L"\"" + widen(program) + L"\"";
    for (const std::string& argument : arguments) {
      command += L" \"" + widen(argument) + L"\"";
    }
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const HANDLE log = ::CreateFileW(widen(output_path).c_str(), GENERIC_WRITE, share, &inherit,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    // A handle that can only be read stands for output that cannot be written.
    const HANDLE broken = ::CreateFileW(widen(output_path).c_str(), GENERIC_READ, share, &inherit,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = output_writable ? log : broken;
    startup.hStdError = log;
    PROCESS_INFORMATION info{};
    if (::CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                         CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup,
                         &info) != 0) {
      ::AssignProcessToJobObject(child_job(), info.hProcess);
      ::ResumeThread(info.hThread);
      ::CloseHandle(info.hThread);
      process_ = info.hProcess;
    }
    ::CloseHandle(log);
    ::CloseHandle(broken);
#else
    std::vector<std::string> text{program};
    text.insert(text.end(), arguments.begin(), arguments.end());
    std::vector<char*> raw;
    for (std::string& item : text) {
      raw.push_back(item.data());
    }
    raw.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_addopen(&actions, 2, output_path.c_str(),
                                       O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ::posix_spawn_file_actions_addopen(&actions, 1, output_path.c_str(),
                                       output_writable ? O_WRONLY | O_APPEND : O_RDONLY, 0600);
    if (::posix_spawn(&process_, program.c_str(), &actions, nullptr, raw.data(), environ) != 0) {
      process_ = -1;
    }
    ::posix_spawn_file_actions_destroy(&actions);
#endif
  }
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;
  ~Child() { stop(); }

  // The exit code, or nothing when the program is still running afterwards.
  std::optional<int> exit_within(std::chrono::seconds budget) {
#ifdef _WIN32
    const auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(budget).count();
    if (process_ == nullptr ||
        ::WaitForSingleObject(process_, static_cast<DWORD>(wait_ms)) != WAIT_OBJECT_0) {
      return std::nullopt;
    }
    DWORD code = 0;
    ::GetExitCodeProcess(process_, &code);
    return static_cast<int>(code);
#else
    const auto end = std::chrono::steady_clock::now() + budget;
    while (process_ > 0) {
      int status = 0;
      if (::waitpid(process_, &status, WNOHANG) == process_) {
        process_ = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
      }
      if (std::chrono::steady_clock::now() >= end) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return std::nullopt;
#endif
  }

  void stop() {
#ifdef _WIN32
    if (process_ != nullptr) {
      ::TerminateProcess(process_, 9);
      ::WaitForSingleObject(process_, INFINITE);
      ::CloseHandle(process_);
      process_ = nullptr;
    }
#else
    if (process_ > 0) {
      ::kill(process_, SIGKILL);
      int status = 0;
      (void)::waitpid(process_, &status, 0);
      process_ = -1;
    }
#endif
  }

 private:
#ifdef _WIN32
  HANDLE process_{nullptr};
#else
  pid_t process_{-1};
#endif
};

std::string read_text(const std::string& path) {
  const auto bytes = read_file(path, 1u << 20);
  return bytes ? std::string(bytes->begin(), bytes->end()) : std::string{};
}

void write_text(const std::string& path, const std::string& text) {
  QOS_CHECK(write_file_atomic(path, Bytes(text.begin(), text.end())).has_value());
}

bool exists(const std::string& path) {
  const auto found = path_exists(path);
  return found && *found;
}

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

// Runs one command to its end. A command that serves instead of ending is
// stopped and has no exit code.
std::optional<int> run(const char* program, const std::vector<std::string>& arguments,
                       const std::string& log, bool output_writable = true) {
  Child child(program, arguments, log, output_writable);
  return child.exit_within(std::chrono::seconds(15));
}

bool refused(const std::optional<int>& code) { return code.has_value() && *code != 0; }

void create_store(const std::string& path) {
  RegistryOptions options;
  options.directory = path;
  auto registry = Registry::Open(options);
  QOS_REQUIRE(registry.has_value());
  QOS_CHECK((*registry)->Close().has_value());
}

// The epoch an inspection of the store sees, zero when it cannot be opened.
std::uint64_t stored_epoch(const std::string& path) {
  RegistryOptions options;
  options.directory = path;
  options.claim_authority = false;
  const auto registry = Registry::Open(options);
  return registry ? (*registry)->current_epoch().value() : 0;
}

// A port that was free a moment ago and that nobody serves.
std::string unserved_port() {
  const auto listener = listen_loopback(0, 1);
  const auto port = listener ? local_port(*listener) : Result<std::uint16_t>(std::uint16_t{1});
  return std::to_string(port ? *port : std::uint16_t{1});
}

// A registry server process on a port of its own.
class Server {
 public:
  explicit Server(const qostest::TempDir& directory)
      : port_file_(directory.child("port.txt")),
        child_(QOSFABRIC_CLI_PATH,
               {"serve", "--store", directory.child("store"), "--port-file", port_file_},
               directory.child("server.log")) {
    for (int i = 0; i < 3000 && port_ == 0; ++i) {
      for (const char c : read_text(port_file_)) {
        if (c >= '0' && c <= '9') {
          port_ = static_cast<std::uint16_t>(port_ * 10 + (c - '0'));
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  [[nodiscard]] bool ready() const { return port_ != 0; }
  [[nodiscard]] Result<TcpSocket> connect(std::uint32_t timeout_ms = 10'000) const {
    return connect_loopback(port_, timeout_ms);
  }

 private:
  std::string port_file_;
  std::uint16_t port_{0};
  Child child_;
};

std::optional<Frame> receive(const TcpSocket& socket) {
  const auto raw = socket.recv_frame();
  if (!raw) {
    return std::nullopt;
  }
  auto frame = decode_frame(*raw);
  return frame ? std::optional<Frame>(*frame) : std::nullopt;
}

bool answers_ping(const TcpSocket& socket) {
  if (!socket.send_all(encode_frame(MessageType::Ping, {}))) {
    return false;
  }
  const auto reply = receive(socket);
  return reply && reply->type == MessageType::Pong;
}

std::optional<HelloAckMessage> hello_reply(const TcpSocket& socket) {
  const auto reply = receive(socket);
  if (!reply || reply->type != MessageType::HelloAck) {
    return std::nullopt;
  }
  const auto ack = decode_hello_ack(reply->body);
  return ack ? std::optional<HelloAckMessage>(*ack) : std::nullopt;
}

std::optional<HelloAckMessage> greet(const TcpSocket& socket, const std::string& publisher,
                                     std::uint32_t ttl_ms = 600'000) {
  HelloMessage hello;
  hello.publisher = PublisherId{publisher};
  hello.incarnation = PublisherIncarnation{1};
  hello.boot = BootId::generate();
  hello.ttl_ms = ttl_ms;
  hello.origin = "test";
  if (!socket.send_all(encode_frame(MessageType::Hello, encode_hello(hello)))) {
    return std::nullopt;
  }
  return hello_reply(socket);
}

ResourceCapability capability_of(const std::string& publisher, FabricEpoch epoch) {
  ResourceCapability value;
  value.resource = ResourceId{"r1"};
  value.generation = Generation{1};
  value.epoch = epoch;
  value.publisher = PublisherId{publisher};
  value.incarnation = PublisherIncarnation{1};
  value.published_at_ms = system_now_millis();
  value.expires_at_ms = value.published_at_ms + 600'000;
  value.state = CapabilityState::Available;
  value.supported_rate_bps = 1'000'000;
  value.diversity_domain = DiversityDomain{"d1"};
  return value;
}

template <class T>
Bytes publication(const T& value, std::uint8_t flags) {
  ByteWriter writer;
  canonical_encode(value, writer);
  Bytes body{flags};
  body.insert(body.end(), writer.data().begin(), writer.data().end());
  return body;
}

std::optional<PublishAckMessage> publish(const TcpSocket& socket, MessageType type,
                                         const Bytes& body) {
  if (!socket.send_all(encode_frame(type, body))) {
    return std::nullopt;
  }
  const auto reply = receive(socket);
  if (!reply || reply->type != MessageType::PublishAck) {
    return std::nullopt;
  }
  const auto ack = decode_publish_ack(reply->body);
  return ack ? std::optional<PublishAckMessage>(*ack) : std::nullopt;
}

std::optional<RegistryStatusMessage> registry_status(const TcpSocket& socket) {
  if (!socket.send_all(encode_frame(MessageType::RegistryStatus, {}))) {
    return std::nullopt;
  }
  const auto reply = receive(socket);
  if (!reply || reply->type != MessageType::RegistryStatus) {
    return std::nullopt;
  }
  const auto status = decode_registry_status(reply->body);
  return status ? std::optional<RegistryStatusMessage>(*status) : std::nullopt;
}

}  // namespace

// --- Sockets and messages ---------------------------------------------------

QOS_TEST(one_receive_has_one_deadline) {
  const auto listener = listen_loopback(0, 4);
  QOS_REQUIRE(listener.has_value());
  const auto port = local_port(*listener);
  QOS_REQUIRE(port.has_value());
  auto client = connect_loopback(*port, 400);
  QOS_REQUIRE(client.has_value());
  const auto peer = accept_connection(*listener);
  QOS_REQUIRE(peer.has_value());
  // Sixty bytes, one every 50 ms: each arrives in time, all of them do not.
  std::thread slow([&peer] {
    for (int i = 0; i < 60 && peer->send_all({0}); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  const auto received = client->recv_exact(60);
  client->close();
  slow.join();
  QOS_CHECK(!received.has_value());
}

QOS_TEST(a_closed_peer_is_reported_as_closed) {
  const auto listener = listen_loopback(0, 4);
  QOS_REQUIRE(listener.has_value());
  const auto port = local_port(*listener);
  QOS_REQUIRE(port.has_value());
  const auto client = connect_loopback(*port, 10'000);
  QOS_REQUIRE(client.has_value());
  auto peer = accept_connection(*listener);
  QOS_REQUIRE(peer.has_value());
  peer->close();
  const auto received = client->recv_exact(1);
  QOS_REQUIRE(!received.has_value());
  QOS_CHECK(contains(received.error().detail(), "closed the connection"));
}

QOS_TEST(a_closed_listener_frees_its_port_while_a_child_runs) {
  qostest::TempDir directory("inherit");
  auto listener = listen_loopback(0, 4);
  QOS_REQUIRE(listener.has_value());
  const auto port = local_port(*listener);
  QOS_REQUIRE(port.has_value());
  const Server child(directory);
  QOS_REQUIRE(child.ready());
  listener->close();
  QOS_CHECK(listen_loopback(*port, 4).has_value());
}

QOS_TEST(messages_without_a_meaning_are_refused) {
  QOS_CHECK(!decode_frame(encode_frame(MessageType::Unknown, {})).has_value());

  HelloAckMessage hello;
  hello.status = WireStatus::Ok;
  QOS_CHECK(!decode_hello_ack(encode_hello_ack(hello)).has_value());
  hello.epoch = FabricEpoch{1};
  hello.lease = LeaseId{1};
  QOS_CHECK(decode_hello_ack(encode_hello_ack(hello)).has_value());

  PublishAckMessage published;
  published.status = WireStatus::Ok;
  QOS_CHECK(!decode_publish_ack(encode_publish_ack(published)).has_value());
  published.generation = Generation{1};
  QOS_CHECK(decode_publish_ack(encode_publish_ack(published)).has_value());
}

// --- Server -----------------------------------------------------------------

QOS_TEST(a_silent_client_does_not_hold_up_the_others) {
  qostest::TempDir directory("silent");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  const auto silent = server.connect();
  QOS_REQUIRE(silent.has_value());
  const auto other = server.connect();
  QOS_REQUIRE(other.has_value());
  QOS_CHECK(answers_ping(*other));
}

QOS_TEST(a_client_beyond_the_limit_hears_the_reason) {
  qostest::TempDir directory("limit");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  std::vector<TcpSocket> clients;
  for (std::uint32_t i = 0; i < limits::kMaxServerConnections; ++i) {
    auto client = server.connect();
    QOS_REQUIRE(client.has_value());
    QOS_REQUIRE(answers_ping(*client));
    clients.push_back(std::move(*client));
  }
  {
    const auto extra = server.connect();
    QOS_REQUIRE(extra.has_value());
    const auto ack = greet(*extra, "bus-1");
    QOS_REQUIRE(ack.has_value());
    QOS_CHECK(ack->status != WireStatus::Ok);
    QOS_CHECK(contains(ack->detail, "maximum number of connections"));
  }
  // The place of a client that left is free again.
  clients.pop_back();
  const auto next = server.connect();
  QOS_REQUIRE(next.has_value());
  QOS_CHECK(answers_ping(*next));
}

QOS_TEST(a_damaged_message_is_answered_with_the_reason) {
  qostest::TempDir directory("damaged");
  const Server server(directory);
  QOS_REQUIRE(server.ready());

  Bytes flipped = encode_frame(MessageType::Ping, {});
  flipped.back() ^= 0x01u;
  // The declared length is beyond the budget and the client is still sending
  // when it is refused.
  Bytes oversized(1u << 20, std::uint8_t{0xFF});
  const Bytes trailing = encode_frame(MessageType::Ping, {1});
  HelloMessage nobody;
  nobody.publisher = PublisherId{"bus-1"};
  nobody.boot = BootId::generate();
  const Bytes no_incarnation = encode_frame(MessageType::Hello, encode_hello(nobody));
  const Bytes no_request = encode_frame(MessageType::Pong, {});

  for (const Bytes& message : {flipped, oversized, trailing, no_incarnation, no_request}) {
    const auto client = server.connect();
    QOS_REQUIRE(client.has_value());
    (void)client->send_all(message);
    const auto ack = hello_reply(*client);
    QOS_REQUIRE(ack.has_value());
    QOS_CHECK(ack->status != WireStatus::Ok);
    QOS_CHECK(!ack->detail.empty());
  }
}

QOS_TEST(a_connection_publishes_only_under_the_lease_it_claimed) {
  qostest::TempDir directory("lease");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  FabricEpoch epoch;
  {
    const auto owner = server.connect();
    QOS_REQUIRE(owner.has_value());
    const auto ack = greet(*owner, "bus-1");
    QOS_REQUIRE(ack.has_value() && ack->status == WireStatus::Ok);
    epoch = ack->epoch;
  }
  // The lease of bus-1 is still running, but this connection never claimed it.
  const auto stranger = server.connect();
  QOS_REQUIRE(stranger.has_value());
  const auto ack = publish(*stranger, MessageType::PublishCapability,
                           publication(capability_of("bus-1", epoch), 1));
  QOS_REQUIRE(ack.has_value());
  QOS_CHECK_EQ(ack->status, WireStatus::Unauthorized);
}

QOS_TEST(an_expired_lease_no_longer_publishes) {
  qostest::TempDir directory("expired");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  const auto client = server.connect();
  QOS_REQUIRE(client.has_value());
  const auto hello = greet(*client, "bus-1", 1);
  QOS_REQUIRE(hello.has_value() && hello->status == WireStatus::Ok);
  while (system_now_millis() <= hello->expires_at_ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto ack = publish(*client, MessageType::PublishCapability,
                           publication(capability_of("bus-1", hello->epoch), 1));
  QOS_REQUIRE(ack.has_value());
  QOS_CHECK_EQ(ack->status, WireStatus::Unauthorized);
}

QOS_TEST(reservations_receive_consecutive_generations) {
  qostest::TempDir directory("reservations");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  const auto client = server.connect();
  QOS_REQUIRE(client.has_value());
  const auto hello = greet(*client, "bus-1");
  QOS_REQUIRE(hello.has_value() && hello->status == WireStatus::Ok);
  Reservation value;
  value.resource = ResourceId{"r1"};
  value.generation = Generation{1};
  value.class_id = QoSClassId{"voice"};
  value.class_generation = Generation{1};
  value.epoch = hello->epoch;
  value.publisher = PublisherId{"bus-1"};
  value.incarnation = PublisherIncarnation{1};
  value.expires_at_ms = system_now_millis() + 600'000;
  for (std::uint64_t i = 1; i <= 3; ++i) {
    value.reserved_min_rate_bps = i * 1000;
    const auto ack = publish(*client, MessageType::PublishReservation, publication(value, 1));
    QOS_REQUIRE(ack.has_value());
    QOS_CHECK_EQ(ack->status, WireStatus::Ok);
    QOS_CHECK_EQ(ack->generation.value(), i);
  }
  const auto status = registry_status(*client);
  QOS_REQUIRE(status.has_value());
  QOS_CHECK_EQ(status->conflicts, std::uint64_t{0});
}

QOS_TEST(undefined_bytes_in_a_publication_are_refused) {
  qostest::TempDir directory("undefined");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  const auto client = server.connect();
  QOS_REQUIRE(client.has_value());
  const auto hello = greet(*client, "bus-1");
  QOS_REQUIRE(hello.has_value() && hello->status == WireStatus::Ok);
  const ResourceCapability value = capability_of("bus-1", hello->epoch);
  Bytes trailing = publication(value, 1);
  trailing.push_back(0);
  for (const Bytes& body : {trailing, publication(value, 3), Bytes{}}) {
    const auto ack = publish(*client, MessageType::PublishCapability, body);
    QOS_REQUIRE(ack.has_value());
    QOS_CHECK_EQ(ack->status, WireStatus::Rejected);
  }
  const auto ack = publish(*client, MessageType::PublishCapability, publication(value, 1));
  QOS_REQUIRE(ack.has_value());
  QOS_CHECK_EQ(ack->status, WireStatus::Ok);
  QOS_CHECK_EQ(ack->generation.value(), std::uint64_t{1});
}

QOS_TEST(clients_at_once_never_share_a_generation) {
  qostest::TempDir directory("together");
  const Server server(directory);
  QOS_REQUIRE(server.ready());
  constexpr std::size_t kClients = 4;
  constexpr std::size_t kEach = 8;
  std::vector<TcpSocket> clients;
  std::vector<FabricEpoch> epochs;
  for (std::size_t i = 0; i < kClients; ++i) {
    auto client = server.connect(30'000);
    QOS_REQUIRE(client.has_value());
    const auto hello = greet(*client, "bus-" + std::to_string(i));
    QOS_REQUIRE(hello.has_value() && hello->status == WireStatus::Ok);
    epochs.push_back(hello->epoch);
    clients.push_back(std::move(*client));
  }
  std::vector<std::vector<std::uint64_t>> received(kClients);
  std::vector<std::thread> threads;
  for (std::size_t i = 0; i < kClients; ++i) {
    threads.emplace_back([&clients, &epochs, &received, i] {
      for (std::size_t n = 0; n < kEach; ++n) {
        ResourceCapability value = capability_of("bus-" + std::to_string(i), epochs[i]);
        value.supported_rate_bps = 1000 * i + n;
        const auto ack =
            publish(clients[i], MessageType::PublishCapability, publication(value, 1));
        received[i].push_back(ack && ack->status == WireStatus::Ok ? ack->generation.value() : 0);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  std::vector<std::uint64_t> all;
  for (const std::vector<std::uint64_t>& part : received) {
    all.insert(all.end(), part.begin(), part.end());
  }
  std::sort(all.begin(), all.end());
  QOS_REQUIRE(all.size() == kClients * kEach);
  for (std::size_t i = 0; i < all.size(); ++i) {
    QOS_CHECK_EQ(all[i], static_cast<std::uint64_t>(i + 1));
  }
}

QOS_TEST(a_server_without_its_port_leaves_the_epoch_alone) {
  qostest::TempDir directory("taken");
  const std::string store = directory.child("store");
  create_store(store);
  const std::uint64_t before = stored_epoch(store);
  QOS_REQUIRE(before != 0);
  const auto listener = listen_loopback(0, 4);
  QOS_REQUIRE(listener.has_value());
  const auto port = local_port(*listener);
  QOS_REQUIRE(port.has_value());
  QOS_CHECK(refused(run(QOSFABRIC_CLI_PATH,
                        {"serve", "--store", store, "--port", std::to_string(*port)},
                        directory.child("serve.log"))));
  QOS_CHECK_EQ(stored_epoch(store), before);
}

// --- Command lines ----------------------------------------------------------

QOS_TEST(inspecting_a_missing_store_creates_nothing) {
  qostest::TempDir directory("inspect");
  const std::string missing = directory.child("missing");
  const std::string other = directory.child("other");
  QOS_REQUIRE(ensure_directory(other).has_value());
  write_text(other + "/notes.txt", "not a store");
  for (const char* command : {"status", "verify"}) {
    for (const std::string& store : {missing, other}) {
      QOS_CHECK(refused(run(QOSFABRIC_CLI_PATH, {command, "--store", store},
                            directory.child("inspect.log"))));
    }
  }
  QOS_CHECK(!exists(missing));
  const auto entries = list_directory(other);
  QOS_REQUIRE(entries.has_value());
  QOS_CHECK_EQ(entries->size(), std::size_t{1});
}

QOS_TEST(a_wrong_command_line_changes_no_store) {
  qostest::TempDir directory("command-line");
  const std::string store = directory.child("store");
  const std::vector<std::vector<std::string>> commands = {
      {"init", "--store", store, "--port", "5"},
      {"init", "--store", store, "--store", store},
      {"init", "--store", store, "--once"},
      {"scenario", "--store", store, "--file", directory.child("missing.scenario")},
      {"serve", "--store", store, "--port", "70000", "--once"},
      {"serve", "--store", store, "--port-file", ""},
  };
  for (const std::vector<std::string>& command : commands) {
    QOS_CHECK(refused(run(QOSFABRIC_CLI_PATH, command, directory.child("command.log"))));
    QOS_CHECK(!exists(store));
  }
}

QOS_TEST(the_publisher_checks_its_options_before_it_counts) {
  qostest::TempDir directory("publisher");
  const std::string boot = directory.child("publisher.boot");
  const std::vector<std::vector<std::string>> wrong = {
      {"--state", "splendid"}, {"--isolation", "none-at-all"}, {"--rate", "5x"},
      {"--loss", "4294967296"}, {"--domain", "a b"},           {"--host", "192.0.2.1"},
      {"--predicates", "a b"}, {"--rate", "1", "--rate", "2"}, {"--publisher-id", "a b"},
  };
  for (const std::vector<std::string>& options : wrong) {
    std::vector<std::string> arguments = {"--port", unserved_port(), "--boot-file", boot,
                                          "--timeout-ms", "1000"};
    arguments.insert(arguments.end(), options.begin(), options.end());
    QOS_CHECK(refused(run(QOSFABRIC_PUBLISHER_PATH, arguments, directory.child("publisher.log"))));
    QOS_CHECK(!exists(boot));
    (void)remove_file(boot);
  }
}

QOS_TEST(the_boot_counter_never_starts_again) {
  qostest::TempDir directory("boot");
  const std::string boot = directory.child("publisher.boot");
  for (const std::string text : {"18446744073709551615\n", "99999999999999999999\n"}) {
    write_text(boot, text);
    QOS_CHECK(refused(run(QOSFABRIC_PUBLISHER_PATH,
                          {"--port", unserved_port(), "--boot-file", boot, "--timeout-ms", "1000"},
                          directory.child("publisher.log"))));
    QOS_CHECK_EQ(read_text(boot), text);
  }
}

#ifdef _WIN32
QOS_TEST(an_unreadable_boot_file_is_not_a_first_start) {
  qostest::TempDir directory("unreadable");
  const std::string boot = directory.child("publisher.boot");
  write_text(boot, "41\n");
  // Another program holds the file so that it can be replaced but not read.
  const HANDLE holder = ::CreateFileW(widen(boot).c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  QOS_REQUIRE(holder != INVALID_HANDLE_VALUE);
  const std::string log = directory.child("publisher.log");
  QOS_CHECK(refused(run(QOSFABRIC_PUBLISHER_PATH,
                        {"--port", unserved_port(), "--boot-file", boot, "--timeout-ms", "1000"},
                        log)));
  ::CloseHandle(holder);
  QOS_CHECK_EQ(read_text(boot), std::string("41\n"));
  QOS_CHECK(contains(read_text(log), "boot counter read failed"));
}
#endif

QOS_TEST(a_scenario_line_is_read_exactly_or_refused) {
  qostest::TempDir directory("scenario");
  const std::vector<std::string> lines = {
      "class c 1 min_rat=1000",
      "class c 1 min_rate=1000 min_rate=2000",
      "class c 1 loss=4294967296",
      "class c 1 priority=4294967297",
      "class c 1 min_rate=1000 disjoint=4294967298",
      "policy p 1 stale_epochs=4294967296",
      "policy p 1 max_age=5",
      "publisher b 2 ttl=5",
      "advance-epoch twice",
      "compact all",
      "now 99999999999999999999",
      "capability r 1 publisher=b incarnation=1 domain=d published=soon",
  };
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string file = directory.child("wrong.scenario");
    write_text(file, "publisher b 1\n" + lines[i] + "\n");
    const std::string log = directory.child("scenario.log");
    const auto code = run(QOSFABRIC_CLI_PATH,
                          {"scenario", "--store", directory.child("store") + std::to_string(i),
                           "--file", file},
                          log);
    if (!refused(code) || !contains(read_text(log), "line 2")) {
      ::qostest::record_failure(__FILE__, __LINE__, "accepted: " + lines[i]);
    }
  }
}

QOS_TEST(output_that_cannot_be_written_is_a_failure) {
  qostest::TempDir directory("output");
  create_store(directory.child("store"));
  const std::string log = directory.child("output.log");
  QOS_CHECK(refused(run(QOSFABRIC_CLI_PATH, {"version"}, log, false)));
  QOS_CHECK(refused(
      run(QOSFABRIC_CLI_PATH, {"verify", "--store", directory.child("store")}, log, false)));
}

QOS_TEST(a_store_path_is_used_as_it_was_written) {
  qostest::TempDir directory("path");
  // A character no Windows code page of a Latin alphabet holds.
  const std::string store = directory.child("store-\xE4\xB8\xAD");
  QOS_CHECK_EQ(run(QOSFABRIC_CLI_PATH, {"init", "--store", store}, directory.child("init.log"))
                   .value_or(-1),
               0);
  QOS_CHECK(exists(store));
}
