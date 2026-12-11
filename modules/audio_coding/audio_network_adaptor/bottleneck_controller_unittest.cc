/*
 * Copyright 2026 Signal Messenger, LLC
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include "modules/audio_coding/audio_network_adaptor/bottleneck_controller.h"

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "api/environment/environment.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/audio_coding/audio_network_adaptor/controller.h"
#include "modules/audio_coding/audio_network_adaptor/include/audio_network_adaptor_config.h"
#include "system_wrappers/include/clock.h"
#include "test/create_test_environment.h"
#include "test/gtest.h"

namespace webrtc {
namespace {

constexpr int kBaseFrameLengthMs = 60;
constexpr int kSevereFrameLengthMs = 120;
constexpr int kFloorRttMs = 100;
constexpr int kInflatedRttMs = 650;
// A queue, but too little inflation to step down on its own.
constexpr int kQueuedRttMs = 300;

class BottleneckControllerTest : public testing::Test {
 protected:
  void CreateController(std::vector<int> bitrates_bps = {32000, 24000, 16000}) {
    controller_ = std::make_unique<BottleneckController>(
        env_, std::move(bitrates_bps), kBaseFrameLengthMs,
        kSevereFrameLengthMs);
  }

  AudioEncoderRuntimeConfig GetDecision() {
    AudioEncoderRuntimeConfig config;
    controller_->MakeDecision(&config);
    return config;
  }

  // Advances one second at a time, reporting the metrics and making a decision
  // each second. Returns the last decision.
  AudioEncoderRuntimeConfig Run(int seconds,
                                std::optional<int> rtt_ms,
                                std::optional<float> loss) {
    AudioEncoderRuntimeConfig config;
    for (int i = 0; i < seconds; ++i) {
      clock_.AdvanceTime(TimeDelta::Seconds(1));
      Controller::NetworkMetrics metrics;
      metrics.rtt_ms = rtt_ms;
      metrics.uplink_packet_loss_fraction = loss;
      controller_->UpdateNetworkMetrics(metrics);
      config = GetDecision();
    }
    return config;
  }

  SimulatedClock clock_{Timestamp::Seconds(10000)};
  const Environment env_ = CreateTestEnvironment({.time = &clock_});
  std::unique_ptr<BottleneckController> controller_;
};

// The encoder's min, initial and max bitrates, and what the controller gets.
TEST_F(BottleneckControllerTest, BitratesFromEncoderConfig) {
  // The default config.
  EXPECT_EQ((std::vector<int>{32000, 24000, 16000}),
            BottleneckController::Bitrates(16000, 32000, 32000));
  // An initial bitrate above the max starts at the max.
  EXPECT_EQ((std::vector<int>{32000, 24000, 16000}),
            BottleneckController::Bitrates(16000, 40000, 32000));
  // A lower initial bitrate starts lower.
  EXPECT_EQ((std::vector<int>{24000, 16000}),
            BottleneckController::Bitrates(16000, 24000, 32000));
  // The steps stop before going below the min.
  EXPECT_EQ((std::vector<int>{32000, 24000}),
            BottleneckController::Bitrates(20000, 32000, 32000));
  // An initial bitrate below the min starts at the min.
  EXPECT_EQ((std::vector<int>{16000}),
            BottleneckController::Bitrates(16000, 12000, 32000));
  // A fixed bitrate.
  EXPECT_EQ((std::vector<int>{32000}),
            BottleneckController::Bitrates(32000, 32000, 32000));

  CreateController(BottleneckController::Bitrates(16000, 24000, 32000));
  auto config = GetDecision();
  EXPECT_EQ(24000, config.bitrate_bps);
  EXPECT_EQ(kBaseFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.0f, config.uplink_packet_loss_fraction);
}

// The encoder's initial frame length and supported frame lengths, which the
// configured min and max packet sizes limit, and the severe mode frame length.
TEST_F(BottleneckControllerTest, SevereFrameLengthFromEncoderConfig) {
  // The default config: 60 ms, up to 120 ms.
  EXPECT_EQ(120, BottleneckController::SevereFrameLength(
                     60, std::vector<int>{60, 120}));
  // A shorter initial frame length.
  EXPECT_EQ(120, BottleneckController::SevereFrameLength(
                     20, std::vector<int>{20, 40, 60, 120}));
  // A fixed frame length.
  EXPECT_EQ(60,
            BottleneckController::SevereFrameLength(60, std::vector<int>{60}));
  // An initial frame length that is already the longest.
  EXPECT_EQ(120, BottleneckController::SevereFrameLength(
                     120, std::vector<int>{60, 120}));
}

TEST_F(BottleneckControllerTest, StepsDownOnInflationAfterConfirmation) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(32000, Run(3, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kInflatedRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, HoldsDownBetweenSteps) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(24000, Run(4, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(7, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(16000, Run(1, kInflatedRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, StepsDownOnLossWithQueue) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(32000, Run(4, kQueuedRttMs, 0.2f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kQueuedRttMs, 0.2f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, IgnoresLossWithoutQueue) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(32000, Run(60, kFloorRttMs, 0.3f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, IgnoresRttBelowPlausible) {
  CreateController();
  Run(5, 1, 0.0f);
  EXPECT_EQ(32000, Run(10, 400, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, AcceptsMultiSecondRtt) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(24000, Run(10, 3000, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, IgnoresAbsurdRtt) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(32000, Run(10, 30000, 0.5f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, StepsUpOneBitrateAtATime) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  // The inflation leaves the peak window after 5 s, then the link must recover
  // for 60 s.
  EXPECT_EQ(16000, Run(65, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
  // The recovery at 24 kbps is timed from its first decision.
  EXPECT_EQ(24000, Run(60, kFloorRttMs, 0.0f).bitrate_bps);
  auto config = Run(1, kFloorRttMs, 0.0f);
  EXPECT_EQ(32000, config.bitrate_bps);
  EXPECT_EQ(kBaseFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.0f, config.uplink_packet_loss_fraction);
}

TEST_F(BottleneckControllerTest, FailedStepUpsDoubleTheDelayUpToTheCap) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  for (int delay_s : {120, 240, 240}) {
    // Steps back down once the pressure has held, without the step hold-down.
    EXPECT_EQ(24000, Run(3, kInflatedRttMs, 0.0f).bitrate_bps);
    EXPECT_EQ(16000, Run(1, kInflatedRttMs, 0.0f).bitrate_bps);
    EXPECT_EQ(16000, Run(5 + delay_s, kFloorRttMs, 0.0f).bitrate_bps);
    EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
  }
}

TEST_F(BottleneckControllerTest, SlowRevertStillFailsTheStepUp) {
  // Only two bitrates, so that no second step up comes before the revert.
  CreateController({24000, 16000});
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  Run(110, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(4, kInflatedRttMs, 0.0f).bitrate_bps);
  // The delay doubled to 120 s.
  EXPECT_EQ(16000, Run(125, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, StepUpThatHoldsResetsTheDelay) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(16000, Run(4, kInflatedRttMs, 0.0f).bitrate_bps);
  // The failed step up doubled the delay to 120 s.
  EXPECT_EQ(24000, Run(126, kFloorRttMs, 0.0f).bitrate_bps);
  // A queue too late to fail the step up restarts the recovery.
  Run(100, kFloorRttMs, 0.0f);
  EXPECT_EQ(24000, Run(10, kQueuedRttMs, 0.0f).bitrate_bps);
  // The step up held for 120 s, so the next one waits 60 s again, after the
  // queue leaves the peak window.
  EXPECT_EQ(24000, Run(65, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(32000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, QueueAloneRevertsARecentStepUp) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(3, kQueuedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(16000, Run(1, kQueuedRttMs, 0.0f).bitrate_bps);
  // Later, a queue alone no longer steps down.
  EXPECT_EQ(24000, Run(126, kFloorRttMs, 0.0f).bitrate_bps);
  Run(40, kFloorRttMs, 0.0f);
  EXPECT_EQ(24000, Run(60, kQueuedRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, LossReportRevertsARecentStepUp) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  // One lossy report, with no queue, held 3 s.
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.1f).bitrate_bps);
  EXPECT_EQ(24000, Run(2, std::nullopt, std::nullopt).bitrate_bps);
  EXPECT_EQ(16000, Run(1, std::nullopt, std::nullopt).bitrate_bps);
  // Later, a lossy report no longer steps down.
  EXPECT_EQ(24000, Run(126, kFloorRttMs, 0.0f).bitrate_bps);
  Run(40, kFloorRttMs, 0.0f);
  EXPECT_EQ(24000, Run(60, kFloorRttMs, 0.1f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, StepUpAfterALossRevertIsTimedFromTheRevert) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(66, kFloorRttMs, 0.0f).bitrate_bps);
  Run(30, kFloorRttMs, 0.0f);
  // A lossy report too small to end the recovery reverts the step up.
  Run(1, kFloorRttMs, 0.1f);
  EXPECT_EQ(16000, Run(3, kFloorRttMs, std::nullopt).bitrate_bps);
  // The delay doubled to 120 s, timed from the revert.
  EXPECT_EQ(16000, Run(119, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, LossReportBeforeAStepUpDoesNotRevertIt) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(16000, Run(65, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.1f).bitrate_bps);
  EXPECT_EQ(24000, Run(10, std::nullopt, std::nullopt).bitrate_bps);
}

TEST_F(BottleneckControllerTest, StepUpNeedsFreshMetrics) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(20, kInflatedRttMs, 0.0f).bitrate_bps);
  Run(6, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, Run(120, std::nullopt, std::nullopt).bitrate_bps);
}

TEST_F(BottleneckControllerTest, SevereModeEntersAndExits) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  // The lowest bitrate is reached at 12 s, then it settles for 20 s and the
  // loss must hold for 10 s.
  auto config = Run(41, kInflatedRttMs, 0.3f);
  EXPECT_EQ(16000, config.bitrate_bps);
  EXPECT_EQ(kBaseFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.0f, config.uplink_packet_loss_fraction);

  config = Run(1, kInflatedRttMs, 0.3f);
  EXPECT_EQ(16000, config.bitrate_bps);
  EXPECT_EQ(kSevereFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.25f, config.uplink_packet_loss_fraction);

  // Exits after the 20 s hold-down plus 30 s recovered.
  config = Run(49, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs, config.frame_length_ms);

  config = Run(1, kFloorRttMs, 0.0f);
  EXPECT_EQ(16000, config.bitrate_bps);
  EXPECT_EQ(kBaseFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.0f, config.uplink_packet_loss_fraction);
}

TEST_F(BottleneckControllerTest, StepUpIsTimedFromSevereModeExit) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs,
            Run(42, kInflatedRttMs, 0.3f).frame_length_ms);
  // Recovered for 30 s in severe mode, but no step up until 60 s after the
  // exit.
  EXPECT_EQ(kBaseFrameLengthMs, Run(50, kFloorRttMs, 0.0f).frame_length_ms);
  EXPECT_EQ(16000, Run(59, kFloorRttMs, 0.0f).bitrate_bps);
  EXPECT_EQ(24000, Run(1, kFloorRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, SevereModeNeedsFreshMetricsToExit) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs,
            Run(42, kInflatedRttMs, 0.3f).frame_length_ms);
  Run(16, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs,
            Run(60, std::nullopt, std::nullopt).frame_length_ms);
}

TEST_F(BottleneckControllerTest, PeakWindowHoldsInflation) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  Run(1, kInflatedRttMs, 0.0f);
  EXPECT_EQ(24000, Run(3, kFloorRttMs, 0.0f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, KeepsSteppingDownWhenReportsStop) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  // One inflated report, then none.
  Run(1, kInflatedRttMs, 0.0f);
  EXPECT_EQ(24000, Run(3, std::nullopt, std::nullopt).bitrate_bps);
  EXPECT_EQ(16000, Run(8, std::nullopt, std::nullopt).bitrate_bps);
}

TEST_F(BottleneckControllerTest, MinRttFollowsALongQueue) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  // 160 ms of inflation, through two min RTT windows.
  Run(120, 260, 0.0f);
  EXPECT_EQ(32000, Run(10, 260, 0.2f).bitrate_bps);
}

TEST_F(BottleneckControllerTest, SevereModeNeedsNoQueueToExit) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs,
            Run(42, kInflatedRttMs, 0.3f).frame_length_ms);
  EXPECT_EQ(kSevereFrameLengthMs, Run(60, 260, 0.0f).frame_length_ms);
}

TEST_F(BottleneckControllerTest, SevereModeEntersAgainAfterEachExit) {
  CreateController();
  Run(5, kFloorRttMs, 0.0f);
  EXPECT_EQ(kSevereFrameLengthMs,
            Run(42, kInflatedRttMs, 0.3f).frame_length_ms);
  for (int i = 0; i < 3; ++i) {
    // Exits after the 20 s hold-down plus 30 s recovered.
    EXPECT_EQ(kSevereFrameLengthMs, Run(49, kFloorRttMs, 0.0f).frame_length_ms);
    EXPECT_EQ(kBaseFrameLengthMs, Run(1, kFloorRttMs, 0.0f).frame_length_ms);
    // Enters again after the 20 s hold-down plus 10 s confirmation.
    EXPECT_EQ(kBaseFrameLengthMs,
              Run(29, kInflatedRttMs, 0.3f).frame_length_ms);
    EXPECT_EQ(kSevereFrameLengthMs,
              Run(1, kInflatedRttMs, 0.3f).frame_length_ms);
  }
}

TEST_F(BottleneckControllerTest, NoSevereModeWithoutStepping) {
  CreateController({16000});
  Run(5, kFloorRttMs, 0.0f);
  auto config = Run(60, kInflatedRttMs, 0.5f);
  EXPECT_EQ(16000, config.bitrate_bps);
  EXPECT_EQ(kBaseFrameLengthMs, config.frame_length_ms);
  EXPECT_EQ(0.0f, config.uplink_packet_loss_fraction);
}

}  // namespace
}  // namespace webrtc
