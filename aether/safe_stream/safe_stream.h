/*
 * Copyright 2024 Aethernet Inc.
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

#ifndef AETHER_STREAM_API_SAFE_STREAM_H_
#define AETHER_STREAM_API_SAFE_STREAM_H_

#include <algorithm>
#include <deque>

#include "aether/actions/action_context.h"
#include "aether/common.h"
#include "aether/config.h"
#include "aether/write_action/failed_write_action.h"

#include "aether/safe_stream/details/safe_stream_api.h"
#include "aether/safe_stream/details/safe_stream_data_message.h"
#include "aether/safe_stream/details/safe_stream_recv_action.h"
#include "aether/safe_stream/details/safe_stream_send_action.h"
#include "aether/safe_stream/safe_stream_config.h"
#include "aether/stream_api/api_call_adapter.h"

#include "aether/stream_api/istream.h"
#include "aether/types/packed_size.h"

#include "aether/tele.h"

namespace ae {
class SafeStream final : public ByteStream,
                         public ISafeStreamSendActionDelegate,
                         public SafeStreamRecvActionDelegate {
  using Api = SafeStreamApi;
  using IndexType = CircularBuffer::index_type;
  using IndexRangeType = RingIndexRange<IndexType>;

  class SSWriteAction final : public WriteAction {
   public:
    explicit SSWriteAction(EventContext auto const& context,
                           IndexRangeType index_range, SafeStream& stream)
        : WriteAction{context}, stream_{&stream}, index_range_{index_range} {}

    // TODO: add tests for stop
    void Stop() noexcept override { stream_->StopWrite(index_range_); }

    void Acknowledge() noexcept { SetStatus(Status::kSuccess); }
    void Rejected() noexcept { SetStatus(Status::kFail); }
    void Stopped() noexcept { SetStatus(Status::kStop); }

   private:
    SafeStream* stream_;
    IndexRangeType index_range_;
  };

  class SafeStreamApiServer : public Api {
   public:
    explicit SafeStreamApiServer(SafeStream& self) : self_{&self} {}
    // Api impl methods
    void Ack(SafeStreamOffset index) override {
      self_->sender_.Acknowledge(index);
    }
    void RequestRepeat(SafeStreamOffset index) override {
      self_->sender_.RequestRepeat(index);
    }
    void SendReset(SafeStreamOffset begin_offset,
                   SafeStreamWireDelta delta_offset, std::uint8_t repeat_count,
                   DataBuffer data) override {
      self_->receiver_.PushData(
          begin_offset,
          SafeStreamDataMessage{
              .reset = true,
              .repeat_count = repeat_count,
              .delta_offset = static_cast<SafeStreamOffset>(delta_offset),
              .data = std::move(data)});
    }
    void Send(SafeStreamOffset begin_offset, SafeStreamWireDelta delta_offset,
              std::uint8_t repeat_count, DataBuffer data) override {
      self_->receiver_.PushData(
          begin_offset,
          SafeStreamDataMessage{
              .reset = false,
              .repeat_count = repeat_count,
              .delta_offset = static_cast<SafeStreamOffset>(delta_offset),
              .data = std::move(data)});
    }

   private:
    SafeStream* self_;
  };

  class SafeStreamApiClient : public Api {
   public:
    // Api impl methods
    void Ack(SafeStreamOffset index) override {
      ClientMethod<&Api::Ack>(index);
    }
    void RequestRepeat(SafeStreamOffset index) override {
      ClientMethod<&Api::RequestRepeat>(index);
    }
    void SendReset(SafeStreamOffset begin_offset,
                   SafeStreamWireDelta delta_offset, std::uint8_t repeat_count,
                   DataBuffer data) override {
      ClientMethod<&Api::SendReset>(begin_offset, delta_offset, repeat_count,
                                    data);
    }
    void Send(SafeStreamOffset begin_offset, SafeStreamWireDelta delta_offset,
              std::uint8_t repeat_count, DataBuffer data) override {
      ClientMethod<&Api::Send>(begin_offset, delta_offset, repeat_count, data);
    }
  };

 public:
  SafeStream(AeContext const& ae_context, SafeStreamConfig config);
  ~SafeStream() override;

  AE_CLASS_NO_COPY_MOVE(SafeStream);

  WriteAction& Write(DataBuffer&& data) override {  // NOLINT(*param-not-moved)
    if (config_.max_pending_writes != 0 &&
        (sswas_.size() >= config_.max_pending_writes ||
         data.size() > config_.max_packet_size)) {
      return RejectWrite();
    }
    auto res = sender_.SendData(std::span{data});
    if (!res) {
      return RejectWrite();
    }
    // TODO: make without allocation
    auto& ref = sswas_.emplace_back(std::make_pair(
        res.value().right,
        std::make_unique<SSWriteAction>(ae_context_, res.value(), *this)));
    if (!HasWriteCredit()) {
      ScheduleCreditUpdate();
    }
    return *ref.second;
  }

  StreamInfo stream_info() const override {
    auto info = stream_info_;
    if (config_.wait_for_writable_transport) {
      info.is_writable = out_ != nullptr && out_->stream_info().is_writable;
    }
    info.is_writable = info.is_writable && HasWriteCredit();
    return info;
  }

  std::optional<std::size_t> receive_session_offset() const {
    return receiver_.receive_session_offset();
  }

  void LinkOut(OutStream& out) override {
    out_ = &out;
    update_sub_ = out_->stream_update_event().Subscribe(
        MethodPtr<&SafeStream::OnStreamUpdate>{this});
    out_data_sub_ = out_->out_data_event().Subscribe(
        MethodPtr<&SafeStream::OnOutData>{this});

    OnStreamUpdate();
  }

  // Implement ISafeStreamSendActionDelegate
  bool CanPushData() const override {
    return !config_.wait_for_writable_transport ||
           (out_ != nullptr && out_->stream_info().is_writable);
  }

  WriteAction& PushData(SafeStreamOffset begin_offset,
                        SafeStreamDataMessage&& data_message)
      override {  // NOLINT (*param-not-moved)
    assert(out_);
    auto api_adapter = ApiCallAdapter{api_client_, *out_};
    if (data_message.reset) {
      api_adapter->SendReset(begin_offset, data_message.delta_offset,
                             data_message.repeat_count,
                             std::move(data_message.data));
    } else {
      api_adapter->Send(begin_offset, data_message.delta_offset,
                        data_message.repeat_count,
                        std::move(data_message.data));
    }

    // cppcheck reports false positive
    // cppcheck-suppress returnReference
    return api_adapter.Flush();
  }

  // Implement ISafeStreamRecvActionDelegate
  void SendAck(SafeStreamOffset index) override {
    assert(out_);
    auto api_adapter = ApiCallAdapter{api_client_, *out_};
    api_adapter->Ack(index);
    api_adapter.Flush();
  }

  void SendRepeatRequest(SafeStreamOffset index) override {
    assert(out_);
    auto api_adapter = ApiCallAdapter{api_client_, *out_};
    api_adapter->RequestRepeat(index);
    api_adapter.Flush();
  }

  void ReceiveData(DataBuffer& data) override { WriteOut(data); }

  void StopWrite(IndexRangeType index_range) { sender_.Stop(index_range); }

 private:
  WriteAction& RejectWrite() {
    if (!failed_write_ || failed_write_->is_finished()) {
      failed_write_.emplace(ae_context_);
    }
    return *failed_write_;
  }

  bool HasWriteCredit() const {
    return config_.max_pending_writes == 0 ||
           (sswas_.size() < config_.max_pending_writes &&
            config_.max_packet_size <
                config_.buffer_capacity - sender_.buffered_bytes());
  }

  void ScheduleCreditUpdate() {
    ae_context_.scheduler().TaskIfAbsent(credit_update_,
                                        [this] { stream_update_event_.Emit(); });
  }

  void WriteOut(DataBuffer const& data) { out_data_event_.Emit(data); }
  void OnStreamUpdate() {
    AETHER_TELED_DEBUG("Safe stream update");
    static constexpr std::size_t kSendOverhead =
        1 + sizeof(SafeStreamOffset) + SafeStreamWireDelta::kMaxWireBytes + 1 +
        PackedSize::kMaxWireBytes;

    auto out_info = out_->stream_info();
    stream_info_.link_state = out_info.link_state;
    stream_info_.is_writable = out_info.is_writable;
    stream_info_.is_reliable =
        true;  // safe stream here to make stream reliable
    stream_info_.rec_element_size = config_.max_pending_writes != 0
                                        ? config_.max_packet_size
                                        : out_info.rec_element_size;
    stream_info_.max_element_size = config_.max_packet_size;

    auto const wire_size =
        std::min(out_info.rec_element_size, out_info.max_element_size);
    sender_.SetMaxPayload(out_info.is_writable && wire_size > kSendOverhead
                              ? wire_size - kSendOverhead
                              : 0);

    stream_update_event_.Emit();
  }

  void OnOutData(DataBuffer const& data) {
    AETHER_TELED_DEBUG("Received data {}", data);
    auto api_parser = ApiParser{protocol_context_, data};
    api_parser.Parse(api_server_);
  }

  void WriteAcknowledged(IndexType buffer_begin, IndexType ack_index) override {
    bool const notify = config_.max_pending_writes != 0 &&
        (sswas_.size() == config_.max_pending_writes ||
         sender_.buffered_bytes() + Distance(buffer_begin, ack_index) + 1 >=
             config_.buffer_capacity - config_.max_packet_size);
    // Applications append writes in byte order. Cumulative ACKs complete
    // a prefix, so the cost depends on writes released, not all in flight.
    CompleteWrites(buffer_begin, ack_index, &SSWriteAction::Acknowledge);
    if (notify && HasWriteCredit()) {
      ScheduleCreditUpdate();
    }
  }

  void WriteStopped(IndexType buffer_begin, IndexType stop_index) override {
    CompleteWrites(buffer_begin, stop_index, &SSWriteAction::Stopped);
    ScheduleCreditUpdate();
  }

  void WriteFailed(IndexType buffer_begin, IndexType failed_index) override {
    CompleteWrites(buffer_begin, failed_index, &SSWriteAction::Rejected);
    ScheduleCreditUpdate();
  }

  IndexType FailureBoundary(IndexType begin,
                            IndexType last_sent) const override {
    auto const write =
        std::find_if(sswas_.begin(), sswas_.end(), [&](auto const& item) {
          return Distance(begin, item.first) >= Distance(begin, last_sent);
        });
    return write == sswas_.end() ? last_sent : write->first;
  }

  void CompleteWrites(IndexType begin, IndexType through,
                      void (SSWriteAction::*complete)() noexcept) {
    while (!sswas_.empty() &&
           IndexComparable{sswas_.front().first, begin} <= through) {
      auto write = std::move(sswas_.front().second);
      sswas_.pop_front();
      ((*write).*complete)();
    }
  }

  AeContext ae_context_;
  SafeStreamConfig config_;
  ProtocolContext protocol_context_;
  SafeStreamApiServer api_server_;
  SafeStreamApiClient api_client_;
  SafeStreamSendAction sender_;
  SafeStreamRecvAction receiver_;

  std::optional<FailedWriteAction> failed_write_;
  std::deque<std::pair<IndexType, std::unique_ptr<SSWriteAction>>> sswas_;
  TaskSubscription credit_update_;

  StreamInfo stream_info_;
};
}  // namespace ae

#endif  // AETHER_STREAM_API_SAFE_STREAM_H_
