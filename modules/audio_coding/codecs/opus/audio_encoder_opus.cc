/*
 *  Copyright (c) 2014 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/audio_coding/codecs/opus/audio_encoder_opus.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
// RingRTC change to implement audio adaptation.
#include <map>
// End RingRTC change to implement audio adaptation.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/memory/memory.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"
#include "api/audio_codecs/audio_encoder.h"
#include "api/audio_codecs/audio_format.h"
#include "api/audio_codecs/opus/audio_encoder_opus_config.h"
#include "api/call/bitrate_allocation.h"
#include "api/environment/environment.h"
#include "api/field_trials_view.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "common_audio/smoothing_filter.h"
#include "modules/audio_coding/audio_network_adaptor/audio_network_adaptor_impl.h"
// RingRTC change to implement audio adaptation.
#include "modules/audio_coding/audio_network_adaptor/bottleneck_controller.h"
#include "modules/audio_coding/audio_network_adaptor/controller.h"
// End RingRTC change to implement audio adaptation.
#include "modules/audio_coding/audio_network_adaptor/controller_manager.h"
#include "modules/audio_coding/audio_network_adaptor/include/audio_network_adaptor.h"
#include "modules/audio_coding/codecs/opus/audio_coder_opus_common.h"
#include "modules/audio_coding/codecs/opus/opus_interface.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/exp_filter.h"
#include "rtc_base/numerics/safe_conversions.h"
#include "rtc_base/numerics/safe_minmax.h"
#include "rtc_base/string_encode.h"
#include "rtc_base/string_to_number.h"

namespace webrtc {

namespace {

// Codec parameters for Opus.
// draft-spittka-payload-rtp-opus-03

// Recommended bitrates:
// 8-12 kb/s for NB speech,
// 16-20 kb/s for WB speech,
// 28-40 kb/s for FB speech,
// 48-64 kb/s for FB mono music, and
// 64-128 kb/s for FB stereo music.
// The current implementation applies the following values to mono signals,
// and multiplies them by 2 for stereo.
constexpr int kOpusBitrateNbBps = 12000;
constexpr int kOpusBitrateWbBps = 20000;
constexpr int kOpusBitrateFbBps = 32000;

constexpr int kRtpTimestampRateHz = 48000;
constexpr int kDefaultMaxPlaybackRate = 48000;

// These two lists must be sorted from low to high
#if WEBRTC_OPUS_SUPPORT_120MS_PTIME
constexpr std::array kANASupportedFrameLengths = {20, 40, 60, 120};
constexpr std::array kOpusSupportedFrameLengths = {10, 20, 40, 60, 120};
#else
constexpr std::array kANASupportedFrameLengths = {20, 40, 60};
constexpr std::array kOpusSupportedFrameLengths = {10, 20, 40, 60};
#endif

// PacketLossFractionSmoother uses an exponential filter with a time constant
// of -1.0 / ln(0.9999) = 10000 ms.
constexpr float kAlphaForPacketLossFractionSmoother = 0.9999f;
// RingRTC change to support Opus DRED
// For DRED and FEC, allow for more headroom since Opus clamps loss at 25%.
constexpr float kMaxPacketLossFraction = 0.25f;
// end RingRTC change to support Opus DRED

int CalculateDefaultBitrate(int max_playback_rate, size_t num_channels) {
  const int bitrate = [&] {
    if (max_playback_rate <= 8000) {
      return kOpusBitrateNbBps * dchecked_cast<int>(num_channels);
    } else if (max_playback_rate <= 16000) {
      return kOpusBitrateWbBps * dchecked_cast<int>(num_channels);
    } else {
      return kOpusBitrateFbBps * dchecked_cast<int>(num_channels);
    }
  }();
  RTC_DCHECK_GE(bitrate, AudioEncoderOpusConfig::kMinBitrateBps);
  RTC_DCHECK_LE(bitrate, AudioEncoderOpusConfig::kMaxBitrateBps);
  return bitrate;
}

// Get the maxaveragebitrate parameter in string-form, so we can properly figure
// out how invalid it is and accurately log invalid values.
int CalculateBitrate(int max_playback_rate_hz,
                     size_t num_channels,
                     std::optional<std::string> bitrate_param) {
  const int default_bitrate =
      CalculateDefaultBitrate(max_playback_rate_hz, num_channels);

  if (bitrate_param) {
    const auto bitrate = StringToNumber<int>(*bitrate_param);
    if (bitrate) {
      const int chosen_bitrate =
          std::max(AudioEncoderOpusConfig::kMinBitrateBps,
                   std::min(*bitrate, AudioEncoderOpusConfig::kMaxBitrateBps));
      if (bitrate != chosen_bitrate) {
        RTC_LOG(LS_WARNING) << "Invalid maxaveragebitrate " << *bitrate
                            << " clamped to " << chosen_bitrate;
      }
      return chosen_bitrate;
    }
    RTC_LOG(LS_WARNING) << "Invalid maxaveragebitrate \"" << *bitrate_param
                        << "\" replaced by default bitrate " << default_bitrate;
  }

  return default_bitrate;
}

int GetChannelCount(const SdpAudioFormat& format) {
  const auto param = GetFormatParameter(format, "stereo");
  if (param == "1") {
    return 2;
  } else {
    return 1;
  }
}

int GetMaxPlaybackRate(const SdpAudioFormat& format) {
  const auto param = GetFormatParameter<int>(format, "maxplaybackrate");
  if (param && *param >= 8000) {
    return std::min(*param, kDefaultMaxPlaybackRate);
  }
  return kDefaultMaxPlaybackRate;
}

int GetFrameSizeMs(const SdpAudioFormat& format) {
  const auto ptime = GetFormatParameter<int>(format, "ptime");
  if (ptime) {
    // Pick the next highest supported frame length from
    // kOpusSupportedFrameLengths.
    for (const int supported_frame_length : kOpusSupportedFrameLengths) {
      if (supported_frame_length >= *ptime) {
        return supported_frame_length;
      }
    }
    // If none was found, return the largest supported frame length.
    return *(std::end(kOpusSupportedFrameLengths) - 1);
  }

  return AudioEncoderOpusConfig::kDefaultFrameSizeMs;
}

void FindSupportedFrameLengths(int min_frame_length_ms,
                               int max_frame_length_ms,
                               std::vector<int>* out) {
  out->clear();
  std::copy_if(std::begin(kANASupportedFrameLengths),
               std::end(kANASupportedFrameLengths), std::back_inserter(*out),
               [&](int frame_length_ms) {
                 return frame_length_ms >= min_frame_length_ms &&
                        frame_length_ms <= max_frame_length_ms;
               });
  RTC_DCHECK(std::is_sorted(out->begin(), out->end()));
}

int GetBitrateBps(const AudioEncoderOpusConfig& config) {
  RTC_DCHECK(config.IsOk());
  return *config.bitrate_bps;
}

std::vector<float> GetBitrateMultipliers(const FieldTrialsView& field_trials) {
  constexpr char kBitrateMultipliersName[] =
      "WebRTC-Audio-OpusBitrateMultipliers";
  const bool use_bitrate_multipliers =
      field_trials.IsEnabled(kBitrateMultipliersName);
  if (use_bitrate_multipliers) {
    const std::string field_trial_string =
        field_trials.Lookup(kBitrateMultipliersName);
    std::vector<std::string> pieces;
    tokenize(field_trial_string, '-', &pieces);
    if (pieces.size() < 2 || pieces[0] != "Enabled") {
      RTC_LOG(LS_WARNING) << "Invalid parameters for "
                          << kBitrateMultipliersName
                          << ", not using custom values.";
      return std::vector<float>();
    }
    std::vector<float> multipliers(pieces.size() - 1);
    for (size_t i = 1; i < pieces.size(); i++) {
      if (!FromString(pieces[i], &multipliers[i - 1])) {
        RTC_LOG(LS_WARNING)
            << "Invalid parameters for " << kBitrateMultipliersName
            << ", not using custom values.";
        return std::vector<float>();
      }
    }
    RTC_LOG(LS_INFO) << "Using custom bitrate multipliers: "
                     << field_trial_string;
    return multipliers;
  }
  return std::vector<float>();
}

int GetMultipliedBitrate(int bitrate, const std::vector<float>& multipliers) {
  // The multipliers are valid from 5 kbps.
  const size_t bitrate_kbps = static_cast<size_t>(bitrate / 1000);
  if (bitrate_kbps < 5 || bitrate_kbps >= multipliers.size() + 5) {
    return bitrate;
  }
  return static_cast<int>(multipliers[bitrate_kbps - 5] * bitrate);
}
}  // namespace

void AudioEncoderOpusImpl::AppendSupportedEncoders(
    std::vector<AudioCodecSpec>* specs) {
  const SdpAudioFormat fmt = {"opus",
                              kRtpTimestampRateHz,
                              2,
                              {{"minptime", "10"}, {"useinbandfec", "1"}}};
  const AudioCodecInfo info = QueryAudioEncoder(*SdpToConfig(fmt));
  specs->push_back({fmt, info});
}

AudioCodecInfo AudioEncoderOpusImpl::QueryAudioEncoder(
    const AudioEncoderOpusConfig& config) {
  RTC_DCHECK(config.IsOk());
  AudioCodecInfo info(config.sample_rate_hz, config.num_channels,
                      *config.bitrate_bps,
                      AudioEncoderOpusConfig::kMinBitrateBps,
                      AudioEncoderOpusConfig::kMaxBitrateBps);
  info.allow_comfort_noise = false;
  info.supports_network_adaption = true;
  return info;
}

std::optional<AudioEncoderOpusConfig> AudioEncoderOpusImpl::SdpToConfig(
    const SdpAudioFormat& format) {
  if (!absl::EqualsIgnoreCase(format.name, "opus") ||
      format.clockrate_hz != kRtpTimestampRateHz || format.num_channels != 2) {
    return std::nullopt;
  }

  AudioEncoderOpusConfig config;
  config.num_channels = GetChannelCount(format);
  config.frame_size_ms = GetFrameSizeMs(format);
  config.max_playback_rate_hz = GetMaxPlaybackRate(format);
  config.fec_enabled = (GetFormatParameter(format, "useinbandfec") == "1");
  config.dtx_enabled = (GetFormatParameter(format, "usedtx") == "1");
  config.cbr_enabled = (GetFormatParameter(format, "cbr") == "1");
  config.bitrate_bps =
      CalculateBitrate(config.max_playback_rate_hz, config.num_channels,
                       GetFormatParameter(format, "maxaveragebitrate"));
  // TODO: https://issues.webrtc.org/376071290 - Use `contentHint` if available.
  config.application = config.num_channels == 1
                           ? AudioEncoderOpusConfig::ApplicationMode::kVoip
                           : AudioEncoderOpusConfig::ApplicationMode::kAudio;

  constexpr int kMinANAFrameLength = kANASupportedFrameLengths.front();
  constexpr int kMaxANAFrameLength = kANASupportedFrameLengths.back();

  // For now, minptime and maxptime are only used with ANA. If ptime is outside
  // of this range, it will get adjusted once ANA takes hold. Ideally, we'd know
  // if ANA was to be used when setting up the config, and adjust accordingly.
  const int min_frame_length_ms =
      GetFormatParameter<int>(format, "minptime").value_or(kMinANAFrameLength);
  const int max_frame_length_ms =
      GetFormatParameter<int>(format, "maxptime").value_or(kMaxANAFrameLength);

  FindSupportedFrameLengths(min_frame_length_ms, max_frame_length_ms,
                            &config.supported_frame_lengths_ms);
  if (!config.IsOk()) {
    RTC_DCHECK_NOTREACHED();
    return std::nullopt;
  }
  return config;
}

std::optional<int> AudioEncoderOpusImpl::GetNewComplexity(
    const AudioEncoderOpusConfig& config) {
  RTC_DCHECK(config.IsOk());
  const int bitrate_bps = GetBitrateBps(config);
  if (bitrate_bps >= config.complexity_threshold_bps -
                         config.complexity_threshold_window_bps &&
      bitrate_bps <= config.complexity_threshold_bps +
                         config.complexity_threshold_window_bps) {
    // Within the hysteresis window; make no change.
    return std::nullopt;
  } else {
    return bitrate_bps <= config.complexity_threshold_bps
               ? config.low_rate_complexity
               : config.complexity;
  }
}

std::optional<int> AudioEncoderOpusImpl::GetNewBandwidth(
    const AudioEncoderOpusConfig& config,
    OpusEncInst* inst) {
  constexpr int kMinWidebandBitrate = 8000;
  constexpr int kMaxNarrowbandBitrate = 9000;
  constexpr int kAutomaticThreshold = 11000;
  RTC_DCHECK(config.IsOk());
  const int bitrate = GetBitrateBps(config);
  if (bitrate > kAutomaticThreshold) {
    return std::optional<int>(OPUS_AUTO);
  }
  const int bandwidth = WebRtcOpus_GetBandwidth(inst);
  RTC_DCHECK_GE(bandwidth, 0);
  if (bitrate > kMaxNarrowbandBitrate && bandwidth < OPUS_BANDWIDTH_WIDEBAND) {
    return std::optional<int>(OPUS_BANDWIDTH_WIDEBAND);
  } else if (bitrate < kMinWidebandBitrate &&
             bandwidth > OPUS_BANDWIDTH_NARROWBAND) {
    return std::optional<int>(OPUS_BANDWIDTH_NARROWBAND);
  }
  return std::optional<int>();
}

class AudioEncoderOpusImpl::PacketLossFractionSmoother {
 public:
  explicit PacketLossFractionSmoother(Timestamp now)
      : last_sample_time_(now),
        smoother_(kAlphaForPacketLossFractionSmoother) {}

  // Gets the smoothed packet loss fraction.
  float GetAverage() const {
    float value = smoother_.filtered();
    return (value == ExpFilter::kValueUndefined) ? 0.0f : value;
  }

  // Add new observation to the packet loss fraction smoother.
  void AddSample(float packet_loss_fraction, Timestamp now) {
    smoother_.Apply((now - last_sample_time_).ms<float>(),
                    packet_loss_fraction);
    last_sample_time_ = now;
  }

 private:
  Timestamp last_sample_time_;

  // An exponential filter is used to smooth the packet loss fraction.
  ExpFilter smoother_;
};

std::unique_ptr<AudioEncoderOpusImpl> AudioEncoderOpusImpl::CreateForTesting(
    const Environment& env,
    AudioEncoderOpusConfig config,
    int payload_type,
    const AudioNetworkAdaptorCreator& audio_network_adaptor_creator,
    std::unique_ptr<SmoothingFilter> bitrate_smoother) {
  // Using `new` to access a non-public constructor.
  return absl::WrapUnique(new AudioEncoderOpusImpl(
      env, std::move(config), payload_type, audio_network_adaptor_creator,
      std::move(bitrate_smoother)));
}

AudioEncoderOpusImpl::AudioEncoderOpusImpl(const Environment& env,
                                           AudioEncoderOpusConfig config,
                                           int payload_type)
    : AudioEncoderOpusImpl(
          env,
          std::move(config),
          payload_type,
          [this](absl::string_view config) {
            return DefaultAudioNetworkAdaptorCreator(config);
          },
          // We choose 5sec as initial time constant due to empirical data.
          std::make_unique<SmoothingFilterImpl>(5'000)) {}

AudioEncoderOpusImpl::AudioEncoderOpusImpl(
    const Environment& env,
    AudioEncoderOpusConfig config,
    int payload_type,
    const AudioNetworkAdaptorCreator& audio_network_adaptor_creator,
    std::unique_ptr<SmoothingFilter> bitrate_smoother)
    : env_(env),
      config_(std::move(config)),
      payload_type_(payload_type),
      adjust_bandwidth_(
          env_.field_trials().IsEnabled("WebRTC-AdjustOpusBandwidth")),
      bitrate_changed_(true),
      bitrate_multipliers_(GetBitrateMultipliers(env_.field_trials())),
      packet_loss_rate_(0.0),
      // RingRTC change to support Opus DRED
      min_packet_loss_rate_(0.0),
      inst_(nullptr),
      packet_loss_fraction_smoother_(
          std::make_unique<PacketLossFractionSmoother>(
              env_.clock().CurrentTime())),
      audio_network_adaptor_creator_(audio_network_adaptor_creator),
      bitrate_smoother_(std::move(bitrate_smoother)) {
  RTC_DCHECK(0 <= payload_type && payload_type <= 127);

  // Sanity check of the redundant payload type field that we want to get rid
  // of. See https://bugs.chromium.org/p/webrtc/issues/detail?id=7847
  RTC_CHECK(config_.payload_type == -1 || config_.payload_type == payload_type);
  RTC_CHECK(RecreateEncoderInstance());
}

AudioEncoderOpusImpl::~AudioEncoderOpusImpl() {
  RTC_CHECK_EQ(WebRtcOpus_EncoderFree(inst_), 0);
}

int AudioEncoderOpusImpl::SampleRateHz() const {
  return config_.sample_rate_hz;
}

size_t AudioEncoderOpusImpl::NumChannels() const {
  return config_.num_channels;
}

int AudioEncoderOpusImpl::RtpTimestampRateHz() const {
  return kRtpTimestampRateHz;
}

size_t AudioEncoderOpusImpl::Num10MsFramesInNextPacket() const {
  return Num10msFramesPerPacket();
}

size_t AudioEncoderOpusImpl::Max10MsFramesInAPacket() const {
  return Num10msFramesPerPacket();
}

int AudioEncoderOpusImpl::GetTargetBitrate() const {
  return GetBitrateBps(config_);
}

void AudioEncoderOpusImpl::Reset() {
  RTC_CHECK(RecreateEncoderInstance());
}

bool AudioEncoderOpusImpl::SetFec(bool enable) {
  if (enable) {
    RTC_CHECK_EQ(WebRtcOpus_EnableFec(inst_), 0);
  } else {
    RTC_CHECK_EQ(WebRtcOpus_DisableFec(inst_), 0);
  }
  config_.fec_enabled = enable;
  return true;
}

bool AudioEncoderOpusImpl::SetDtx(bool enable) {
  if (enable) {
    RTC_CHECK_EQ(WebRtcOpus_EnableDtx(inst_), 0);
  } else {
    RTC_CHECK_EQ(WebRtcOpus_DisableDtx(inst_), 0);
  }
  config_.dtx_enabled = enable;
  return true;
}

bool AudioEncoderOpusImpl::GetDtx() const {
  return config_.dtx_enabled;
}

bool AudioEncoderOpusImpl::SetApplication(Application application) {
  switch (application) {
    case Application::kSpeech:
      config_.application = AudioEncoderOpusConfig::ApplicationMode::kVoip;
      break;
    case Application::kAudio:
      config_.application = AudioEncoderOpusConfig::ApplicationMode::kAudio;
      break;
  }
  return RecreateEncoderInstance();
}

void AudioEncoderOpusImpl::SetMaxPlaybackRate(int frequency_hz) {
  config_.max_playback_rate_hz = frequency_hz;
  RTC_CHECK(RecreateEncoderInstance());
}

bool AudioEncoderOpusImpl::EnableAudioNetworkAdaptor(absl::string_view config) {
  audio_network_adaptor_ = audio_network_adaptor_creator_(config);
  return audio_network_adaptor_ != nullptr;
}

void AudioEncoderOpusImpl::DisableAudioNetworkAdaptor() {
  audio_network_adaptor_.reset(nullptr);
}

void AudioEncoderOpusImpl::OnReceivedUplinkPacketLossFraction(
    float uplink_packet_loss_fraction) {
  if (audio_network_adaptor_) {
    audio_network_adaptor_->SetUplinkPacketLossFraction(
        uplink_packet_loss_fraction);
    // RingRTC change to implement audio adaptation.
    RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,report,"
                        << uplink_packet_loss_fraction << ","
                        << (report_rtt_ms_ ? std::to_string(*report_rtt_ms_)
                                           : "");
    report_rtt_ms_.reset();
    // End RingRTC change to implement audio adaptation.
    ApplyAudioNetworkAdaptor();
  }
  packet_loss_fraction_smoother_->AddSample(uplink_packet_loss_fraction,
                                            env_.clock().CurrentTime());
  float average_fraction_loss = packet_loss_fraction_smoother_->GetAverage();
  SetProjectedPacketLossRate(average_fraction_loss);
}

void AudioEncoderOpusImpl::OnReceivedTargetAudioBitrate(
    int target_audio_bitrate_bps) {
  SetTargetBitrate(target_audio_bitrate_bps);
}

void AudioEncoderOpusImpl::OnReceivedUplinkAllocation(
    BitrateAllocationUpdate update) {
  int target_audio_bitrate_bps = update.target_bitrate.bps();
  if (audio_network_adaptor_) {
    audio_network_adaptor_->SetTargetAudioBitrate(target_audio_bitrate_bps);
    bitrate_smoother_->AddSample(target_audio_bitrate_bps,
                                 env_.clock().CurrentTime());

    ApplyAudioNetworkAdaptor();
  } else {
    if (!overhead_bytes_per_packet_) {
      RTC_LOG(LS_INFO)
          << "AudioEncoderOpusImpl: Overhead unknown, target audio bitrate "
          << target_audio_bitrate_bps << " bps is ignored.";
      return;
    }
    // RingRTC change to configure opus
    // Use the queued frame length, since Configure() only applies it at the
    // next encode.
    const int overhead_bps = static_cast<int>(*overhead_bytes_per_packet_ * 8 *
                                              1000 / next_frame_length_ms_);
    // End RingRTC change to configure opus
    SetTargetBitrate(
        std::min(AudioEncoderOpusConfig::kMaxBitrateBps,
                 std::max(AudioEncoderOpusConfig::kMinBitrateBps,
                          target_audio_bitrate_bps - overhead_bps)));
  }
}

void AudioEncoderOpusImpl::OnReceivedRtt(int rtt_ms) {
  if (!audio_network_adaptor_)
    return;
  audio_network_adaptor_->SetRtt(rtt_ms);
  // RingRTC change to implement audio adaptation.
  // Apply and log the RTT with the loss of the same report, which comes next.
  report_rtt_ms_ = rtt_ms;
  // End RingRTC change to implement audio adaptation.
}

void AudioEncoderOpusImpl::OnReceivedOverhead(
    size_t overhead_bytes_per_packet) {
  if (audio_network_adaptor_) {
    audio_network_adaptor_->SetOverhead(overhead_bytes_per_packet);
    ApplyAudioNetworkAdaptor();
  } else {
    overhead_bytes_per_packet_ = overhead_bytes_per_packet;
  }
}

void AudioEncoderOpusImpl::SetReceiverFrameLengthRange(
    int min_frame_length_ms,
    int max_frame_length_ms) {
  // Ensure that `SetReceiverFrameLengthRange` is called before
  // `EnableAudioNetworkAdaptor`, otherwise we need to recreate
  // `audio_network_adaptor_`, which is not a needed use case.
  RTC_DCHECK(!audio_network_adaptor_);
  FindSupportedFrameLengths(min_frame_length_ms, max_frame_length_ms,
                            &config_.supported_frame_lengths_ms);
}

AudioEncoder::EncodedInfo AudioEncoderOpusImpl::EncodeImpl(
    uint32_t rtp_timestamp,
    std::span<const int16_t> audio,
    Buffer* encoded) {
  MaybeUpdateUplinkBandwidth();

  if (input_buffer_.empty())
    first_timestamp_in_buffer_ = rtp_timestamp;

  input_buffer_.insert(input_buffer_.end(), audio.begin(), audio.end());
  if (input_buffer_.size() <
      (Num10msFramesPerPacket() * SamplesPer10msFrame())) {
    return EncodedInfo();
  }
  RTC_CHECK_EQ(input_buffer_.size(),
               Num10msFramesPerPacket() * SamplesPer10msFrame());

  const size_t max_encoded_bytes = SufficientOutputBufferSize();
  EncodedInfo info;
  info.encoded_bytes =
      encoded->AppendData(max_encoded_bytes, [&](std::span<uint8_t> encoded) {
        int status = WebRtcOpus_Encode(
            inst_, &input_buffer_[0],
            CheckedDivExact(input_buffer_.size(), config_.num_channels),
            max_encoded_bytes, encoded.data());

        RTC_CHECK_GE(status, 0);  // Fails on bad input or too small a buffer.

        return static_cast<size_t>(status);
      });
  input_buffer_.clear();

  // Will use new packet size for next encoding.
  config_.frame_size_ms = next_frame_length_ms_;

  if (adjust_bandwidth_ && bitrate_changed_) {
    const auto bandwidth = GetNewBandwidth(config_, inst_);
    if (bandwidth) {
      RTC_CHECK_EQ(WebRtcOpus_SetBandwidth(inst_, *bandwidth), 0);
    }
    bitrate_changed_ = false;
  }

  info.encoded_timestamp = first_timestamp_in_buffer_;
  info.payload_type = payload_type_;
  info.send_even_if_empty = true;  // Allows Opus to send empty packets.
  info.speech = WebRtcOpus_GetInDtx(inst_) == 0;
  info.encoder_type = CodecType::kOpus;

  return info;
}

size_t AudioEncoderOpusImpl::Num10msFramesPerPacket() const {
  return static_cast<size_t>(CheckedDivExact(config_.frame_size_ms, 10));
}

size_t AudioEncoderOpusImpl::SamplesPer10msFrame() const {
  return CheckedDivExact(config_.sample_rate_hz, 100) * config_.num_channels;
}

size_t AudioEncoderOpusImpl::SufficientOutputBufferSize() const {
  // Calculate the number of bytes we expect the encoder to produce,
  // then multiply by two to give a wide margin for error.
  const size_t bytes_per_millisecond =
      static_cast<size_t>(GetBitrateBps(config_) / (1000 * 8) + 1);
  const size_t approx_encoded_bytes =
      Num10msFramesPerPacket() * 10 * bytes_per_millisecond;
  return 2 * approx_encoded_bytes;
}

// If the given config is OK, recreate the Opus encoder instance with those
// settings, save the config, and return true. Otherwise, do nothing and return
// false.
bool AudioEncoderOpusImpl::RecreateEncoderInstance(
    AudioEncoderOpusConfig config) {
  if (!config.IsOk())
    return false;
  config_ = std::move(config);
  return RecreateEncoderInstance();
}

bool AudioEncoderOpusImpl::RecreateEncoderInstance() {
  if (inst_)
    RTC_CHECK_EQ(WebRtcOpus_EncoderFree(inst_), 0);
  input_buffer_.clear();
  input_buffer_.reserve(Num10msFramesPerPacket() * SamplesPer10msFrame());
  RTC_CHECK_EQ(
      WebRtcOpus_EncoderCreate(
          &inst_, config_.num_channels,
          config_.application == AudioEncoderOpusConfig::ApplicationMode::kVoip
              ? 0
              : 1,
          config_.sample_rate_hz),
      0);
  const int bitrate = GetBitrateBps(config_);
  RTC_CHECK_EQ(WebRtcOpus_SetBitRate(inst_, bitrate), 0);
  RTC_LOG(LS_VERBOSE) << "Set Opus bitrate to " << bitrate << " bps.";
  if (config_.fec_enabled) {
    RTC_CHECK_EQ(WebRtcOpus_EnableFec(inst_), 0);
  } else {
    RTC_CHECK_EQ(WebRtcOpus_DisableFec(inst_), 0);
  }
// RingRTC change to support Opus DNN features
#if WEBRTC_OPUS_SUPPORT_DEEP_PLC || WEBRTC_OPUS_SUPPORT_DRED
  if (config_.dnn_weights_data && config_.dnn_weights_length > 0) {
    RTC_CHECK_EQ(0, WebRtcOpus_SetDnnBlob(inst_, config_.dnn_weights_data,
                                          config_.dnn_weights_length));
// RingRTC change to support Opus DRED
#if WEBRTC_OPUS_SUPPORT_DRED
    if (config_.dred_duration > 0) {
      RTC_CHECK_EQ(0, WebRtcOpus_SetDredDuration(inst_, config_.dred_duration));
    }
#endif
  }
#endif
  RTC_CHECK_EQ(
      WebRtcOpus_SetMaxPlaybackRate(inst_, config_.max_playback_rate_hz), 0);
  // Use the default complexity if the start bitrate is within the hysteresis
  // window.
  complexity_ = GetNewComplexity(config_).value_or(config_.complexity);
  RTC_CHECK_EQ(WebRtcOpus_SetComplexity(inst_, complexity_), 0);
  bitrate_changed_ = true;
  if (config_.dtx_enabled) {
    RTC_CHECK_EQ(WebRtcOpus_EnableDtx(inst_), 0);
  } else {
    RTC_CHECK_EQ(WebRtcOpus_DisableDtx(inst_), 0);
  }
  RTC_CHECK_EQ(WebRtcOpus_SetPacketLossRate(
                   inst_, static_cast<int32_t>(packet_loss_rate_ * 100 + .5)),
               0);
  if (config_.cbr_enabled) {
    RTC_CHECK_EQ(WebRtcOpus_EnableCbr(inst_), 0);
  } else {
    RTC_CHECK_EQ(WebRtcOpus_DisableCbr(inst_), 0);
  }
  num_channels_to_encode_ = NumChannels();
  next_frame_length_ms_ = config_.frame_size_ms;
  return true;
}

void AudioEncoderOpusImpl::SetFrameLength(int frame_length_ms) {
  if (next_frame_length_ms_ != frame_length_ms) {
    RTC_LOG(LS_VERBOSE) << "Update Opus frame length " << "from "
                        << next_frame_length_ms_ << " ms " << "to "
                        << frame_length_ms << " ms.";
  }
  next_frame_length_ms_ = frame_length_ms;
}

void AudioEncoderOpusImpl::SetNumChannelsToEncode(
    size_t num_channels_to_encode) {
  RTC_DCHECK_GT(num_channels_to_encode, 0);
  RTC_DCHECK_LE(num_channels_to_encode, config_.num_channels);

  if (num_channels_to_encode_ == num_channels_to_encode)
    return;

  RTC_CHECK_EQ(WebRtcOpus_SetForceChannels(inst_, num_channels_to_encode), 0);
  num_channels_to_encode_ = num_channels_to_encode;
}

void AudioEncoderOpusImpl::SetProjectedPacketLossRate(float fraction) {
  // RingRTC change to support Opus DRED
  fraction = std::min(std::max(fraction, min_packet_loss_rate_), kMaxPacketLossFraction);
  if (packet_loss_rate_ != fraction) {
    packet_loss_rate_ = fraction;
    RTC_CHECK_EQ(WebRtcOpus_SetPacketLossRate(
                     inst_, static_cast<int32_t>(packet_loss_rate_ * 100 + .5)),
                 0);
  }
}

void AudioEncoderOpusImpl::SetTargetBitrate(int bits_per_second) {
  const int new_bitrate =
      SafeClamp<int>(bits_per_second, AudioEncoderOpusConfig::kMinBitrateBps,
                     AudioEncoderOpusConfig::kMaxBitrateBps);
  if (config_.bitrate_bps && *config_.bitrate_bps != new_bitrate) {
    config_.bitrate_bps = new_bitrate;
    RTC_DCHECK(config_.IsOk());
    const int bitrate = GetBitrateBps(config_);
    RTC_CHECK_EQ(
        WebRtcOpus_SetBitRate(
            inst_, GetMultipliedBitrate(bitrate, bitrate_multipliers_)),
        0);
    RTC_LOG(LS_VERBOSE) << "Set Opus bitrate to " << bitrate << " bps.";
    bitrate_changed_ = true;
  }

  const auto new_complexity = GetNewComplexity(config_);
  if (new_complexity && complexity_ != *new_complexity) {
    complexity_ = *new_complexity;
    RTC_CHECK_EQ(WebRtcOpus_SetComplexity(inst_, complexity_), 0);
  }
}

void AudioEncoderOpusImpl::ApplyAudioNetworkAdaptor() {
  auto config = audio_network_adaptor_->GetEncoderRuntimeConfig();

  // RingRTC change to implement audio adaptation.
  // Log bitrate and frame length changes.
  if (config.bitrate_bps) {
    const int before = config_.bitrate_bps.value_or(0);
    SetTargetBitrate(*config.bitrate_bps);
    const int after = config_.bitrate_bps.value_or(0);
    if (after != before) {
      RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,out_bitrate," << before
                          << "," << after;
    }
  }
  if (config.frame_length_ms) {
    const int before = next_frame_length_ms_;
    SetFrameLength(*config.frame_length_ms);
    if (next_frame_length_ms_ != before) {
      RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,out_ptime," << before << ","
                          << next_frame_length_ms_;
    }
  }
  // The controller's uplink_packet_loss_fraction is the loss floor that sizes
  // DRED.
  const float loss_floor =
      std::max(configured_loss_floor_,
               config.uplink_packet_loss_fraction.value_or(0.0f));
  if (loss_floor != min_packet_loss_rate_) {
    min_packet_loss_rate_ = loss_floor;
    SetProjectedPacketLossRate(packet_loss_fraction_smoother_->GetAverage());
    RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,loss_floor,"
                        << min_packet_loss_rate_;
  }
  // End RingRTC change to implement audio adaptation.
  if (config.enable_dtx)
    SetDtx(*config.enable_dtx);
  if (config.num_channels)
    SetNumChannelsToEncode(*config.num_channels);
}

std::unique_ptr<AudioNetworkAdaptor>
AudioEncoderOpusImpl::DefaultAudioNetworkAdaptorCreator(
    absl::string_view config_string) const {
  return std::make_unique<AudioNetworkAdaptorImpl>(
      env_,
      ControllerManagerImpl::Create(
          env_, config_string, NumChannels(), supported_frame_lengths_ms(),
          AudioEncoderOpusConfig::kMinBitrateBps, num_channels_to_encode_,
          next_frame_length_ms_, GetTargetBitrate(), config_.fec_enabled,
          GetDtx()));
}

// RingRTC change to implement audio adaptation.
std::unique_ptr<AudioNetworkAdaptor>
AudioEncoderOpusImpl::CreateBottleneckAudioNetworkAdaptor(
    const webrtc::AudioEncoder::Config& config) const {
  std::vector<std::unique_ptr<Controller>> controllers;
  controllers.push_back(std::make_unique<BottleneckController>(
      env_,
      BottleneckController::Bitrates(config.min_bitrate_bps,
                                     config.initial_bitrate_bps,
                                     config.max_bitrate_bps),
      config.initial_packet_size_ms,
      BottleneckController::SevereFrameLength(config.initial_packet_size_ms,
                                              supported_frame_lengths_ms())));
  return std::make_unique<AudioNetworkAdaptorImpl>(
      env_, std::make_unique<ControllerManagerImpl>(
                env_,
                ControllerManagerImpl::Config(
                    /*min_reordering_time_ms=*/0,
                    /*min_reordering_squared_distance=*/0.0f),
                std::move(controllers),
                std::map<const Controller*, std::pair<int, float>>{}));
}
// End RingRTC change to implement audio adaptation.

