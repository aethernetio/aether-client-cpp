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

#ifndef AETHER_SAFE_STREAM_DETAILS_SAFE_STREAM_SEND_ACTION_H_
#define AETHER_SAFE_STREAM_DETAILS_SAFE_STREAM_SEND_ACTION_H_

#include <cstdlib>
#include <optional>

#include "aether/ae_context.h"
#include "aether/common.h"
#include "aether/config.h"
#include "aether/events/events.h"
#include "aether/safe_stream/details/circular_buffer.h"
#include "aether/safe_stream/details/safe_stream_data_message.h"
#include "aether/safe_stream/details/sending_chunk_list.h"
#include "aether/safe_stream/safe_stream_config.h"
#include "aether/types/statistic_counter.h"
#include "aether/write_action/write_action.h"

#include "aether/tele.h"

namespace ae {

namespace safe_stream_send_action_internal {
inline std::size_t RandomOffset() {
  // set seed once
  static bool const seed =
      (std::srand(static_cast<unsigned int>(time(nullptr))), true);
  (void)seed;
  return static_cast<std::size_t>(std::rand());
}
}  // namespace safe_stream_send_action_internal

class ISafeStreamSendActionDelegate {
 public:
  using IndexType = CircularBuffer::index_type;

  virtual ~ISafeStreamSendActionDelegate() = default;
  virtual bool CanPushData() const { return true; }
  virtual WriteAction& PushData(SafeStreamOffset index,
                                SafeStreamDataMessage&& data_message) = 0;
  virtual void WriteAcknowledged(IndexType buffer_begin,
                                 IndexType ack_index) = 0;
  virtual void WriteStopped(IndexType buffer_begin, IndexType stop_index) = 0;
  virtual void WriteFailed(IndexType buffer_begin, IndexType failed_index) = 0;
  virtual IndexType FailureBoundary(IndexType, IndexType last_sent) const {
    return last_sent;
  }
};

class SafeStreamSendAction {
 public:
  using ResponseStatistics =
      StatisticsCounter<Duration, AE_STATISTICS_SAFE_STREAM_WINDOW_SIZE>;

  using CircularBufferImpl = CircularBuffer;
  using IndexType = CircularBufferImpl::index_type;
  using IndexRangeType = RingIndexRange<IndexType>;
  using SendingChunkListImpl = SendingChunkList<IndexType>;

  SafeStreamSendAction(AeContext const& ae_context,
                       ISafeStreamSendActionDelegate& delegate,
                       SafeStreamConfig const& config)
      : ae_context_{ae_context},
        delegate_{&delegate},
        max_repeat_count_{config.max_repeat_count},
        preserve_on_retry_limit_{config.preserve_on_retry_limit},
        window_size_{config.window_size},
        minimum_ack_timeout_{config.minimum_ack_timeout},
        sending_buffer_{
            config.CheckedBufferCapacity(),
            IndexType{safe_stream_send_action_internal::RandomOffset()}},
        sending_chunks_{sending_buffer_.begin()},
        last_sent_{sending_buffer_.begin()} {
    // set first response timeout
    response_statistics_.Add(config.wait_ack_timeout);
  }

  AE_CLASS_NO_COPY_MOVE(SafeStreamSendAction)

  std::size_t buffered_bytes() const { return sending_buffer_.size(); }

  Result<IndexRangeType, int> SendData(std::span<std::uint8_t const> data) {
    AETHER_TELED_DEBUG("Send data size {}", data.size());
    auto res = sending_buffer_.Push(data);
    if (!res) {
      AETHER_TELED_ERROR("Got circular buffer error {}", res.error());
      return Error{1};
    }
    EnqueueSend();
    return Ok{std::move(res).value()};
  }

  /**
   * \brief Stop sending data in range.
   */
  void Stop(IndexRangeType range) {
    // Stop only chunks what are still not sending
    auto* sc = sending_chunks_.Select(range);
    if (sc != nullptr) {
      return;
    }
    AETHER_TELED_DEBUG("Stop range {}-{}", range.left, range.right);
    delegate_->WriteStopped(sending_buffer_.begin(), range.right);
    sending_buffer_.EraseFrom(range.left);
  }

