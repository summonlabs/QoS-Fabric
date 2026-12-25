// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// qosfabric_publisher: a real publisher agent process.
//
// It owns a durable boot counter, claims a lease from a registry server over a
// real framed TCP connection, and publishes resource capability declarations.
// Restarting it increments its durable incarnation, which is what lets the
// registry fence the previous process incarnation.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "qosfabric/net.hpp"
#include "qosfabric/registry.hpp"
#include "qosfabric/serialize.hpp"
#include "qosfabric/wire.hpp"

#include "arguments.hpp"

namespace {

using namespace qosfabric;

struct Options {
  std::string host{"127.0.0.1"};
  std::uint16_t port{0};
  std::string publisher_id{"publisher"};
  std::string boot_file{};
  std::uint32_t ttl_ms{60000};
  std::string resource{"resource"};
  std::string domain{"domain-0"};
  std::string state{"available"};
  std::uint64_t rate_bps{10'000'000};
  std::uint64_t latency_us{100};
  std::uint64_t jitter_us{10};
  std::uint32_t loss_ppm{0};
  std::string isolation{"queue-isolated"};
  std::string treatment{"rate-limited"};
  std::uint32_t priority_rank{4};
  std::vector<std::string> predicates{};
  std::uint32_t publishes{1};
  std::uint32_t interval_ms{0};
  std::uint32_t timeout_ms{10000};
  bool quiet{false};
};

void usage() {
  std::fputs(
      "usage: qosfabric_publisher --port N [options]\n"
      "  --host H            server host (loopback only)\n"
      "  --port N            server port (required)\n"
      "  --publisher-id ID   publisher identity (default: publisher)\n"
      "  --boot-file PATH    durable incarnation counter file\n"
      "  --ttl-ms N          requested lease duration\n"
      "  --resource ID       resource identity to publish for\n"
      "  --domain ID         failure domain the resource claims\n"
      "  --state S           available|degraded|unavailable|unknown\n"
      "  --rate N            supported rate in bits per second\n"
      "  --latency N         worst-case added latency in microseconds\n"
      "  --jitter N          worst-case added jitter in microseconds\n"
      "  --loss N            loss bound in parts per million\n"
      "  --isolation S       isolation ladder position\n"
      "  --treatment S       service treatment ladder position\n"
      "  --priority N        highest priority rank honoured\n"
      "  --predicates a,b    declared capability predicates\n"
      "  --publishes N       number of declarations to publish\n"
      "  --interval-ms N     delay between declarations\n"
      "  --timeout-ms N      receive timeout\n"
      "  --quiet             suppress progress lines\n",
      stderr);
}

Result<std::uint64_t> read_incarnation(const std::string& path) {
  if (path.empty()) {
    return std::uint64_t{0};
  }
  auto bytes = read_file(path, 64);
  if (!bytes) {
    if (bytes.error().code() != ErrorCode::NotFound) {
      return bytes.error();
    }
    // A file that cannot be opened is only a first start when there is no file.
    // Counting from one again would reuse incarnations.
    const auto exists = path_exists(path);
    if (!exists) {
      return exists.error();
    }
    if (*exists) {
      return make_error(ErrorCode::IoError, "boot file exists but cannot be read");
    }
    return std::uint64_t{0};
  }
  std::string text(bytes->begin(), bytes->end());
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  // The counter must still have a successor.
  const auto value =
      qosfabric_tools::parse_number(text, std::numeric_limits<std::uint64_t>::max() - 1);
  if (!value) {
    return make_error(ErrorCode::Corrupt, "boot file does not hold a decimal counter in range");
  }
  return *value;
}

Result<void> write_incarnation(const std::string& path, std::uint64_t value) {
  if (path.empty()) {
    return {};
  }
  const std::string text = std::to_string(value) + "\n";
  const std::vector<std::uint8_t> bytes(text.begin(), text.end());
  return write_file_atomic(path, bytes);
}

bool parse_options(const std::vector<std::string>& arguments, Options& options) {
  std::set<std::string> seen;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    const std::string& flag = arguments[i];
    if (flag == "--help" || flag == "-h") {
      usage();
      return false;
    }
    if (!seen.insert(flag).second) {
      std::fprintf(stderr, "repeated option: %s\n", flag.c_str());
      return false;
    }
    if (flag == "--quiet") {
      options.quiet = true;
      continue;
    }
    std::string* text = nullptr;
    std::uint64_t* wide = nullptr;
    std::uint32_t* narrow = nullptr;
    if (flag == "--host") {
      text = &options.host;
    } else if (flag == "--publisher-id") {
      text = &options.publisher_id;
    } else if (flag == "--boot-file") {
      text = &options.boot_file;
    } else if (flag == "--resource") {
      text = &options.resource;
    } else if (flag == "--domain") {
      text = &options.domain;
    } else if (flag == "--state") {
      text = &options.state;
    } else if (flag == "--isolation") {
      text = &options.isolation;
    } else if (flag == "--treatment") {
      text = &options.treatment;
    } else if (flag == "--rate") {
      wide = &options.rate_bps;
    } else if (flag == "--latency") {
      wide = &options.latency_us;
    } else if (flag == "--jitter") {
      wide = &options.jitter_us;
    } else if (flag == "--ttl-ms") {
      narrow = &options.ttl_ms;
    } else if (flag == "--loss") {
      narrow = &options.loss_ppm;
    } else if (flag == "--priority") {
      narrow = &options.priority_rank;
    } else if (flag == "--publishes") {
      narrow = &options.publishes;
    } else if (flag == "--interval-ms") {
      narrow = &options.interval_ms;
    } else if (flag == "--timeout-ms") {
      narrow = &options.timeout_ms;
    } else if (flag != "--port" && flag != "--predicates") {
      std::fprintf(stderr, "unrecognised argument: %s\n", flag.c_str());
      usage();
      return false;
    }
    if (i + 1 >= arguments.size() || arguments[i + 1].empty()) {
      std::fprintf(stderr, "option %s requires a value\n", flag.c_str());
      return false;
    }
    const std::string& value = arguments[++i];
    if (text != nullptr) {
      *text = value;
      continue;
    }
    if (flag == "--predicates") {
      std::string token;
      for (const char c : value + ",") {
        if (c != ',') {
          token.push_back(c);
        } else if (!token.empty()) {
          options.predicates.push_back(token);
          token.clear();
        }
      }
      continue;
    }
    const std::uint64_t maximum =
        flag == "--port" ? 65535u
                         : (wide != nullptr ? std::numeric_limits<std::uint64_t>::max()
                                            : std::numeric_limits<std::uint32_t>::max());
    const auto number = qosfabric_tools::parse_number(value, maximum);
    if (!number) {
      std::fprintf(stderr, "option %s requires a number in range\n", flag.c_str());
      return false;
    }
    if (wide != nullptr) {
      *wide = *number;
    } else if (narrow != nullptr) {
      *narrow = static_cast<std::uint32_t>(*number);
    } else {
      options.port = static_cast<std::uint16_t>(*number);
    }
  }
  if (options.port == 0) {
    std::fputs("--port is required\n", stderr);
    return false;
  }
  if (options.host != "127.0.0.1" && options.host != "localhost") {
    std::fputs("--host accepts the loopback address 127.0.0.1 only\n", stderr);
    return false;
  }
  return true;
}

