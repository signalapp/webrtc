/*
 * Copyright 2026 Signal Messenger, LLC
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include "modules/audio_coding/audio_network_adaptor/bottleneck_controller.h"

#include <algorithm>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "api/environment/environment.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/audio_coding/audio_network_adaptor/include/audio_network_adaptor_config.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/exp_filter.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {

namespace {

// The difference between two bitrates.
constexpr int kBitrateStepBps = 8000;

// Ignore RTT readings outside this range.
constexpr int kMinValidRttMs = 5;
constexpr int kMaxValidRttMs = 20000;

// Inflation is the highest RTT reading of the last kPeakRttWindow minus the
// min RTT, the lowest reading of the current and previous kMinRttWindow.
constexpr TimeDelta kMinRttWindow = TimeDelta::Seconds(60);
constexpr TimeDelta kPeakRttWindow = TimeDelta::Seconds(5);
// Keep at most this many readings for the peak window.
constexpr size_t kMaxRecentRtts = 16;

// Weight of each loss report in the smoothed loss.
constexpr float kLossSmoothing = 0.16f;

// Count the link as recovered only with RTT and loss at most this old.
constexpr TimeDelta kMaxMetricAge = TimeDelta::Seconds(20);

// The RTT inflation that counts as a queue.
constexpr int kQueueInflationMs = 150;
// The link has recovered when the smoothed loss is below this, with no queue.
constexpr float kRecoveredLoss = 0.02f;

// Step down when the RTT inflation is at least this.
constexpr int kStepDownInflationMs = 500;
// Also step down when the smoothed loss is at least this, with a queue.
constexpr float kStepDownLossWithQueue = 0.05f;
// A step-down condition must hold this long.
constexpr TimeDelta kStepDownConfirmDuration = TimeDelta::Seconds(3);
// Minimum time between steps down.
constexpr TimeDelta kStepDownHoldDown = TimeDelta::Seconds(8);

// Step up when the link has recovered for the step-up delay, which starts at
// the min and doubles after each failed step up, up to the max.
constexpr TimeDelta kMinStepUpDelay = TimeDelta::Seconds(60);
constexpr TimeDelta kMaxStepUpDelay = TimeDelta::Seconds(240);
// A step down this soon after a step up means the step up failed.
constexpr TimeDelta kStepUpFailureWindow = TimeDelta::Seconds(120);
// Within this time after a step up, also step down on a queue alone, or on a
// loss report of at least kStepUpRevertLoss.
constexpr TimeDelta kStepUpRevertWindow = TimeDelta::Seconds(40);
constexpr float kStepUpRevertLoss = 0.05f;

// Enter severe mode when the smoothed loss is at least this.
constexpr float kSevereEnterLoss = 0.10f;
// Time at the lowest bitrate before severe mode may be entered.
constexpr TimeDelta kSevereSettleDuration = TimeDelta::Seconds(20);
// The enter conditions must hold this long.
constexpr TimeDelta kSevereEnterConfirmDuration = TimeDelta::Seconds(10);
// The loss floor in severe mode, which is the encoder's cap on expected loss.
constexpr float kSevereLossFloor = 0.25f;
// Exit severe mode when the link has recovered for this long.
constexpr TimeDelta kSevereExitConfirmDuration = TimeDelta::Seconds(30);
// Minimum time between severe mode changes.
constexpr TimeDelta kSevereHoldDown = TimeDelta::Seconds(20);

// Whether `condition` has held for `duration`. Sets `since` to when it started
// holding, or to plus infinity if it does not hold.
bool HeldFor(bool condition,
             TimeDelta duration,
             Timestamp now,
             Timestamp& since) {
  since = condition ? std::min(since, now) : Timestamp::PlusInfinity();
  return now - since >= duration;
}

}  // namespace

std::vector<int> BottleneckController::Bitrates(int min_bitrate_bps,
                                                int initial_bitrate_bps,
                                                int max_bitrate_bps) {
  std::vector<int> bitrates_bps;
  int bitrate_bps =
      std::max(std::min(initial_bitrate_bps, max_bitrate_bps), min_bitrate_bps);
  while (bitrate_bps >= min_bitrate_bps) {
    bitrates_bps.push_back(bitrate_bps);
    bitrate_bps -= kBitrateStepBps;
  }
  return bitrates_bps;
}

int BottleneckController::SevereFrameLength(
    int initial_frame_length_ms,
    std::span<const int> supported_frame_lengths_ms) {
  if (supported_frame_lengths_ms.empty()) {
    return initial_frame_length_ms;
  }
  return std::max(initial_frame_length_ms, supported_frame_lengths_ms.back());
}

BottleneckController::BottleneckController(const Environment& env,
                                           std::vector<int> bitrates_bps,
                                           int frame_length_ms,
                                           int severe_frame_length_ms)
    : env_(env),
      bitrates_bps_(std::move(bitrates_bps)),
      frame_length_ms_(frame_length_ms),
      severe_frame_length_ms_(severe_frame_length_ms),
      smoothed_loss_(1.0f - kLossSmoothing),
      step_up_delay_(kMinStepUpDelay) {
  RTC_DCHECK(!bitrates_bps_.empty());
  RTC_DCHECK(std::is_sorted(bitrates_bps_.rbegin(), bitrates_bps_.rend()));
  RTC_DCHECK_LE(frame_length_ms_, severe_frame_length_ms_);
}

BottleneckController::~BottleneckController() = default;

void BottleneckController::UpdateNetworkMetrics(
    const NetworkMetrics& network_metrics) {
  const Timestamp now = env_.clock().CurrentTime();
  if (network_metrics.rtt_ms) {
    // Drop implausible readings. Keep the min RTT and the readings of the peak
    // window for Inflation().
    const int rtt_ms = *network_metrics.rtt_ms;
    const bool valid = rtt_ms >= kMinValidRttMs && rtt_ms <= kMaxValidRttMs;
    if (valid) {
      rtt_at_ = now;
      // A new window, so that the min RTT forgets readings after two windows
      // and follows a slower path after a route change. A queue that lasts
      // that long becomes the baseline too.
      if (now - min_rtt_window_start_ >= kMinRttWindow) {
        min_rtt_ms_ = window_min_rtt_ms_;
        window_min_rtt_ms_ = std::numeric_limits<int>::max();
        min_rtt_window_start_ = now;
      }
      window_min_rtt_ms_ = std::min(window_min_rtt_ms_, rtt_ms);
      min_rtt_ms_ = std::min(min_rtt_ms_, rtt_ms);
      std::erase_if(recent_rtts_, [&](const RttReading& reading) {
        return now - reading.at > kPeakRttWindow;
      });
      if (recent_rtts_.size() == kMaxRecentRtts) {
        recent_rtts_.erase(recent_rtts_.begin());
      }
      recent_rtts_.push_back({now, rtt_ms});
    }
  }
  if (network_metrics.uplink_packet_loss_fraction) {
    last_loss_ = *network_metrics.uplink_packet_loss_fraction;
    smoothed_loss_.Apply(1.0f, last_loss_);
    loss_at_ = now;
  }
}

void BottleneckController::MakeDecision(AudioEncoderRuntimeConfig* config) {
  const Timestamp now = env_.clock().CurrentTime();
  const int inflation = Inflation(now);
  if (!AtLowestBitrate()) {
    MaybeStepDown(now, inflation);
  } else if (severe_mode_) {
    MaybeExitSevereMode(now, inflation);
  } else {
    MaybeEnterSevereMode(now);
  }
  // Reset the step-up delay once the last step up has held.
  if (now - pending_step_up_at_ >= kStepUpFailureWindow) {
    step_up_delay_ = kMinStepUpDelay;
    pending_step_up_at_ = Timestamp::PlusInfinity();
  }
  if (!severe_mode_ && !AtHighestBitrate()) {
    MaybeStepUp(now, inflation);
  }
  config->bitrate_bps = bitrates_bps_[bitrate_index_];
  // Set the frame length and loss floor in both modes, so that exiting severe
  // mode restores the normal ones. The encoder uses
  // `uplink_packet_loss_fraction` as its loss floor.
  if (severe_mode_) {
    config->frame_length_ms = severe_frame_length_ms_;
    config->uplink_packet_loss_fraction = kSevereLossFloor;
  } else {
    config->frame_length_ms = frame_length_ms_;
    config->uplink_packet_loss_fraction = 0.0f;
  }
}

// The peak RTT above the min RTT, which is the delay queued at the bottleneck.
int BottleneckController::Inflation(Timestamp now) const {
  if (recent_rtts_.empty()) {
    return 0;
  }
  // The newest reading counts however old.
  int peak_rtt_ms = recent_rtts_.back().rtt_ms;
  for (const RttReading& reading : recent_rtts_) {
    if (now - reading.at <= kPeakRttWindow) {
      peak_rtt_ms = std::max(peak_rtt_ms, reading.rtt_ms);
    }
  }
  return peak_rtt_ms - min_rtt_ms_;
}

bool BottleneckController::AtLowestBitrate() const {
  return bitrate_index_ + 1 == bitrates_bps_.size();
}

bool BottleneckController::AtHighestBitrate() const {
  return bitrate_index_ == 0;
}

// Whether the last step up was less than `window` ago, with no step down since.
bool BottleneckController::SteppedUpWithin(Timestamp now,
                                           TimeDelta window) const {
  return pending_step_up_at_.IsFinite() && now - pending_step_up_at_ < window;
}

void BottleneckController::MaybeStepDown(Timestamp now, int inflation) {
  const bool queue = inflation >= kQueueInflationMs;
  const bool inflated = inflation >= kStepDownInflationMs;
  const bool lossy_with_queue =
      queue && smoothed_loss_.filtered() >= kStepDownLossWithQueue;
  // Revert if there is queueing or loss since a recent step up, to undo a
  // failing step up quickly.
  const bool revert = SteppedUpWithin(now, kStepUpRevertWindow) &&
                      (queue || (loss_at_ > pending_step_up_at_ &&
                                 last_loss_ >= kStepUpRevertLoss));
  const bool pressure = inflated || lossy_with_queue || revert;
  // Keep timing the pressure during the hold-down, so a step can follow as soon
  // as it ends.
  const bool sustained_pressure =
      HeldFor(pressure, kStepDownConfirmDuration, now, pressure_since_);
  if (!sustained_pressure || now - last_step_down_at_ < kStepDownHoldDown) {
    return;
  }
  // Wait longer for the next step up if this step down fails the last one.
  if (SteppedUpWithin(now, kStepUpFailureWindow)) {
    step_up_delay_ = std::min(2 * step_up_delay_, kMaxStepUpDelay);
    pending_step_up_at_ = Timestamp::PlusInfinity();
  }
  RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,step,"
                      << bitrates_bps_[bitrate_index_] << ","
                      << bitrates_bps_[bitrate_index_ + 1] << ","
                      << (inflated           ? "inflation"
                          : lossy_with_queue ? "loss_queue"
                                             : "revert")
                      << "," << inflation << ","
                      << smoothed_loss_.filtered() * 100.0f;
  ++bitrate_index_;
  last_step_down_at_ = now;
  // Restart the recovery timing at the new bitrate.
  recovery_since_ = Timestamp::PlusInfinity();
  // Restart the settle time and the enter conditions for severe mode.
  if (AtLowestBitrate()) {
    reached_lowest_bitrate_at_ = now;
    severe_conditions_since_ = Timestamp::PlusInfinity();
  }
}

// Whether the link has recovered: little loss and no queue.
bool BottleneckController::Recovered(Timestamp now, int inflation) const {
  // Recovery needs recent RTT and loss reports, not just old good ones.
  const bool fresh =
      now - rtt_at_ <= kMaxMetricAge && now - loss_at_ <= kMaxMetricAge;
  return fresh && smoothed_loss_.filtered() < kRecoveredLoss &&
         inflation < kQueueInflationMs;
}

void BottleneckController::MaybeExitSevereMode(Timestamp now, int inflation) {
  // Track the exit conditions only after the hold-down.
  if (now - severe_mode_changed_at_ < kSevereHoldDown) {
    return;
  }
  const bool sustained_recovery =
      HeldFor(Recovered(now, inflation), kSevereExitConfirmDuration, now,
              severe_conditions_since_);
  if (!sustained_recovery) {
    return;
  }
  severe_mode_ = false;
  // From now on `severe_conditions_since_` times the enter conditions.
  severe_conditions_since_ = Timestamp::PlusInfinity();
  severe_mode_changed_at_ = now;
  RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,severe_exit," << inflation << ","
                      << smoothed_loss_.filtered() * 100.0f;
}

void BottleneckController::MaybeEnterSevereMode(Timestamp now) {
  // Give the lowest bitrate time to work, and track the enter conditions only
  // after the hold-down.
  if (now - reached_lowest_bitrate_at_ < kSevereSettleDuration ||
      now - severe_mode_changed_at_ < kSevereHoldDown) {
    return;
  }
  const bool lossy = smoothed_loss_.filtered() >= kSevereEnterLoss;
  const bool sustained_loss = HeldFor(lossy, kSevereEnterConfirmDuration, now,
                                      severe_conditions_since_);
  if (!sustained_loss) {
    return;
  }
  severe_mode_ = true;
  // From now on `severe_conditions_since_` times the exit conditions.
  severe_conditions_since_ = Timestamp::PlusInfinity();
  severe_mode_changed_at_ = now;
  RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,severe_enter,"
                      << severe_frame_length_ms_ << ","
                      << kSevereLossFloor * 100.0f << ","
                      << smoothed_loss_.filtered() * 100.0f;
}

void BottleneckController::MaybeStepUp(Timestamp now, int inflation) {
  const bool sustained_recovery =
      HeldFor(Recovered(now, inflation), step_up_delay_, now, recovery_since_);
  if (!sustained_recovery) {
    return;
  }
  RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,step_up,"
                      << bitrates_bps_[bitrate_index_] << ","
                      << bitrates_bps_[bitrate_index_ - 1] << ","
                      << step_up_delay_.seconds() << "," << inflation << ","
                      << smoothed_loss_.filtered() * 100.0f;
  --bitrate_index_;
  pending_step_up_at_ = now;
  // Restart the recovery and pressure timing at the new bitrate. Pressure is
  // not timed at the lowest bitrate, so it may still hold an old start time.
  recovery_since_ = Timestamp::PlusInfinity();
  pressure_since_ = Timestamp::PlusInfinity();
}

}  // namespace webrtc
