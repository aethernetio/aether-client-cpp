#include "aether/connection_manager/work_parent_check.h"

#include <algorithm>
#include <array>
#include <set>
#include <utility>

#include "aether/client.h"
#include "aether/server.h"
#include "aether/server_connections/client_server_connection.h"

namespace ae {
namespace {
constexpr std::array<ServerId, 3> kRequiredWorks{20, 21, 24};

bool ValidMap(std::map<ServerId, Endpoint> const& trusted) {
  if (trusted.size() != kRequiredWorks.size()) return false;
  std::set<Endpoint> unique;
  for (auto id : kRequiredWorks) {
    auto it = trusted.find(id);
    if (it == trusted.end()) return false;
    auto const& endpoint = it->second;
    if (endpoint.protocol != Protocol::kWebSocketSecure || !endpoint.port ||
        !unique.insert(endpoint).second) {
      return false;
    }
  }
  return true;
}

bool Matches(Endpoint const& expected, Endpoint const& actual) {
  return actual.protocol == expected.protocol && actual.port == expected.port &&
         actual.address == expected.address;
}

bool TrustedServer(Server const& server, ServerId id, Endpoint const& expected) {
  if (server.server_id != id || server.channels.empty()) return false;
  auto const matches = std::count_if(
      server.endpoints.begin(), server.endpoints.end(),
      [&](auto const& endpoint) { return Matches(expected, endpoint); });
  if (matches != 1) return false;
  for (auto const& channel : server.channels) {
    auto loaded = channel.Load();
    if (!loaded) return false;
    auto endpoint = loaded->endpoint();
    if (!endpoint || !Matches(expected, *endpoint)) return false;
  }
  return true;
}
}  // namespace

WorkParentCheck::WorkParentCheck(AeContext const& context, ObjPtr<Client> client,
                                 Uid expected_uid, Uid expected_parent_uid,
                                 std::map<ServerId, Endpoint> const& trusted,
                                 Duration timeout)
    : Action{context},
      context_{context},
      client_{std::move(client)},
      uid_{expected_uid},
      parent_{expected_parent_uid},
      trusted_{trusted},
      result_event_{context} {
  start_ = context_.scheduler().Task([this, timeout]() {
    started_ = std::chrono::steady_clock::now();
    for (auto id : kRequiredWorks) diagnostics_.try_emplace(id);
    if (timeout <= Duration::zero()) return Complete(false);
    deadline_ = context_.scheduler().DelayedTask([this]() {
      timed_out_ = true;
      Complete(false);
    }, timeout);
    Start();
  });
}

void WorkParentCheck::Start() {
  if (!client_ || uid_.empty() || parent_.empty() || client_->uid() != uid_ ||
      client_->parent_uid() != parent_ || !ValidMap(trusted_)) {
    return Complete(false);
  }
  auto cloud = client_->cloud().Load();
  if (!cloud || cloud->servers().size() != kRequiredWorks.size()) {
    return Complete(false);
  }
  auto const& servers = cloud->servers();
  for (auto const& [id, endpoint] : trusted_) {
    auto it = servers.find(id);
    if (it == servers.end()) {
      Record(id, Stage::kDescriptorRejected);
      return Complete(false);
    }
    auto server = it->second.server.Load();
    if (!server || !TrustedServer(*server, id, endpoint)) {
      Record(id, Stage::kDescriptorRejected);
      return Complete(false);
    }
  }
  auto& manager = client_->server_connection_manager();
  for (auto const& [id, endpoint] : trusted_) {
    auto& probe = probes_[id];
    Record(id, Stage::kConnecting);
    probe.connection = manager.CreateConnection(servers.at(id).server.Load());
    if (!probe.connection) {
      Record(id, Stage::kLinkFailed);
      return Complete(false);
    }
    probe.stream = probe.connection->stream_update_event().Subscribe(
        [this, id]() { OnStream(id); });
  }
  for (auto id : kRequiredWorks) OnStream(id);
}

void WorkParentCheck::OnStream(ServerId id) {
  if (completed_) return;
  auto& probe = probes_.at(id);
  auto& connection = *probe.connection;
  auto info = connection.stream_info();
  if (info.link_state == LinkState::kLinkError) {
    Record(id, Stage::kLinkFailed);
    return Complete(false);
  }
  if (!info.is_writable) return;
  auto channel = connection.server_connection().current_channel();
  auto endpoint = channel ? channel->endpoint() : std::nullopt;
  if (!endpoint || !Matches(trusted_.at(id), *endpoint)) {
    Record(id, Stage::kChannelRejected);
    return Complete(false);
  }
  if (probe.requested) return;
  probe.requested = true;
  Record(id, Stage::kWriting);
  probe.response = connection.client_safe_api().by_uid().reply_event().Subscribe(
      [this, id](Uid target, ServerApiByUidClient::Reply const& reply) {
        auto const* parent = std::get_if<ServerApiByUidClient::Parent>(&reply);
        if (completed_ || !parent) return;
        if (target != uid_ || parent->uid != parent_) {
          Record(id, target != uid_ ? Stage::kWrongSubject : Stage::kWrongParent);
          return Complete(false);
        }
        Record(id, Stage::kConfirmed);
        probes_.at(id).confirmed = true;
        if (std::all_of(probes_.begin(), probes_.end(), [](auto const& entry) {
              return entry.second.confirmed;
            })) {
          Complete(true);
        }
      });
  auto& write = connection.AuthorizedApiCall(
      [uid = uid_](ApiContext<AuthorizedApi>& api) {
        api->Client(uid, SubApi<ServerApiByUid>{
                             [](auto& target) { target->GetParent(); }});
      });
  if (completed_) return;
  probe.write = write.status_event().Subscribe([this, id](WriteAction::Status status) {
    if (completed_) return;
    if (status != WriteAction::Status::kSuccess) {
      Record(id, Stage::kWriteFailed);
      return Complete(false);
    }
    if (!probes_.at(id).confirmed) Record(id, Stage::kAwaitingParent);
  });
}

char const* WorkParentCheck::StageName(Stage stage) noexcept {
  switch (stage) {
    case Stage::kPending: return "PENDING";
    case Stage::kDescriptorRejected: return "DESCRIPTOR_REJECTED";
    case Stage::kConnecting: return "CONNECTING";
    case Stage::kLinkFailed: return "LINK_FAILED";
    case Stage::kChannelRejected: return "CHANNEL_REJECTED";
    case Stage::kWriting: return "WRITING";
    case Stage::kWriteFailed: return "WRITE_FAILED";
    case Stage::kAwaitingParent: return "AWAITING_PARENT";
    case Stage::kWrongSubject: return "WRONG_SUBJECT";
    case Stage::kWrongParent: return "WRONG_PARENT";
    case Stage::kConfirmed: return "CONFIRMED";
  }
  return "UNKNOWN";
}

void WorkParentCheck::Record(ServerId id, Stage stage) {
  auto& diagnostic = diagnostics_.at(id);
  diagnostic.stage = stage;
  diagnostic.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started_).count();
}