// The declaration the options describe. Everything but the lease is known
// before the boot counter moves and before a lease is claimed, so a wrong
// option can neither use up an incarnation nor fence the previous process.
Result<ResourceCapability> describe_capability(const Options& options) {
  ResourceCapability capability;
  const auto publisher = parse_string_id<PublisherIdTag>(options.publisher_id);
  if (!publisher) {
    return make_error(ErrorCode::InvalidArgument, "invalid publisher id");
  }
  capability.publisher = *publisher;
  capability.incarnation = PublisherIncarnation{1};
  capability.resource = ResourceId{options.resource};
  // The registry assigns the next generation: only it knows the retained
  // ones, so a restarted publisher continues the sequence without guessing.
  capability.generation = Generation{1};
  if (!parse_capability_state(options.state, capability.state)) {
    return make_error(ErrorCode::InvalidArgument, "invalid capability state");
  }
  if (!parse_isolation_level(options.isolation, capability.max_isolation)) {
    return make_error(ErrorCode::InvalidArgument, "invalid isolation level");
  }
  if (!parse_treatment_mode(options.treatment, capability.max_treatment)) {
    return make_error(ErrorCode::InvalidArgument, "invalid treatment mode");
  }
  capability.supported_rate_bps = options.rate_bps;
  capability.latency_bound_us = options.latency_us;
  capability.jitter_bound_us = options.jitter_us;
  capability.loss_ppm = options.loss_ppm;
  capability.max_priority_rank = options.priority_rank;
  capability.max_burst_bytes = 65536;
  capability.burst_window_us = 1000;
  capability.mtu_bytes = 9000;
  for (const std::string& key : options.predicates) {
    const auto parsed = parse_string_id<CapabilityKeyTag>(key, limits::kMaxPredicateKeyLen);
    if (!parsed) {
      return make_error(ErrorCode::InvalidArgument, "invalid predicate key");
    }
    capability.predicates.push_back(*parsed);
  }
  capability.diversity_domain = DiversityDomain{options.domain};
  const auto valid = validate(capability);
  if (!valid) {
    return valid.error();
  }
  return capability;
}

