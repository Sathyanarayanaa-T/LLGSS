#include "core/pipeline_coordinator.hpp"

#include <utility>

namespace llgss::core {

void PipelineCoordinator::WakeSignal::Notify() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++epoch_;
    }
    cv_.notify_one();
}

uint64_t PipelineCoordinator::WakeSignal::CurrentEpoch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return epoch_;
}

void PipelineCoordinator::WakeSignal::Wait(std::stop_token st, uint64_t& last_epoch) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, st, [this, last_epoch]() { return epoch_ != last_epoch; });
    last_epoch = epoch_;
}

void PipelineCoordinator::WakeSignal::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    epoch_ = 0;
}

PipelineCoordinator::PipelineCoordinator(PipelineConfig config, PipelineDependencies deps)
    : config_(std::move(config)), deps_(std::move(deps)) {}

PipelineCoordinator::~PipelineCoordinator() {
    Stop();
}

bool PipelineCoordinator::Start() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_relaxed)) {
        return false;
    }

    if (deps_.video_capture == nullptr || deps_.video_encoder == nullptr) {
        return false;
    }

    const bool has_audio_capture = deps_.audio_capture != nullptr;
    const bool has_audio_encoder = deps_.audio_encoder != nullptr;
    if (has_audio_capture != has_audio_encoder) {
        return false;
    }

    if (!deps_.video_capture->Initialize(config_.display)) {
        return false;
    }
    if (!deps_.video_encoder->Initialize(config_.display.width, config_.display.height,
                                         config_.display.fps, config_.video_bitrate_kbps)) {
        deps_.video_capture->Stop();
        return false;
    }

    if (has_audio_capture) {
        if (!deps_.audio_capture->Initialize(config_.audio)) {
            deps_.video_capture->Stop();
            return false;
        }
        if (!deps_.audio_encoder->Initialize(config_.audio.sample_rate, config_.audio.channels,
                                             config_.audio_bitrate_kbps)) {
            deps_.audio_capture->Stop();
            deps_.video_capture->Stop();
            return false;
        }
    }

    ResetQueuesAndCounters();
    running_.store(true, std::memory_order_release);

    // Launch consumer threads before producers to minimize startup drops.
    dispatch_thread_ = std::jthread([this](std::stop_token st) { DispatchLoop(st); });
    video_encode_thread_ = std::jthread([this](std::stop_token st) { VideoEncodeLoop(st); });
    audio_thread_ = std::jthread([this](std::stop_token st) { AudioLoop(st); });
    video_capture_thread_ = std::jthread([this](std::stop_token st) { VideoCaptureLoop(st); });
    return true;
}

void PipelineCoordinator::Stop() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }

    // Request cooperative stop across all 4 threads first.
    if (video_capture_thread_.joinable()) {
        video_capture_thread_.request_stop();
    }
    if (audio_thread_.joinable()) {
        audio_thread_.request_stop();
    }
    if (video_encode_thread_.joinable()) {
        video_encode_thread_.request_stop();
    }
    if (dispatch_thread_.joinable()) {
        dispatch_thread_.request_stop();
    }

    // Unblock potentially waiting capture adapters.
    if (deps_.video_capture != nullptr) {
        deps_.video_capture->Stop();
    }
    if (deps_.audio_capture != nullptr) {
        deps_.audio_capture->Stop();
    }

    // Join producers before consumers, keeping strict teardown order.
    if (video_capture_thread_.joinable()) {
        video_capture_thread_.join();
    }
    if (audio_thread_.joinable()) {
        audio_thread_.join();
    }
    if (video_encode_thread_.joinable()) {
        video_encode_thread_.join();
    }
    if (dispatch_thread_.joinable()) {
        dispatch_thread_.join();
    }

    running_.store(false, std::memory_order_release);
}

void PipelineCoordinator::RequestKeyframe() noexcept {
    keyframe_requested_.store(true, std::memory_order_release);
    keyframes_requested_.fetch_add(1, std::memory_order_relaxed);
}

PipelineStatsSnapshot PipelineCoordinator::Stats() const noexcept {
    return PipelineStatsSnapshot{
        .video_frames_captured = video_frames_captured_.load(std::memory_order_acquire),
        .video_frames_dropped = video_capture_queue_.dropped_count(),
        .video_packets_encoded = video_packets_encoded_.load(std::memory_order_acquire),
        .video_packets_dropped = video_packet_queue_.dropped_count(),
        .video_packets_dispatched = video_packets_dispatched_.load(std::memory_order_acquire),
        .audio_frames_captured = audio_frames_captured_.load(std::memory_order_acquire),
        .audio_packets_encoded = audio_packets_encoded_.load(std::memory_order_acquire),
        .audio_packets_dropped = audio_packet_queue_.dropped_count(),
        .audio_packets_dispatched = audio_packets_dispatched_.load(std::memory_order_acquire),
        .keyframes_requested = keyframes_requested_.load(std::memory_order_acquire),
    };
}