void WorkParentCheck::Complete(bool accepted) {
  if (completed_) return;
  completed_ = true;
  deadline_.Reset();
  for (auto const& [id, probe] : probes_) {
    if (!probe.connection) continue;
    auto const& stats = probe.connection->server_connection().transport_statistics();
    auto it = stats.find(trusted_.at(id));
    if (it != stats.end()) {
      diagnostics_.at(id).received_packets = it->second.received_messages;
    }
  }
  completion_ = context_.scheduler().Task([this, accepted]() {
    // The connection manager caches weak references. Let the normal cloud
    // take ownership while the verified connections are still alive.
    if (accepted) {
#if defined(AE_WSS_ONLY) && AE_WSS_ONLY
      // A service can receive its first Pong well after the default 5 s.
      // Keep the response and presence windows consistent for this profile.
      constexpr Duration service_timeout{std::chrono::seconds{20}};
      auto policy = client_->connectivity_policy().Load();
      policy->SetOfflineDetectionTimeout(
          std::max(policy->offline_detection_timeout(), service_timeout));
      for (auto& [id, probe] : probes_) {
        probe.connection->verified_service_ping_timeout_ = service_timeout;
      }
#endif
      client_->cloud_connection();
    }
    probes_.clear();
    result_event_.Emit(accepted);
    Finish();
  });
}
}  // namespace ae