// Waits between two declarations. The server ends a connection that stays
// silent beyond the idle limit, so a long pause is bridged with pings.
Result<void> wait_between(const TcpSocket& socket, std::uint32_t interval_ms) {
  constexpr std::uint32_t kSlice = static_cast<std::uint32_t>(limits::kMaxConnectionIdleMs / 2);
  while (interval_ms > 0) {
    const std::uint32_t slice = std::min(interval_ms, kSlice);
    std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    interval_ms -= slice;
    if (interval_ms > 0) {
      const auto sent = socket.send_all(encode_frame(MessageType::Ping, {}));
      if (!sent) {
        return sent.error();
      }
      const auto raw = socket.recv_frame();
      if (!raw) {
        return raw.error();
      }
      const auto frame = decode_frame(*raw);
      if (!frame || frame->type != MessageType::Pong) {
        return make_error(ErrorCode::Malformed, "unexpected reply to ping");
      }
    }
  }
  return {};
}

void report(const Options& options, const char* line) {
  if (!options.quiet) {
    std::fputs(line, stdout);
    std::fflush(stdout);
  }
}

int run(const Options& options) {
  const auto described = describe_capability(options);
  if (!described) {
    std::fprintf(stderr, "%s\n", described.error().message().c_str());
    return 1;
  }

  // Establish a strictly newer incarnation before claiming any authority. The
  // counter is durable: it is written and flushed before the lease is
  // requested, so a crash cannot cause an incarnation to be reused.
  auto previous = read_incarnation(options.boot_file);
  if (!previous) {
    std::fprintf(stderr, "boot counter read failed: %s\n", previous.error().message().c_str());
    return 1;
  }
  const std::uint64_t incarnation = *previous + 1;
  const auto persisted = write_incarnation(options.boot_file, incarnation);
  if (!persisted) {
    std::fprintf(stderr, "boot counter write failed: %s\n", persisted.error().message().c_str());
    return 1;
  }

  auto connected = connect_loopback(options.port, options.timeout_ms);
  if (!connected) {
    std::fprintf(stderr, "connect failed: %s\n", connected.error().message().c_str());
    return 1;
  }
  TcpSocket socket = std::move(*connected);

  HelloMessage hello;
  hello.publisher = described->publisher;
  hello.incarnation = PublisherIncarnation{incarnation};
  hello.boot = BootId::generate();
  hello.ttl_ms = options.ttl_ms;
  hello.origin = "qosfabric_publisher/1.0.0";
  const std::vector<std::uint8_t> hello_frame =
      encode_frame(MessageType::Hello, encode_hello(hello));
  if (hello_frame.empty()) {
    std::fputs("hello encoding failed\n", stderr);
    return 1;
  }
  const auto sent = socket.send_all(hello_frame);
  if (!sent) {
    std::fprintf(stderr, "hello send failed: %s\n", sent.error().message().c_str());
    return 1;
  }

  const auto ack_raw = socket.recv_frame();
  if (!ack_raw) {
    std::fprintf(stderr, "hello acknowledgement failed: %s\n", ack_raw.error().message().c_str());
    return 1;
  }
  const auto ack_frame = decode_frame(*ack_raw);
  if (!ack_frame || ack_frame->type != MessageType::HelloAck) {
    std::fputs("unexpected reply to hello\n", stderr);
    return 1;
  }
  const auto ack = decode_hello_ack(ack_frame->body);
  if (!ack) {
    std::fprintf(stderr, "hello acknowledgement malformed: %s\n", ack.error().message().c_str());
    return 1;
  }
  std::printf("HELLO %s incarnation=%llu epoch=%llu status=%s lease=%llu\n",
              options.publisher_id.c_str(), static_cast<unsigned long long>(incarnation),
              static_cast<unsigned long long>(ack->epoch.value()), to_string(ack->status),
              static_cast<unsigned long long>(ack->lease.value()));
  std::fflush(stdout);
  if (ack->status != WireStatus::Ok) {
    std::fprintf(stderr, "lease refused: %s\n", ack->detail.c_str());
    return 2;
  }

  for (std::uint32_t index = 0; index < options.publishes; ++index) {
    ResourceCapability capability = *described;
    capability.epoch = ack->epoch;
    capability.incarnation = PublisherIncarnation{incarnation};
    capability.published_at_ms = system_now_millis();
    capability.expires_at_ms = capability.published_at_ms + options.ttl_ms;
    ByteWriter encoded(limits::kMaxCanonicalRecordBytes);
    canonical_encode(capability, encoded);
    if (!encoded.ok()) {
      std::fputs("capability encoding failed\n", stderr);
      return 1;
    }
    // Body layout: [u8 flags][canonical capability]. Flag bit 0 asks the
    // registry to assign the next generation rather than trusting the sender.
    std::vector<std::uint8_t> body;
    body.reserve(encoded.data().size() + 1);
    body.push_back(0x01);
    body.insert(body.end(), encoded.data().begin(), encoded.data().end());
    const std::vector<std::uint8_t> frame = encode_frame(MessageType::PublishCapability, body);
    if (frame.empty()) {
      std::fputs("frame encoding failed\n", stderr);
      return 1;
    }
    const auto published = socket.send_all(frame);
    if (!published) {
      std::fprintf(stderr, "publish failed: %s\n", published.error().message().c_str());
      return 1;
    }
    const auto reply_raw = socket.recv_frame();
    if (!reply_raw) {
      std::fprintf(stderr, "publish reply failed: %s\n", reply_raw.error().message().c_str());
      return 1;
    }
    const auto reply_frame = decode_frame(*reply_raw);
    if (!reply_frame || reply_frame->type != MessageType::PublishAck) {
      std::fputs("unexpected reply to publish\n", stderr);
      return 1;
    }
    const auto reply = decode_publish_ack(reply_frame->body);
    if (!reply) {
      std::fprintf(stderr, "publish reply malformed: %s\n", reply.error().message().c_str());
      return 1;
    }
    std::printf("PUBLISH %s generation=%llu sequence=%llu status=%s digest=%s\n",
                options.resource.c_str(),
                static_cast<unsigned long long>(reply->generation.value()),
                static_cast<unsigned long long>(reply->sequence.value()),
                to_string(reply->status), reply->digest.hex().c_str());
    std::fflush(stdout);
    if (reply->status != WireStatus::Ok) {
      std::fprintf(stderr, "declaration refused: %s\n", reply->detail.c_str());
      return 2;
    }
    if (options.interval_ms > 0 && index + 1 < options.publishes) {
      const auto waited = wait_between(socket, options.interval_ms);
      if (!waited) {
        std::fprintf(stderr, "connection lost: %s\n", waited.error().message().c_str());
        return 1;
      }
    }
  }

  report(options, "DONE\n");
  const std::vector<std::uint8_t> bye = encode_frame(MessageType::Bye, {});
  (void)socket.send_all(bye);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const auto arguments = qosfabric_tools::utf8_arguments(argc, argv);
  if (!arguments) {
    std::fputs("the command line is not valid text\n", stderr);
    return 1;
  }
  Options options;
  if (!parse_options(*arguments, options)) {
    return 1;
  }
  return qosfabric_tools::finish_output(run(options));
}
