// Copyright (c) 2024，D-Robotics.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "speech_agent_tts/speech_agent_tts.h"

#include <algorithm>

#include <alsa/asoundlib.h>

#include <string>

namespace speech_agent_tts {

SpeechAgentTTSNode::SpeechAgentTTSNode(rclcpp::Node::SharedPtr& nh) : nh_(nh) {
  nh_->declare_parameter<std::string>("playback_device", playback_device_name_);
  nh_->declare_parameter<std::string>("voice_name", voice_name_);
  nh_->declare_parameter<int>("speed", voice_speed_);
  nh_->declare_parameter<int>("pitch", voice_pitch_);
  nh_->declare_parameter<int>("volume", voice_volume_);

  nh_->get_parameter<std::string>("playback_device", playback_device_name_);
  nh_->get_parameter<std::string>("voice_name", voice_name_);
  nh_->get_parameter<int>("speed", voice_speed_);
  nh_->get_parameter<int>("pitch", voice_pitch_);
  nh_->get_parameter<int>("volume", voice_volume_);

  speaker_device_ = alsa_device_allocate();
  if (!speaker_device_) {
    RCLCPP_ERROR(nh_->get_logger(), "alloc speaker device error!");
    throw std::runtime_error("SpeechAgentTTSNode allocate alsa device failed");
  }
  speaker_device_->name = const_cast<char*>(playback_device_name_.c_str());
  speaker_device_->format = SND_PCM_FORMAT_S16;
  speaker_device_->direct = SND_PCM_STREAM_PLAYBACK;
  speaker_device_->rate = 16000;
  speaker_device_->channels = kChannels;
  speaker_device_->buffer_time = 0;  // use default buffer time
  speaker_device_->nperiods = 8;
  speaker_device_->period_size = 1024;

  auto ret = alsa_device_init(speaker_device_);
  if (ret < 0) {
    if (speaker_device_) {
      alsa_device_free(speaker_device_);
      speaker_device_ = nullptr;
    }
    RCLCPP_ERROR(nh_->get_logger(), "alsa_device_init speaker failed:%d", ret);
    return;
  }
  RCLCPP_INFO(nh_->get_logger(), "devices name:%s", speaker_device_->name);
  RCLCPP_INFO(nh_->get_logger(), "alsa_device_init success:%d", ret);

  if (0 != TTSEngineInit()) {
    if (speaker_device_) {
      alsa_device_deinit(speaker_device_);
      alsa_device_free(speaker_device_);
      speaker_device_ = nullptr;
    }
    return;
  }

  nh_->declare_parameter<std::string>("topic_sub", topic_subscription_name_);
  nh_->get_parameter<std::string>("topic_sub", topic_subscription_name_);

  text_subscription_ = nh_->create_subscription<std_msgs::msg::String>(
      topic_subscription_name_, 10,
      std::bind(&SpeechAgentTTSNode::MessageCallback, this, std::placeholders::_1));

  processing_thread_ = std::thread(&SpeechAgentTTSNode::ProcessMessages, this);
  playback_thread_ = std::thread(&SpeechAgentTTSNode::PlaybackMessages, this);
}

SpeechAgentTTSNode::~SpeechAgentTTSNode() {
  StopPlayback();
  if (p_sa_tts_destroy_ && tts_handle_) {
    p_sa_tts_destroy_(tts_handle_);
    tts_handle_ = nullptr;
  }

  if (lib_handle_) {
    speech_agent_tts_deinit(lib_handle_);
    lib_handle_ = nullptr;
  }

  if (speaker_device_) {
    alsa_device_deinit(speaker_device_);
    alsa_device_free(speaker_device_);
    speaker_device_ = nullptr;
  }
}

int SpeechAgentTTSNode::TTSEngineInit() {
  std::string tros_distro
      = std::string(std::getenv("TROS_DISTRO")? std::getenv("TROS_DISTRO") : "");
  std::string speech_agent_resource = "/opt/tros/" + tros_distro + "/lib/speech_agent_tts";

  // 使用 speech_agent_bootstrap 替代原来的动态库加载和 sa_init
  lib_handle_ = speech_agent_tts_init(speech_agent_resource.c_str());
  if (!lib_handle_) {
    RCLCPP_ERROR(nh_->get_logger(), "speech_agent_tts_init failed");
    return -1;
  }
  RCLCPP_INFO(nh_->get_logger(), "tts init success");

  // 缓存所有函数指针，避免重复 LOAD_SYMBOL
  sa_tts_create_t p_sa_tts_create = (sa_tts_create_t)LOAD_SYMBOL(lib_handle_, "sa_tts_create");
  p_sa_tts_synthesize_ = (sa_tts_synthesize_t)LOAD_SYMBOL(lib_handle_, "sa_tts_synthesize");
  p_sa_tts_destroy_ = (sa_tts_destroy_t)LOAD_SYMBOL(lib_handle_, "sa_tts_destroy");
  if (!p_sa_tts_create || !p_sa_tts_synthesize_ || !p_sa_tts_destroy_) {
    RCLCPP_ERROR(nh_->get_logger(), "load tts symbol failed");
    return -1;
  }

  // sa_tts_create 是 session 级操作
  int ret = p_sa_tts_create(&tts_handle_, TtsDataCallback, this);
  if (ret) {
    RCLCPP_ERROR(nh_->get_logger(), "sa_tts_create failed:%d", ret);
    return -1;
  }
  RCLCPP_INFO(nh_->get_logger(), "sa_tts_create success");
  return 0;
}

void SpeechAgentTTSNode::MessageCallback(const std_msgs::msg::String::SharedPtr msg) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (message_queue_.size() >= kMaxMessageQueueSize) {
    // Discard the oldest message if the queue size exceeds the limit
    RCLCPP_WARN(nh_->get_logger(), "drop msg:[%s]", message_queue_.front()->data.c_str());
    message_queue_.pop();
  }
  message_queue_.push(msg);
  cv_.notify_one();
}

