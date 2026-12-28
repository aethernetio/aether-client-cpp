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
    if (timeout <= Duration::zero()) return Complete(false);
    deadline_ = context_.scheduler().DelayedTask([this]() { Complete(false); },
                                                timeout);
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
    if (it == servers.end()) return Complete(false);
    auto server = it->second.server.Load();
    if (!server || !TrustedServer(*server, id, endpoint)) return Complete(false);
  }
  auto& manager = client_->server_connection_manager();
  for (auto const& [id, endpoint] : trusted_) {
    auto& probe = probes_[id];
    probe.connection = manager.CreateConnection(servers.at(id).server.Load());
    if (!probe.connection) return Complete(false);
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
  if (info.link_state == LinkState::kLinkError) return Complete(false);
  if (!info.is_writable) return;
  auto channel = connection.server_connection().current_channel();
  if (!channel) return Complete(false);
  auto endpoint = channel->endpoint();
  if (!endpoint || !Matches(trusted_.at(id), *endpoint)) return Complete(false);
  if (probe.requested) return;
  probe.requested = true;
  probe.response = connection.client_safe_api().by_uid().reply_event().Subscribe(
      [this, id](Uid target, ServerApiByUidClient::Reply const& reply) {
        auto const* parent = std::get_if<ServerApiByUidClient::Parent>(&reply);
        if (completed_ || !parent) return;
        if (target != uid_ || parent->uid != parent_) return Complete(false);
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
  probe.write = write.status_event().Subscribe([this](WriteAction::Status status) {
    if (status != WriteAction::Status::kSuccess) Complete(false);
  });
}

void WorkParentCheck::Complete(bool accepted) {
  if (completed_) return;
  completed_ = true;
  deadline_.Reset();
  completion_ = context_.scheduler().Task([this, accepted]() {
    probes_.clear();
    result_event_.Emit(accepted);
    Finish();
  });
}
}  // namespace ae