void AudioEncoderOpusImpl::MaybeUpdateUplinkBandwidth() {
  if (audio_network_adaptor_) {
    Timestamp now = env_.clock().CurrentTime();
    if (!bitrate_smoother_last_update_time_ ||
        now.ms() - *bitrate_smoother_last_update_time_ >=
            config_.uplink_bandwidth_update_interval_ms) {
      std::optional<float> smoothed_bitrate =
          bitrate_smoother_->GetAverage(now);
      if (smoothed_bitrate)
        audio_network_adaptor_->SetUplinkBandwidth(*smoothed_bitrate);
      bitrate_smoother_last_update_time_ = now.ms();
      // RingRTC change to implement audio adaptation.
      // Decide at this interval too, not only when a metric arrives.
      ApplyAudioNetworkAdaptor();
      // End RingRTC change to implement audio adaptation.
    }
  }
}

ANAStats AudioEncoderOpusImpl::GetANAStats() const {
  if (audio_network_adaptor_) {
    return audio_network_adaptor_->GetStats();
  }
  return ANAStats();
}

std::optional<std::pair<TimeDelta, TimeDelta> >
AudioEncoderOpusImpl::GetFrameLengthRange() const {
  if (audio_network_adaptor_) {
    if (config_.supported_frame_lengths_ms.empty()) {
      return std::nullopt;
    }
    return {{TimeDelta::Millis(config_.supported_frame_lengths_ms.front()),
             TimeDelta::Millis(config_.supported_frame_lengths_ms.back())}};
  } else {
    return {{TimeDelta::Millis(config_.frame_size_ms),
             TimeDelta::Millis(config_.frame_size_ms)}};
  }
}