  bool Acknowledge(SafeStreamOffset confirm_offset) {
    if (confirm_offset >= kSafeStreamIndexPeriod) {
      return false;
    }
    auto confirm_index = IndexType(confirm_offset);
    AETHER_TELED_DEBUG("Receive ack for offset {} index {}", confirm_offset,
                       confirm_index);
    // if not in a current range, ignore
    if (!IndexRangeType{sending_buffer_.begin(), sending_buffer_.end()}.InRange(
            confirm_index, sending_buffer_.begin())) {
      AETHER_TELED_DEBUG("Ack is not in a current range");
      return false;
    }
    // receiving an ack means the other side synced its state
    init_state_ = false;

    if (!sending_chunks_.empty()) {
      auto response_duration = std::chrono::duration_cast<Duration>(
          ae_context_.scheduler().CurrentTime() -
          sending_chunks_.front().send_time);
      response_statistics_.Add(response_duration);
    }

    if (IndexComparable{last_sent_, sending_buffer_.begin()} <= confirm_index) {
      last_sent_ = confirm_index + 1;
    }
    auto const begin = sending_buffer_.begin();
    sending_buffer_.Erase(confirm_index + 1);
    sending_chunks_.RemoveUpTo(confirm_index);
    sending_chunks_.set_buffer_begin(sending_buffer_.begin());
    // Acknowledging a recovery probe proves that the path is usable again.
    // Resume the outstanding window instead of probing one failed chunk
    // per timeout. New writes remain behind the unacknowledged prefix.
    if (preserve_on_retry_limit_ && !sending_chunks_.empty() &&
        sending_chunks_.front().repeat_count >= max_repeat_count_ &&
        sending_buffer_.begin() != last_sent_) {
      retry_ = IndexRangeType{sending_buffer_.begin(), last_sent_ - 1};
    }
    // enqueue to send new chunks, because data on the go size reduced
    EnqueueSend();
    // re-enqueu repeat timer for next waiting chunks
    repeat_timer_.Reset();
    EnqueueRepeatTimeout();
    delegate_->WriteAcknowledged(begin, confirm_index);
    return true;
  }

  void RequestRepeat(SafeStreamOffset request_offset) {
    if (request_offset >= kSafeStreamIndexPeriod) {
      return;
    }
    auto request_index = IndexType(request_offset);
    // if not in a current range
    if (!IndexRangeType{sending_buffer_.begin(), sending_buffer_.end()}.InRange(
            request_index, sending_buffer_.begin())) {
      AETHER_TELED_WARNING("Request repeat send for not sent index {}",
                           request_index);
      return;
    }
    RetryChunkAt(request_index);
  }

  void SetMaxPayload(std::size_t max_payload_size) {
    AETHER_TELED_DEBUG("Set max payload to {}", max_payload_size);
    max_payload_size_ = max_payload_size;
    EnqueueSend();
  }

 private:
  void EnqueueSend() {
    if (send_enqueued_) {
      return;
    }
    send_enqueued_ = ae_context_.scheduler().Task([this]() {
      send_enqueued_.Reset();
      SendChunk(ae_context_.scheduler().CurrentTime());
    });
  }

  void EnqueueRepeatTimeout() {
    if (repeat_timer_) {
      return;
    }

    if (sending_chunks_.empty()) {
      return;
    }

    // Get timeout for the oldest chunk and setup delayed task
    // If when task is executed, the same chunk is still in the list,
    // it means the chunk is not acknowledged, so we need to repeat it.
    auto const& selected_sch = sending_chunks_.front();
    // wait timeout is depends on repeat_count and response statistics
    auto wait_ack_timeout = static_cast<double>(
        std::max(minimum_ack_timeout_,
                 response_statistics_.template percentile<99>())
            .count());
    auto increase_factor = std::max(1.0, (AE_SAFE_STREAM_RTO_GROW_FACTOR *
                                          (selected_sch.repeat_count - 1)));
    auto wait_timeout = Duration{
        static_cast<Duration::rep>(wait_ack_timeout * increase_factor)};
    if (preserve_on_retry_limit_ &&
        selected_sch.repeat_count >= max_repeat_count_) {
      // A stale RTT sample from before the outage must not postpone recovery.
      wait_timeout = std::max(minimum_ack_timeout_, Duration{500ms});
    }
    auto wait_time = selected_sch.send_time + wait_timeout;

    repeat_timer_ = ae_context_.scheduler().DelayedTask(
        [this, range{selected_sch.range}]() {
          repeat_timer_.Reset();
          ProcessRepeat(range);
        },
        wait_time);
  }

