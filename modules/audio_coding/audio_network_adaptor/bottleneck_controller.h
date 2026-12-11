/*
 * Copyright 2026 Signal Messenger, LLC
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#ifndef MODULES_AUDIO_CODING_AUDIO_NETWORK_ADAPTOR_BOTTLENECK_CONTROLLER_H_
#define MODULES_AUDIO_CODING_AUDIO_NETWORK_ADAPTOR_BOTTLENECK_CONTROLLER_H_

#include <cstddef>
#include <limits>
#include <span>
#include <vector>

#include "api/environment/environment.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/audio_coding/audio_network_adaptor/controller.h"
#include "modules/audio_coding/audio_network_adaptor/include/audio_network_adaptor_config.h"
#include "rtc_base/numerics/exp_filter.h"

namespace webrtc {

// A controller for congested bottleneck links.
//
// Steps the bitrate down when RTT inflation, or loss with some inflation, shows
// a queue at the bottleneck. At the lowest bitrate, if loss persists, it enters
// severe mode, which lengthens the frame and raises the loss floor so that
// DRED stays engaged, until the link recovers. Steps back up one bitrate at a
// time once the link has recovered for a while, and waits longer after each
// step up that fails.
// Reads only RTT and loss, so it needs no transport-cc feedback.
class BottleneckController final : public Controller {
 public:
  // Returns the bitrates to step through, highest first. They start at the
  // initial bitrate, kept within the min and max, and go down in fixed steps
  // but not below the min.
  static std::vector<int> Bitrates(int min_bitrate_bps,
                                   int initial_bitrate_bps,
                                   int max_bitrate_bps);

  // Returns the frame length for severe mode: the longest of the sorted
  // `supported_frame_lengths_ms`, or the initial one if that is longer.
  static int SevereFrameLength(int initial_frame_length_ms,
                               std::span<const int> supported_frame_lengths_ms);

  // Starts at the first of `bitrates_bps`, which is highest first. Uses
  // `frame_length_ms`, and `severe_frame_length_ms` in severe mode.
  BottleneckController(const Environment& env,
                       std::vector<int> bitrates_bps,
                       int frame_length_ms,
                       int severe_frame_length_ms);

  ~BottleneckController() override;

  BottleneckController(const BottleneckController&) = delete;
  BottleneckController& operator=(const BottleneckController&) = delete;

  void UpdateNetworkMetrics(const NetworkMetrics& network_metrics) override;

  void MakeDecision(AudioEncoderRuntimeConfig* config) override;

 private:
  struct RttReading {
    Timestamp at;
    int rtt_ms;
  };

  int Inflation(Timestamp now) const;
  bool AtLowestBitrate() const;
  bool AtHighestBitrate() const;
  bool SteppedUpWithin(Timestamp now, TimeDelta window) const;
  void MaybeStepDown(Timestamp now, int inflation);
  bool Recovered(Timestamp now, int inflation) const;
  void MaybeExitSevereMode(Timestamp now, int inflation);
  void MaybeEnterSevereMode(Timestamp now);
  void MaybeStepUp(Timestamp now, int inflation);

  const Environment env_;
  const std::vector<int> bitrates_bps_;
  const int frame_length_ms_;
  const int severe_frame_length_ms_;
  size_t bitrate_index_ = 0;

  // The latest accepted RTT reading and those up to kPeakRttWindow before it,
  // at most kMaxRecentRtts.
  std::vector<RttReading> recent_rtts_;
  Timestamp rtt_at_ = Timestamp::MinusInfinity();
  // The lowest reading since `min_rtt_window_start_`, and since the start of
  // the previous window. At each window start the first becomes the second.
  int window_min_rtt_ms_ = std::numeric_limits<int>::max();
  int min_rtt_ms_ = std::numeric_limits<int>::max();
  Timestamp min_rtt_window_start_ = Timestamp::MinusInfinity();

  // The latest loss report and when it came.
  float last_loss_ = 0.0f;
  Timestamp loss_at_ = Timestamp::MinusInfinity();
  // All loss reports, smoothed.
  ExpFilter smoothed_loss_;

  // Since when each condition holds, or plus infinity if it does not.
  Timestamp pressure_since_ = Timestamp::PlusInfinity();
  // When the conditions to enter severe mode became true while it is off, or
  // to exit it while it is on.
  Timestamp severe_conditions_since_ = Timestamp::PlusInfinity();
  // Recovery at the current bitrate, for a step up.
  Timestamp recovery_since_ = Timestamp::PlusInfinity();

  // The last step down, for the hold-down.
  Timestamp last_step_down_at_ = Timestamp::MinusInfinity();
  // When a step down last reached the lowest bitrate, for the severe settle
  // time; plus infinity if none has.
  Timestamp reached_lowest_bitrate_at_ = Timestamp::PlusInfinity();

  // How long the link must recover for a step up.
  TimeDelta step_up_delay_;
  // The last step up, until a step down fails it or it holds for
  // kStepUpFailureWindow; plus infinity otherwise.
  Timestamp pending_step_up_at_ = Timestamp::PlusInfinity();

  bool severe_mode_ = false;
  Timestamp severe_mode_changed_at_ = Timestamp::MinusInfinity();
};

}  // namespace webrtc

#endif  // MODULES_AUDIO_CODING_AUDIO_NETWORK_ADAPTOR_BOTTLENECK_CONTROLLER_H_