void SpeechAgentTTSNode::TtsDataCallback(const void* pcm_data, size_t pcm_len, int is_end, void* user_data) {
  SpeechAgentTTSNode* self = static_cast<SpeechAgentTTSNode*>(user_data);
  std::lock_guard<std::mutex> playback_lock(self->playback_mutex_);

  const size_t samples = (pcm_data != nullptr) ? pcm_len / sizeof(int16_t) : 0;
  if (samples > 0) {
    auto pcm = std::make_unique<int16_t[]>(samples);
    std::memcpy(pcm.get(), pcm_data, samples * sizeof(int16_t));
    if (self->playback_queue_.size() >= kMaxPlaybackQueueSize) {
      self->playback_queue_.pop();
    }
    self->playback_queue_.push(std::make_pair(std::move(pcm), samples));
  }
  if (is_end) {
    self->flush_pending_ = true;
    RCLCPP_INFO(self->nh_->get_logger(), "[TTS] synthesis complete, total");
  }
  self->cv_playback_.notify_one();
}

void SpeechAgentTTSNode::ProcessMessages() {
  if (!p_sa_tts_synthesize_) {
    RCLCPP_ERROR(nh_->get_logger(), "sa_tts_synthesize not loaded");
    return;
  }

  sa_tts_params tts_params;
  tts_params.vcn = voice_name_.c_str();
  tts_params.speed = voice_speed_;
  tts_params.pitch = voice_pitch_;
  tts_params.volume = voice_volume_;
  RCLCPP_INFO(nh_->get_logger(), "voice name[%s], speed[%d], pitch[%d], volume[%d]",
              tts_params.vcn, tts_params.speed, tts_params.pitch, tts_params.volume);
  while (rclcpp::ok()) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock,
             [this] { return !message_queue_.empty() || stop_playback_; });

    if (stop_playback_) {
      break;
    }

    while (!message_queue_.empty()) {
      auto message = message_queue_.front();
      message_queue_.pop();
      int ret = p_sa_tts_synthesize_(tts_handle_, message->data.c_str(), &tts_params);
      if (ret != SA_OK) {
        RCLCPP_ERROR(nh_->get_logger(), "Synthesis failed with error code:%d", ret);
      }
    }
  }
}