void PipelineCoordinator::VideoCaptureLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        GpuFrame frame;
        if (!deps_.video_capture->AcquireFrame(frame, config_.capture_timeout_ms)) {
            continue;
        }
        video_frames_captured_.fetch_add(1, std::memory_order_release);
        video_capture_queue_.Push(std::move(frame));
        encode_signal_.Notify();
    }
}

void PipelineCoordinator::VideoEncodeLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        uint64_t seen_epoch = encode_signal_.CurrentEpoch();
        bool did_work = false;

        while (!st.stop_requested()) {
            auto maybe_frame = video_capture_queue_.Pop();
            if (!maybe_frame.has_value()) {
                break;
            }
            did_work = true;

            if (keyframe_requested_.exchange(false, std::memory_order_acq_rel)) {
                deps_.video_encoder->RequestKeyframe();
            }

            EncodedPacket pkt;
            if (deps_.video_encoder->Encode(*maybe_frame, pkt)) {
                video_packets_encoded_.fetch_add(1, std::memory_order_release);
                video_packet_queue_.Push(std::move(pkt));
                dispatch_signal_.Notify();
            }
            // maybe_frame goes out of scope here, automatically running its RAII deleter.
        }

        if (!did_work && !st.stop_requested()) {
            encode_signal_.Wait(st, seen_epoch);
        }
    }
}

void PipelineCoordinator::AudioLoop(std::stop_token st) {
    if (deps_.audio_capture == nullptr || deps_.audio_encoder == nullptr) {
        // Keep the 4th thread alive cleanly as an idle seam until stop_token fires.
        uint64_t seen_epoch = 0;
        WakeSignal idle_signal;
        while (!st.stop_requested()) {
            idle_signal.Wait(st, seen_epoch);
        }
        return;
    }

    while (!st.stop_requested()) {
        AudioFrame frame;
        if (!deps_.audio_capture->AcquireFrame(frame, config_.capture_timeout_ms)) {
            continue;
        }
        audio_frames_captured_.fetch_add(1, std::memory_order_release);

        EncodedAudioPacket pkt;
        if (deps_.audio_encoder->Encode(frame, pkt)) {
            audio_packets_encoded_.fetch_add(1, std::memory_order_release);
            audio_packet_queue_.Push(std::move(pkt));
            dispatch_signal_.Notify();
        }
    }
}

void PipelineCoordinator::DispatchLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        uint64_t seen_epoch = dispatch_signal_.CurrentEpoch();
        bool did_work = false;

        while (!st.stop_requested()) {
            bool any_popped = false;

            if (auto video_pkt = video_packet_queue_.Pop(); video_pkt.has_value()) {
                any_popped = true;
                did_work = true;
                if (deps_.on_video_packet) {
                    deps_.on_video_packet(std::move(*video_pkt));
                }
                video_packets_dispatched_.fetch_add(1, std::memory_order_release);
            }

            if (auto audio_pkt = audio_packet_queue_.Pop(); audio_pkt.has_value()) {
                any_popped = true;
                did_work = true;
                if (deps_.on_audio_packet) {
                    deps_.on_audio_packet(std::move(*audio_pkt));
                }
                audio_packets_dispatched_.fetch_add(1, std::memory_order_release);
            }

            if (!any_popped) {
                break;
            }
        }

        if (!did_work && !st.stop_requested()) {
            dispatch_signal_.Wait(st, seen_epoch);
        }
    }
}

void PipelineCoordinator::ResetQueuesAndCounters() {
    video_capture_queue_.Reset();
    video_packet_queue_.Reset();
    audio_packet_queue_.Reset();
    encode_signal_.Reset();
    dispatch_signal_.Reset();

    keyframe_requested_.store(false, std::memory_order_release);
    video_frames_captured_.store(0, std::memory_order_release);
    video_packets_encoded_.store(0, std::memory_order_release);
    video_packets_dispatched_.store(0, std::memory_order_release);
    audio_frames_captured_.store(0, std::memory_order_release);
    audio_packets_encoded_.store(0, std::memory_order_release);
    audio_packets_dispatched_.store(0, std::memory_order_release);
    keyframes_requested_.store(0, std::memory_order_release);
}

} // namespace llgss::core
