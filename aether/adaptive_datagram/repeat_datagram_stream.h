// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_ADAPTIVE_DATAGRAM_REPEAT_DATAGRAM_STREAM_H_
#define AETHER_ADAPTIVE_DATAGRAM_REPEAT_DATAGRAM_STREAM_H_

#include "aether/config.h"

#if AE_SUPPORT_ADAPTIVE_DATAGRAM
#  include "aether/adaptive_datagram/adaptive_datagram_stream.h"

namespace ae {
class P2pAdaptiveDatagramStream;

struct RepeatDatagramConfig {
  static constexpr unsigned kMaxAttempts = 8;
  Duration latency_target{100ms};
  // Includes the original. Applies to each write, including each SafeStream
  // retransmission. Copies are optional and can be skipped under backpressure.
  unsigned max_attempts{3};
};

// Forward error correction by repetition. Connect one per endpoint to a
// dedicated Adaptive session. Both endpoints must use the same wire layer.
// For ordered delivery, pass this stream as P2pSafeStream's carrier. On its
// own it delivers the first surviving copy and can deliver out of order.
class RepeatDatagramStream final : public ByteIStream {
 public:
  RepeatDatagramStream(AeContext const& context,
                       std::shared_ptr<AdaptiveDatagramStream> transport,
                       RepeatDatagramConfig config = {},
                       AdaptiveDatagramStream::Clock clock = {});
  RepeatDatagramStream(AeContext const& context,
                       std::shared_ptr<P2pAdaptiveDatagramStream> transport,
                       RepeatDatagramConfig config = {},
                       AdaptiveDatagramStream::Clock clock = {});
  ~RepeatDatagramStream() override;
  AE_CLASS_NO_COPY_MOVE(RepeatDatagramStream);

  WriteAction& Write(DataBuffer&& data) override;
  StreamInfo stream_info() const override;
  StreamUpdateEvent const& stream_update_event() override;
  OutDataEvent const& out_data_event() override;
  void Restream() override;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
}  // namespace ae
#endif
#endif
