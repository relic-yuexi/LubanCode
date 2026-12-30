#include "app/btw_runner.hpp"

#include <chrono>
#include <sstream>
#include <utility>

#include "accounting/purpose.hpp"
#include "agent/sample_model.hpp"
#include "cli/format_utils.hpp"
#include "runtime/trajectory_session.hpp"

namespace lubancode::app {

namespace {

constexpr auto kShutdownGrace = std::chrono::milliseconds(500);

std::string FirstLinePreview(const std::string& text, std::size_t max_bytes = 96) {
    std::size_t end = text.find_first_of("\r\n");
    std::string line = end == std::string::npos ? text : text.substr(0, end);
    if (line.size() > max_bytes) {
        // UTF-8 安全截断:不在续字节(10xxxxxx)处落刀。
        std::size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        line.resize(cut);
        line += "...";
    } else if (end != std::string::npos) {
        line += " ...";
    }
    return line;
}

}  // namespace

BtwRunner::~BtwRunner() {
    std::shared_ptr<Shared> active;
    std::thread worker_to_stop;
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        active = shared_;
        if (active != nullptr) {
            active->cancel.store(true, std::memory_order_release);
        }
        if (worker_.joinable()) {
            worker_to_stop = std::move(worker_);
        }
    }
    if (!worker_to_stop.joinable()) {
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + kShutdownGrace;
    while (active != nullptr && std::chrono::steady_clock::now() < deadline &&
           !active->done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (active != nullptr && active->done.load(std::memory_order_acquire)) {
        worker_to_stop.join();
    } else {
        worker_to_stop.detach();
    }
}

void BtwRunner::ReapCompletedWorkerLocked() {
    if (shared_ != nullptr && shared_->done.load(std::memory_order_acquire)) {
        if (worker_.joinable()) {
            worker_.join();
        }
    }
}

std::expected<std::string, std::string> BtwRunner::Start(Inputs&& inputs) {
    if (inputs.question.empty()) {
        return std::unexpected("btw.empty_question");
    }
    if (inputs.backend == nullptr || inputs.model.empty()) {
        return std::unexpected("btw.no_backend");
    }

    std::lock_guard<std::mutex> lock(control_mutex_);
    ReapCompletedWorkerLocked();
    if (shared_ != nullptr && !shared_->done.load(std::memory_order_acquire)) {
        return std::unexpected("btw.busy");
    }
    if (worker_.joinable()) {
        worker_.join();
    }

    const std::string btw_id = "btw-" + std::to_string(++next_id_);
    auto shared = std::make_shared<Shared>();
    shared->btw_id = btw_id;

    std::unique_ptr<agent::LoopBoundaryRecorder> bypass;
    try {
        if (inputs.trajectory != nullptr) {
            runtime::TrajectoryTurnBridge::Identity identity{
                inputs.provider, inputs.trajectory_wire, "host"};
            bypass = inputs.trajectory->NewLeasedBypassRecorder(
                std::move(identity), accounting::RequestPurpose::SideQuestion);
        }
    } catch (...) {
        return std::unexpected("btw.recorder_bind_failed");
    }

    agent::SampleRequest sample_req;
    sample_req.model = inputs.model;
    sample_req.max_tokens = inputs.max_tokens;
    sample_req.wire_base = std::move(inputs.wire_request);
    sample_req.wire_base->model = inputs.model;

    auto worker_fn = [shared,
                      btw_id,
                      question = std::move(inputs.question),
                      model = std::move(inputs.model),
                      backend = std::move(inputs.backend),
                      sample_req = std::move(sample_req),
                      bypass = std::move(bypass),
                      timeout_secs = inputs.timeout_secs,
                      generation = inputs.session_generation,
                      on_finished = std::move(inputs.on_finished)]() mutable noexcept {
        Outcome out;
        out.btw_id = btw_id;
        out.question = std::move(question);
        out.model = std::move(model);
        out.session_generation = generation;
        try {
            agent::SampleOptions sample_opts;
            sample_opts.cancel = &shared->cancel;
            sample_opts.timeout_secs = timeout_secs;
            sample_opts.cancel_source = agent::OutputCancelSource::UserInterrupt;
            sample_opts.boundary_recorder = bypass.get();
            sample_opts.purpose = accounting::RequestPurpose::SideQuestion;

            agent::SampleResult res = agent::SampleModel(*backend, sample_req, sample_opts);
            out.duration_ms = res.duration_ms;
            out.usage = res.usage;
            out.usage_reported = res.usage_reported;
            out.cache_hit = res.usage.cache_read_tokens > 0;
            out.answer = std::move(res.text);
            if (res.ok) {
                out.ok = true;
            } else if (res.error.kind == api::ErrorKind::Cancelled ||
                       shared->cancel.load(std::memory_order_acquire)) {
                out.cancelled = true;
                out.error_code = "btw.cancelled";
                out.error_message = res.error.message.empty() ? "已取消旁路问答" : res.error.message;
            } else {
                out.error_code = res.error.api_code.empty() ? "btw.api_error" : res.error.api_code;
                out.error_message = res.error.message;
            }
        } catch (const std::exception& e) {
            out.ok = false;
            out.error_code = "btw.exception";
            out.error_message = e.what();
        } catch (...) {
            out.ok = false;
            out.error_code = "btw.unknown_exception";
            out.error_message = "unknown exception during /btw sampling";
        }

        Outcome notify_copy = out;
        {
            std::lock_guard<std::mutex> rlock(shared->result_mutex);
            shared->outcome = std::move(out);
            shared->done.store(true, std::memory_order_release);
        }
        if (on_finished) {
            try {
                on_finished(notify_copy);
            } catch (...) {
            }
        }
    };

    try {
        worker_ = std::thread(std::move(worker_fn));
    } catch (...) {
        return std::unexpected("btw.thread_start_failed");
    }
    shared_ = std::move(shared);
    return btw_id;
}

std::optional<std::string> BtwRunner::RequestCancel() {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (shared_ == nullptr || shared_->done.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    shared_->cancel.store(true, std::memory_order_release);
    return shared_->btw_id;
}

bool BtwRunner::Busy() const {
    std::lock_guard<std::mutex> lock(control_mutex_);
    return shared_ != nullptr && !shared_->done.load(std::memory_order_acquire);
}

bool BtwRunner::Ready() const {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (shared_ == nullptr || !shared_->done.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> rlock(shared_->result_mutex);
    return shared_->outcome.has_value() && !shared_->consumed;
}

std::optional<BtwRunner::Outcome> BtwRunner::TakeFinished() {
    std::lock_guard<std::mutex> lock(control_mutex_);
    if (shared_ == nullptr || !shared_->done.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    ReapCompletedWorkerLocked();
    std::lock_guard<std::mutex> rlock(shared_->result_mutex);
    if (!shared_->outcome.has_value() || shared_->consumed) {
        return std::nullopt;
    }
    shared_->consumed = true;
    return *shared_->outcome;
}

std::string FormatBtwOutcomeBox(const BtwRunner::Outcome& outcome,
                                const lubancode::cli::Theme& theme) {
    std::ostringstream out;
    out << theme.stats << "╭─ [" << outcome.btw_id << " · 旁路顺带一问] " << theme.reset
        << FirstLinePreview(outcome.question) << "\n";
    if (outcome.ok) {
        std::istringstream lines(outcome.answer.empty() ? std::string("(空回复)") : outcome.answer);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            out << theme.stats << "│ " << theme.reset << line << "\n";
        }
    } else if (outcome.cancelled) {
        out << theme.stats << "│ [已取消] " << outcome.error_message << theme.reset << "\n";
    } else {
        out << theme.error << "│ [旁路提问失败] " << outcome.error_message << theme.reset << "\n";
    }
    out << theme.stats << "╰─ 未写入主对话历史";
    if (outcome.usage_reported) {
        const std::int64_t total_in =
            outcome.usage.input_tokens + outcome.usage.cache_read_tokens + outcome.usage.cache_creation_tokens;
        out << " · in " << cli::FormatTokenCount(static_cast<std::size_t>((std::max)(std::int64_t{0}, total_in)));
        if (outcome.usage.cache_read_tokens > 0) {
            out << " (cache " << cli::FormatTokenCount(static_cast<std::size_t>(outcome.usage.cache_read_tokens))
                << ")";
        }
        out << " · out "
            << cli::FormatTokenCount(static_cast<std::size_t>((std::max)(std::int64_t{0}, outcome.usage.output_tokens)));
    }
    if (outcome.duration_ms > 0) {
        out << " · " << (outcome.duration_ms / 1000) << "." << ((outcome.duration_ms % 1000) / 100) << "s";
    }
    out << theme.reset << "\n";
    return out.str();
}

}  // namespace lubancode::app
