/*
 * Copyright 2025 Aethernet Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#ifndef AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_H_
#define AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_H_

#include "aether/config.h"

#if AE_SUPPORT_UDP

#  if defined(__linux__) || defined(__unix__) || defined(__APPLE__) || \
      defined(__FreeBSD__) || defined(ESP_PLATFORM) || defined(_WIN32)

#    define SYSTEM_SOCKET_UDP_TRANSPORT_ENABLED 1

#    include <functional>
#    include <mutex>
#    include <optional>
#    include <type_traits>

#    include "aether/ae_context.h"
#    include "aether/events/events.h"

#    include "aether/poller/poller.h"
#    include "aether/stream_api/istream.h"
#    include "aether/transport/packet_queue_manager.h"
#    include "aether/transport/packet_send_action.h"
#    include "aether/transport/system_sockets/sockets/isocket.h"
#    include "aether/transport/transport_tele.h"
#    include "aether/write_action/failed_write_action.h"

namespace ae {
namespace upd_internal {
template <typename Socket, typename = void>
struct ConcurrentSendTraits {
  using Handle = std::nullptr_t;
  static constexpr bool kEnabled = false;
};

template <typename Socket>
struct ConcurrentSendTraits<
    Socket, std::void_t<typename Socket::ConcurrentSendHandle>> {
  using Handle = typename Socket::ConcurrentSendHandle;
  static constexpr bool kEnabled = true;
};

template <typename Socket>
class SendAction final : public PacketSendAction {
 public:
  static constexpr bool kConcurrentSends =
      ConcurrentSendTraits<Socket>::kEnabled;
  SendAction(AeContext const& ae_context, Socket& socket,
             DataBuffer&& data_buffer)
      : PacketSendAction{ae_context},
        ae_context_{ae_context},
        socket_{&socket},
        data_{std::move(data_buffer)} {}

  AE_CLASS_MOVE_ONLY(SendAction)

  void Send() override {
    reenqueue_ = false;
    auto res = std::invoke([&]() {
      if constexpr (kConcurrentSends) {
        return socket_->SendConcurrent(Span{data_.data(), data_.size()},
                                       concurrent_send_);
      } else {
        return socket_->Send(Span{data_.data(), data_.size()});
      }
    });
    if (!res) {
      AETHER_TELED_ERROR("Data has not been written");
      SetStatus(WriteAction::Status::kFail);
      return;
    }
    AETHER_TELED_DEBUG("Data has been written size {}", *res);
    if (*res == 0) {
      // Concurrent operations wake the queue from their IOCP completion. A
      // full socket slot pool is also released by that same notification.
      reenqueue_ = !kConcurrentSends;
      // Not sent yet
      return;
    }
    if (*res != data_.size()) {
      AETHER_TELED_ERROR("Send error, sent size isn't same as packet size");
      SetStatus(WriteAction::Status::kFail);
      return;
    }
    SetStatus(WriteAction::Status::kSuccess);
  }

  void Stop() noexcept override {
    is_done_ = true;
    terminal_.reset();
    WriteAction::SetStatus(WriteAction::Status::kStop);
  }

  void TryEmitDeferredTerminal() noexcept override {
    if (terminal_) {
      auto const status = *terminal_;
      terminal_.reset();
      WriteAction::SetStatus(status);
    }
  }

  bool is_done() const override { return is_done_; }
  bool re_enqueue() const override { return reenqueue_; }
  bool is_in_progress() const {
    if constexpr (kConcurrentSends) {
      return concurrent_send_ != nullptr && !is_done_;
    } else {
      return false;
    }
  }

 protected:
  void SetStatus(WriteAction::Status status) noexcept override {
    is_done_ = true;
    // PacketQueueManager publishes this status after releasing its lock.
    terminal_ = status;
  }

 private:
  AeContext ae_context_;
  Socket* socket_;
  DataBuffer data_;
  bool reenqueue_ = false;
  bool is_done_ = false;
  typename ConcurrentSendTraits<Socket>::Handle concurrent_send_{};
  std::optional<WriteAction::Status> terminal_;
};

class UdpBase : public ByteIStream {
 public:
  UdpBase(AeContext const& ae_context, AddressPort endpoint);

  StreamUpdateEvent const& stream_update_event() override;
  StreamInfo stream_info() const override;
  OutDataEvent const& out_data_event() override;
  void Restream() override;

 protected:
  void OnConnected(ISocket::ConnectionState connection_state);
  void OnRecvData(Span<std::uint8_t> data);
  void OnSocketError();
  virtual void Disconnect() = 0;
  FailedWriteAction& FailedWrite();

  AeContext ae_context_;
  AddressPort endpoint_;

  std::mutex buffer_mutex_;
  StreamInfo stream_info_;
  OutDataEvent out_data_event_;
  StreamUpdateEvent stream_update_event_;
  std::vector<DataBuffer> read_buffers_;
  std::atomic_bool read_event_{false};
  TaskSubscription read_event_sub_;
  TaskSubscription conn_state_sub_;
  std::optional<FailedWriteAction> failed_write_;
};

}  // namespace upd_internal

template <typename Socket, std::size_t QueueSize>
class UdpTransport final : public upd_internal::UdpBase {
 public:
  using SendAction = upd_internal::SendAction<Socket>;

  UdpTransport(AeContext const& ae_context, Ptr<IPoller> const& poller,
               AddressPort endpoint)
      : upd_internal::UdpBase{ae_context, std::move(endpoint)},
        socket_{poller},
        send_queue_manager_{ae_context} {
    // Make connection
    AETHER_TELE_INFO(kUdpTransportConnect, "Udp connect to endpoint {}",
                     endpoint_);

    socket_.RecvData(MethodPtr<&UdpTransport::OnRecvData>{this})
        .ReadyToWrite(MethodPtr<&UdpTransport::OnReadyToWrite>{this})
        .Error(MethodPtr<&UdpTransport::OnSocketError>{this})
        .Connect(endpoint_, MethodPtr<&UdpTransport::OnConnected>{this});
  }

  UdpTransport(AeContext const& ae_context, AddressPort endpoint,
               Socket&& socket)
      : upd_internal::UdpBase{ae_context, std::move(endpoint)},
        socket_{std::move(socket)},
        send_queue_manager_{ae_context} {
    ConnectSocket();
  }

 private:
  void ConnectSocket() {
    // Make connection
    AETHER_TELE_INFO(kUdpTransportConnect, "Udp connect to endpoint {}",
                     endpoint_);

    socket_.RecvData(MethodPtr<&UdpTransport::OnRecvData>{this})
        .ReadyToWrite(MethodPtr<&UdpTransport::OnReadyToWrite>{this})
        .Error(MethodPtr<&UdpTransport::OnSocketError>{this})
        .Connect(endpoint_, MethodPtr<&UdpTransport::OnConnected>{this});
  }

 public:
  ~UdpTransport() override {
    stream_info_.link_state = LinkState::kUnlinked;
    Disconnect();
  }

  WriteAction& Write(DataBuffer&& in_data) override {
    // This is the final packet, including all API framing and encryption.
    if (in_data.empty() || in_data.size() > stream_info_.max_element_size) {
      return FailedWrite();
    }
    AETHER_TELE_DEBUG(kUdpTransportSend, "Socket {} send data size:{}",
                      endpoint_, in_data.size());
    auto* send_action =
        send_queue_manager_.AddPacket(ae_context_, socket_, std::move(in_data));
    if (send_action == nullptr) {
      AETHER_TELED_ERROR("Queue manager is full");
      return FailedWrite();
    }

    send_action_error_subs_ +=
        send_action->status_event().Subscribe([this](auto status) {
          if (status == WriteAction::Status::kFail) {
            DeferSendErrorDisconnect();
          }
        });

    return *send_action;
  }

 protected:
  void OnReadyToWrite() { send_queue_manager_.RequestSend(); }

  void DeferSendErrorDisconnect() {
    ae_context_.scheduler().Task(defer_task_sub_, [&]() noexcept {
      AETHER_TELED_ERROR("Send error, disconnect!");
      stream_info_.link_state = LinkState::kLinkError;
      Disconnect();
    });
  }

  void Disconnect() override {
    AETHER_TELE_INFO(kUdpTransportDisconnect, "Disconnect from {}", endpoint_);
    stream_info_.is_writable = false;
    socket_.Disconnect();
    stream_update_event_.Emit();
  }

 private:
  Socket socket_;
  PacketQueueManager<SendAction, QueueSize> send_queue_manager_;
  MultiSubscription send_action_error_subs_;
  TaskSubscription defer_task_sub_;
};
}  // namespace ae

#  endif
#endif

#endif  // AETHER_TRANSPORT_SYSTEM_SOCKETS_UDP_UDP_H_