// RingRTC change to configure opus
bool AudioEncoderOpusImpl::Configure(const webrtc::AudioEncoder::Config& config) {
  // This sets next_frame_length_ms_ until the next time audio is sampled,
  // and then it sets config_.frame_size_ms as well.
  // It needs to be delayed to avoid a CHECK in Encode.
  SetFrameLength(config.initial_packet_size_ms);

  config_.bitrate_bps = config.initial_bitrate_bps;
  config_.fec_enabled = config.enable_fec;
  config_.cbr_enabled = config.enable_cbr;
  config_.complexity = config.complexity;
  config_.low_rate_complexity = config.complexity;
  config_.dtx_enabled = config.enable_dtx;
  if (config.dnn_weights_data && config.dnn_weights_length > 0) {
    config_.dred_duration = config.dred_duration;
    config_.dnn_weights_data = config.dnn_weights_data;
    config_.dnn_weights_length = config.dnn_weights_length;
  } else {
    config_.dred_duration = 0;
    config_.dnn_weights_data = nullptr;
    config_.dnn_weights_length = 0;
  }

  // Keep the configured floor to restore when the controller lowers its own.
  configured_loss_floor_ = config.min_packet_loss_percent / 100.0f;
  min_packet_loss_rate_ = configured_loss_floor_;
  if (config.min_packet_loss_percent > 0) {
    // Start with the given minimum packet loss rate.
    SetProjectedPacketLossRate(min_packet_loss_rate_);
  }

  audio_network_adaptor_.reset(nullptr);
  if (config.enable_adaptation) {
    // Must be set before the adaptor is created.
    SetReceiverFrameLengthRange(config.min_packet_size_ms,
                                config.max_packet_size_ms);
    RTC_LOG(LS_WARNING) << "ringrtc_adapt!,audio,config,"
                        << config.initial_bitrate_bps << ","
                        << config.min_bitrate_bps << ","
                        << config.max_bitrate_bps << ","
                        << config.initial_packet_size_ms << ","
                        << config.min_packet_size_ms << ","
                        << config.max_packet_size_ms;
    audio_network_adaptor_ = CreateBottleneckAudioNetworkAdaptor(config);
  }

  if (WebRtcOpus_SetBandwidth(inst_, config.bandwidth) == -1) {
    RTC_LOG(LS_WARNING) << "Failed to configure OPUS to bandwidth=" << config.bandwidth;
    return false;
  }
  RTC_LOG(LS_INFO) << "Successfully configured OPUS to bandwidth=" << config.bandwidth;

  if (WebRtcOpus_SetBitRate(inst_, config.initial_bitrate_bps) == -1) {
    RTC_LOG(LS_WARNING) << "Failed to configure OPUS to bitrate_bps=" << config.initial_bitrate_bps;
    return false;
  }
  RTC_LOG(LS_INFO) << "Successfully configured OPUS to bitrate_bps=" << config.initial_bitrate_bps;

  if (WebRtcOpus_SetComplexity(inst_, config.complexity) == -1) {
    RTC_LOG(LS_WARNING) << "Failed to configure OPUS to complexity=" << config.complexity;
    return false;
  }
  RTC_LOG(LS_INFO) << "Successfully configured OPUS to complexity=" << config.complexity;

  if (config.enable_fec) {
    if (WebRtcOpus_EnableFec(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_fec=" << config.enable_fec;
      return false;
    }
  } else {
    if (WebRtcOpus_DisableFec(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_fec=" << config.enable_fec;
      return false;
    }
  }
  RTC_LOG(LS_INFO) << "Successfully configured OPUS to enable_fec=" << config.enable_fec;

  if (config.enable_dtx) {
    if (WebRtcOpus_EnableDtx(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_dtx=" << config.enable_dtx;
      return false;
    }
  } else {
    if (WebRtcOpus_DisableDtx(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_dtx=" << config.enable_dtx;
      return false;
    }
  }
  RTC_LOG(LS_INFO) << "Successfully configured OPUS to enable_dtx=" << config.enable_dtx;

  if (config.enable_cbr) {
    if (WebRtcOpus_EnableCbr(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_cbr=" << config.enable_cbr;
      return false;
    }
  } else {
    if (WebRtcOpus_DisableCbr(inst_) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS to enable_cbr=" << config.enable_cbr;
      return false;
    }
  }

// RingRTC change to support Opus DNN features
#if WEBRTC_OPUS_SUPPORT_DEEP_PLC || WEBRTC_OPUS_SUPPORT_DRED
  if (config.dnn_weights_data && config.dnn_weights_length > 0) {
    if (WebRtcOpus_SetDnnBlob(inst_, config.dnn_weights_data,
                              config.dnn_weights_length) == -1) {
      RTC_LOG(LS_ERROR) << "Failed to configure OPUS DNN blob for encoder";
      // Reset the DNN weights configuration so RecreateEncoderInstance() can succeed.
      config_.dred_duration = 0;
      config_.dnn_weights_data = nullptr;
      config_.dnn_weights_length = 0;
      return false;
    }
    RTC_LOG(LS_INFO) << "Successfully configured OPUS DNN blob for encoder: "
                     << config.dnn_weights_length << " bytes";
// RingRTC change to support Opus DRED
#if WEBRTC_OPUS_SUPPORT_DRED
    if (WebRtcOpus_SetDredDuration(inst_, config.dred_duration) == -1) {
      RTC_LOG(LS_WARNING) << "Failed to configure OPUS DRED, ignoring...";
      // Reset the dred_duration so RecreateEncoderInstance() can succeed.
      config_.dred_duration = 0;
    } else {
      RTC_LOG(LS_INFO) << "Successfully configured OPUS DRED=" << config.dred_duration;
    }
#endif
  }
#endif

  return true;
}

}  // namespace webrtc