  void ProcessRepeat(IndexRangeType const& range) {
    if (sending_chunks_.empty()) {
      return;
    }
    AETHER_TELED_DEBUG("Wait ack timeout, repeat offset {}", range.left);
    auto const begin = sending_buffer_.begin();
    auto const index = Distance(range.left, begin) <= range.distance()
                           ? begin : range.left;
    RetryChunkAt(index, true);
  }

  void RetryChunkAt(IndexType index, bool from_timeout = false) {
    auto const begin = sending_buffer_.begin();
    auto const outstanding = Distance(begin, last_sent_);
    if (Distance(begin, index) >= outstanding) {
      return;
    }
    auto const* chunk = sending_chunks_.Containing(index);
    if (chunk == nullptr) {
      return;
    }
    if (preserve_on_retry_limit_ && !from_timeout &&
        chunk->repeat_count >= max_repeat_count_) {
      // A failed handoff or a missing-range request must not spin while
      // the path is down. Keep the bytes and wait for the scheduled probe.
      EnqueueRepeatTimeout();
      return;
    }
    auto const start = Distance(begin, chunk->range.left) < outstanding
                           ? chunk->range.left
                           : begin;
    if (!retry_ || Distance(begin, start) <= Distance(begin, retry_->left)) {
      retry_ = IndexRangeType{start, chunk->range.right};
    }
    EnqueueSend();
  }

  Result<typename CircularBufferImpl::DSpan, int> GetNextChunk(
      IndexType start, std::size_t payload_size) {
    if (payload_size == 0) {
      return Error{0};
    }

    // read payload_size
    auto read_res = sending_buffer_.Read(start, payload_size);
    if (read_res) {
      return Ok{read_res.value()};
    }
    if (read_res.error() == CircularBufferError::kEmptyBuffer) {
      AETHER_TELED_DEBUG("Send buffer is empty");
      // no data to send
      return Error{0};
    }
    AETHER_TELED_ERROR("Read from buffer error: {}",
                       static_cast<int>(read_res.error()));
    return Error{1};
  }

  Result<std::pair<typename CircularBufferImpl::DSpan,
                   typename SendingChunkListImpl::Chunk>,
         int>
  RegisterChunk(CircularBufferImpl::DSpan dspan, IndexRangeType chunk_range,
                TimePoint current_time, bool retransmitting) {
    auto& send_chunk =
        sending_chunks_.Register(chunk_range, current_time, retransmitting);

    if (send_chunk.repeat_count < max_repeat_count_) {
      ++send_chunk.repeat_count;
    } else if (!preserve_on_retry_limit_ || max_repeat_count_ == 0) {
      AETHER_TELED_ERROR("Repeat count exceeded");
      return Error{2};
    }
    // Recovery probes keep the original byte range and saturate the counter.
    return Ok{std::pair{dspan, send_chunk}};
  }

