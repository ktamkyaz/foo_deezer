#pragma once
#include "native_window.h"
#include <atomic>
#include <chrono>
#include <utility>

namespace foodeez {

// One prediction per playing track. The playback thread can claim the decoder
// while the worker is filling it, without holding the lock during I/O.
class GaplessBuffer {
public:
    using Clock = std::chrono::steady_clock;
    using Chunks = std::deque<audio_chunk_impl>;
    struct Task {
        int64_t id;
        std::string profile;
        Job job;
        std::atomic<bool> requested{false};
    private:
        friend class GaplessBuffer;
        enum State { Loading, Ready, Failed, Consumed } state = Loading;
        bool retry = false;
        Clock::time_point retry_at;
        pfc::event done;
        input_decoder::ptr decoder;
        Chunks chunks;
    };
    using Pending = std::shared_ptr<Task>;

    Pending begin(int64_t id, const std::string& profile, Clock::time_point now = Clock::now()) {
        Pending old;
        std::lock_guard lock(mutex_);
        const bool same = current_ && current_->id == id && current_->profile == profile;
        if (same && (current_->state != Task::Failed || current_->retry ||
            current_->requested || now < current_->retry_at)) return {};
        auto task = std::make_shared<Task>();
        task->id = id;
        task->profile = profile;
        task->retry = same;
        old = std::exchange(current_, task);
        stop(old);
        return task;
    }

    void cancel() {
        Pending old;
        std::lock_guard lock(mutex_);
        old = std::move(current_);
        stop(old);
    }

    void fail(const Pending& task, Clock::time_point now = Clock::now()) {
        std::lock_guard lock(mutex_);
        if (task != current_ || task->state != Task::Loading) return;
        task->state = Task::Failed;
        task->retry_at = now + std::chrono::seconds(3);
        task->done.set_state(true);
    }

    void publish(const Pending& task, input_decoder::ptr decoder, Chunks chunks) {
        if (!decoder.is_valid() || chunks.empty()) return fail(task);
        std::lock_guard lock(mutex_);
        if (task != current_ || task->state != Task::Loading) return;
        task->decoder = std::move(decoder);
        task->chunks = std::move(chunks);
        task->state = Task::Ready;
        task->done.set_state(true);
    }

    bool take(int64_t id, const std::string& profile, input_decoder::ptr& decoder,
              Chunks& chunks, abort_callback& aborter, double timeout = 2.0) {
        Pending task;
        {
            std::lock_guard lock(mutex_);
            task = current_;
            if (!task || task->id != id || task->profile != profile || task->requested.exchange(true)) return false;
        }
        try {
            aborter.waitForEvent(task->done, timeout);
            aborter.check();
        } catch (...) {
            task->requested = false;
            throw;
        }
        std::lock_guard lock(mutex_);
        if (task != current_) return false;
        const bool ready = task->state == Task::Ready;
        if (ready) {
            decoder = std::move(task->decoder);
            chunks = std::move(task->chunks);
        } else stop(task);
        // Suppress another prediction for this ID until the next track callback.
        task->state = Task::Consumed;
        return ready;
    }
private:
    static void stop(const Pending& task) {
        if (!task) return;
        task->job.aborter.set();
        task->done.set_state(true);
    }
    std::mutex mutex_;
    Pending current_;
};
} // namespace foodeez
