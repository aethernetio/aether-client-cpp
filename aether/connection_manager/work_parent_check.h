#ifndef AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_
#define AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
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
  enum class Stage {
    kPending,
    kDescriptorRejected,
    kConnecting,
    kLinkFailed,
    kChannelRejected,
    kWriting,
    kWriteFailed,
    kAwaitingParent,
    kWrongSubject,
    kWrongParent,
    kConfirmed,
  };
  struct Diagnostic {
    Stage stage{Stage::kPending};
    std::int64_t elapsed_ms{};
    std::size_t received_packets{};
  };
  WorkParentCheck(AeContext const& context, ObjPtr<Client> client,
                  Uid expected_uid, Uid expected_parent_uid,
                  std::map<ServerId, Endpoint> const& trusted,
                  Duration timeout = std::chrono::seconds{20});
  ResultEvent const& result_event() const { return result_event_; }
  // Last observed stage per SID. A deadline leaves each stage intact.
  std::map<ServerId, Diagnostic> const& diagnostics() const {
    return diagnostics_;
  }
  bool timed_out() const { return timed_out_; }
  static char const* StageName(Stage stage) noexcept;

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
  void Record(ServerId id, Stage stage);
  void Complete(bool accepted);

  AeContext context_;
  ObjPtr<Client> client_;
  Uid uid_;
  Uid parent_;
  std::map<ServerId, Endpoint> trusted_;
  std::map<ServerId, Probe> probes_;
  std::map<ServerId, Diagnostic> diagnostics_;
  std::chrono::steady_clock::time_point started_;
  ResultEvent result_event_;
  TaskSubscription start_;
  TaskSubscription deadline_;
  TaskSubscription completion_;
  bool completed_{};
  bool timed_out_{};
};
}  // namespace ae
#endif  // AETHER_CONNECTION_MANAGER_WORK_PARENT_CHECK_H_