  /**
    The logic to actually send data.
     - check if max_payload_size_ is set
     - read chunk of data from the buffer starting from last_sent_ index.
     - register new sending chunk and count repeats
     - push the data to send_data_push_ and wait either for timeout or result
   */
  void SendChunk(TimePoint current_time) {
    if (max_payload_size_ == 0 || !delegate_->CanPushData()) {
      return;
    }
    auto const begin = sending_buffer_.begin();
    auto const outstanding = Distance(begin, last_sent_);
    if (retry_ && Distance(begin, retry_->right) >= outstanding) {
      retry_.reset();
    }
    if (retry_ && Distance(begin, retry_->left) >= outstanding) {
      retry_->left = begin;
    }
    bool const retransmitting = retry_.has_value();
    auto const start = retry_ ? retry_->left : last_sent_;
    auto const length =
        retry_ ? retry_->distance() + 1
               : window_size_ - std::min(window_size_, outstanding);
    auto failed_end = last_sent_ - 1;
    auto res = GetNextChunk(start, std::min(max_payload_size_, length))
                   .Then([&](CircularBufferImpl::DSpan const& dspan) {
      auto const next = start + dspan.size();
      if (retry_) {
        // A path can shrink its maximum datagram size while an earlier chunk
        // is in flight. Finish splitting this retry within the original span.
        if (next == retry_->right + 1) {
          retry_.reset();
        } else {
          retry_->left = next;
        }
        repeat_timer_.Reset();
      } else {
        last_sent_ = next;
      }
      failed_end = next - 1;
      return RegisterChunk(dspan, {start, failed_end}, current_time,
                           retransmitting);
    });
    if (!res) {
      AETHER_TELED_DEBUG("Send chunk error {}", res.error());
      // If any error over empty buffer
      if (res.error() != 0) {
        AETHER_TELED_ERROR("Chunk send error!");
        RejectSend();
      }
      return;
    }

    // push chunk to sender stream api implementation
    // and wait for send result
    auto const& [dspan, send_chunk] = res.value();
    if (dspan.size() == 0) {
      AETHER_TELED_DEBUG("No chunks to send!");
      return;
    }

    send_subs_ +=
        PushData(dspan, send_chunk.range.left, send_chunk.repeat_count - 1)
            .status_event()
            .Subscribe([this, range{send_chunk.range}](auto status) {
              if (status != WriteAction::Status::kSuccess) {
                RetryChunkAt(range.left);
              }
            });
    // enqueue next chunk send and setup repeat timeout
    EnqueueSend();
    EnqueueRepeatTimeout();
  }

  void RejectSend() {
    auto const begin = sending_buffer_.begin();
    auto const last_attempted = last_sent_ == begin ? begin : last_sent_ - 1;
    // A cumulative ACK may have been lost after the peer read later bytes.
    // Drop the attempted prefix through a whole write and resume at a reset
    // marker. Sending a suffix without a reset leaves a permanent gap.
    auto const end_index = delegate_->FailureBoundary(begin, last_attempted);
    sending_buffer_.Erase(end_index + 1);
    sending_chunks_.RemoveUpTo(last_sent_ - 1);
    sending_chunks_.set_buffer_begin(sending_buffer_.begin());
    last_sent_ = sending_buffer_.begin();
    retry_.reset();
    repeat_timer_.Reset();
    init_state_ = true;
    EnqueueSend();
    delegate_->WriteFailed(begin, end_index);
  }

  WriteAction& PushData(CircularBufferImpl::DSpan const& dspan,
                        IndexType data_index, std::uint8_t repeat_count) {
    AETHER_TELED_DEBUG(
        "Send data message begin index {} data_index {} repeat count {} "
        "reset {} data size {}",
        sending_buffer_.begin(), data_index, static_cast<int>(repeat_count),
        init_state_, dspan.size());

    DataBuffer data_buffer(dspan.size());
    std::copy(dspan.first.begin(), dspan.first.end(), data_buffer.begin());
    std::copy(dspan.second.begin(), dspan.second.end(),
              data_buffer.begin() +
                  static_cast<DataBuffer::difference_type>(dspan.first.size()));

    return delegate_->PushData(
        static_cast<SafeStreamOffset>(sending_buffer_.begin()),
        SafeStreamDataMessage{
            init_state_,
            repeat_count,
            static_cast<SafeStreamOffset>(
                sending_buffer_.begin().Distance(data_index)),
            std::move(std::move(data_buffer)),
        });
  }

  AeContext ae_context_;
  ISafeStreamSendActionDelegate* delegate_;

  std::uint8_t max_repeat_count_{};
  bool preserve_on_retry_limit_{};
  std::size_t window_size_{};
  Duration minimum_ack_timeout_{};
  std::size_t max_payload_size_{};

  CircularBufferImpl sending_buffer_;
  SendingChunkListImpl sending_chunks_;
  IndexType last_sent_;  // First unsent byte, independent of retransmits.
  std::optional<IndexRangeType> retry_;
  bool init_state_{true};

  MultiSubscription sending_data_subs_;
  MultiSubscription send_subs_;
  ResponseStatistics response_statistics_;
  TaskSubscription repeat_timer_;
  TaskSubscription send_enqueued_;
};
}  // namespace ae

#endif  // AETHER_SAFE_STREAM_DETAILS_SAFE_STREAM_SEND_ACTION_H_
