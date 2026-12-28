#ifndef AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_
#define AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_

#include <chrono>
#include <map>
#include <memory>

#include "aether/actions/action.h"
#include "aether/ae_context.h"
#include "aether/clock.h"
#include "aether/types/server_id.h"
#include "aether/types/address.h"
#include "aether/types/uid.h"
#include "aether-objects/obj/obj_ptr.h"

namespace ae {
class Client;
class ClientServerConnection;

// Check an existing profile against the three independently trusted WORK
// endpoints. Keep the action and subscription alive until result_event().
class WorkParentCheck final : public Action {
 public:
  using ResultEvent = Event<void(bool)>;
  WorkParentCheck(AeContext const& context, ObjPtr<Client> client,
                  Uid expected_uid, Uid expected_parent_uid,
                  std::map<ServerId, Endpoint> const& trusted,
                  Duration timeout = std::chrono::seconds{20});
  ResultEvent const& result_event() const { return result_event_; }

 private:
  struct Probe {
    std::shared_ptr<ClientServerConnection> connection;
    Subscription stream;
    Subscription response;
    Subscription write;
    bool requested{};
    bool confirmed{};
  };

  void Start();
  void OnStream(ServerId id);
  void Complete(bool accepted);

  AeContext context_;
  ObjPtr<Client> client_;
  Uid uid_;
  Uid parent_;
  std::map<ServerId, Endpoint> trusted_;
  std::map<ServerId, Probe> probes_;
  ResultEvent result_event_;
  TaskSubscription start_;
  TaskSubscription deadline_;
  TaskSubscription completion_;
  bool completed_{};
};
}  // namespace ae
#endif  // AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_