void SpeechAgentTTSNode::Fill8ch(std::vector<int16_t>& dst, const int16_t* mono, size_t frames) {
  size_t idx = 0;
  for (size_t f = 0; f < frames; f++) {
    std::fill_n(&dst[idx], kChannels, mono[f]);
    idx += kChannels;
  }
}

void SpeechAgentTTSNode::WritePeriod(const int16_t* buf, size_t frames) {
  size_t written = 0;
  int retries = 0;
  while (written < frames) {
    snd_pcm_sframes_t n = alsa_device_write(
        speaker_device_, const_cast<int16_t*>(buf + written * kChannels), frames - written);
    if ((n == -EPIPE || n == -EINTR) && retries++ < kMaxWriteRetries) {
      if (n == -EPIPE) {
        snd_pcm_prepare(speaker_device_->handle);
      }
      continue;
    }
    if (n <= 0) {
      RCLCPP_WARN(nh_->get_logger(), "alsa write err:%s",
                  n < 0 ? snd_strerror(n) : "no progress");
      return;
    }
    written += static_cast<size_t>(n);
    retries = 0;
  }
}

// S600 的 I2S DMA 要求每次写入的 period 长度必须 64 字节对齐：
void SpeechAgentTTSNode::PumpAccumulator(std::vector<int16_t>& buf_8ch) {
  const size_t period = speaker_device_->period_size;
  size_t pos = 0;
  while (acc_mono_.size() - pos >= period) {
    Fill8ch(buf_8ch, &acc_mono_[pos], period);
    WritePeriod(buf_8ch.data(), period);
    pos += period;
  }
  acc_mono_.erase(acc_mono_.begin(), acc_mono_.begin() + pos);
}

void SpeechAgentTTSNode::FlushTail(std::vector<int16_t>& buf_8ch) {
  if (acc_mono_.empty()) {
    return;
  }
  PumpAccumulator(buf_8ch);
  if (acc_mono_.empty()) {
    return;
  }
  const size_t period = speaker_device_->period_size;
  acc_mono_.resize(period, 0);
  Fill8ch(buf_8ch, acc_mono_.data(), period);
  WritePeriod(buf_8ch.data(), period);
  acc_mono_.clear();
}

void SpeechAgentTTSNode::PlaybackMessages() {
  const size_t period = speaker_device_->period_size;
  if (period == 0) {
    RCLCPP_ERROR(nh_->get_logger(), "invalid period_size, playback disabled");
    return;
  }
  snd_pcm_prepare(speaker_device_->handle);

  std::vector<int16_t> buf_8ch(period * kChannels);
  acc_mono_.clear();
  acc_mono_.reserve(period * 2);

  while (rclcpp::ok()) {
    std::unique_lock<std::mutex> lock(playback_mutex_);
    cv_playback_.wait(lock, [this] {
      return !playback_queue_.empty() || flush_pending_ || stop_playback_;
    });
    if (stop_playback_ && playback_queue_.empty() && !flush_pending_) {
      break;
    }

    std::vector<PcmChunk> pending;
    while (!playback_queue_.empty()) {
      pending.emplace_back(std::move(playback_queue_.front()));
      playback_queue_.pop();
    }
    const bool need_flush = flush_pending_;
    flush_pending_ = false;
    lock.unlock();

    for (auto& chunk : pending) {
      acc_mono_.insert(acc_mono_.end(),
                       chunk.first.get(), chunk.first.get() + chunk.second);
      chunk.first.reset();
      PumpAccumulator(buf_8ch);
    }
    if (need_flush) {
      FlushTail(buf_8ch);
    }
  }
  acc_mono_.clear();
  snd_pcm_drop(speaker_device_->handle);
}

void SpeechAgentTTSNode::StopPlayback() {
  if (!stop_playback_) {
    stop_playback_ = true;
    cv_.notify_one();
    cv_playback_.notify_one();
    if (processing_thread_.joinable()) {
      processing_thread_.join();
    }
    if (playback_thread_.joinable()) {
      playback_thread_.join();
    }
  }
}

}  // namespace speech_agent_tts