#include "ui/render/NeutralFrameSubmissionTracker.h"

#include <algorithm>

namespace gladius::ui::async_rendering
{
    NeutralFrameSubmissionTracker::~NeutralFrameSubmissionTracker()
    {
        try
        {
            (void) drain();
        }
        catch (...)
        {
        }
    }

    bool NeutralFrameSubmissionTracker::track(RenderTaskRequest task,
                                              std::unique_ptr<compute::IRenderSubmission> submission)
    {
        if (!submission || task.requestId == 0u ||
            std::any_of(m_submissions.begin(),
                        m_submissions.end(),
                        [requestId = task.requestId](TrackedSubmission const & tracked)
                        { return tracked.task.requestId == requestId; }))
        {
            return false;
        }

        m_submissions.push_back(
          TrackedSubmission{.task = task, .submission = std::move(submission), .submittedAt = std::chrono::steady_clock::now()});
        return true;
    }

    void NeutralFrameSubmissionTracker::requestCancellationForStale(RenderStamp const & currentStamp) noexcept
    {
        for (auto const & tracked : m_submissions)
        {
            bool const isInteractiveDisplayTask =
              tracked.task.type == RenderTaskType::RealtimeFullFrame ||
              tracked.task.type == RenderTaskType::LowResolutionPreview ||
              tracked.task.type == RenderTaskType::StreamingPreview;
            // A camera-only change does not invalidate an interactive physical submission. Dawn
            // cannot cancel a dispatch reliably after queue submission, and its completed image is
            // still useful as an intermediate frame while the replacement camera request waits.
            // Static/progressive work is never accepted with a camera-compatible mask, so cancel
            // it even when only the view epoch changed.
            if (!isInteractiveDisplayTask || !isCameraCompatible(tracked.task.stamp, currentStamp))
            {
                tracked.submission->requestCancellation();
            }
        }
    }

    void NeutralFrameSubmissionTracker::requestCancellationForAll() noexcept
    {
        for (auto const & tracked : m_submissions)
        {
            tracked.submission->requestCancellation();
        }
    }

    std::vector<NeutralFrameSubmissionResult> NeutralFrameSubmissionTracker::poll()
    {
        std::vector<NeutralFrameSubmissionResult> results;
                auto const retainedEnd = std::remove_if(
                    m_submissions.begin(),
                    m_submissions.end(),
                    [&results](TrackedSubmission & tracked)
                    {
                            tracked.submission->progress();
                            auto const status = tracked.submission->getStatus();
                            if (status == compute::RenderSubmissionStatus::Pending)
                            {
                                    return false;
                            }

                            if (status == compute::RenderSubmissionStatus::Succeeded)
                            {
                                    auto frame = tracked.submission->takeFrame();
                                    if (frame.has_value() && matchesTask(*frame, tracked.task))
                                    {
                                            auto const completedFrame = frame->firstRow == 0u && frame->endRow == frame->height;
                                            results.push_back(NeutralFrameSubmissionResult{
                                                .taskResult = makeTerminalResult(
                                                    tracked, RenderTaskStatus::Completed, true, completedFrame),
                                                .frame = std::move(frame)});
                                    }
                                    else
                                    {
                                            results.push_back(NeutralFrameSubmissionResult{
                                                .taskResult = makeTerminalResult(tracked, RenderTaskStatus::Failed, false, false),
                                                .errorMessage = "Backend frame did not match its render task"});
                                    }
                            }
                            else
                            {
                                    auto const taskStatus = status == compute::RenderSubmissionStatus::Cancelled
                                                                                         ? RenderTaskStatus::Cancelled
                                                                                         : RenderTaskStatus::Failed;
                                    results.push_back(NeutralFrameSubmissionResult{
                                        .taskResult = makeTerminalResult(tracked, taskStatus, false, false),
                                        .errorMessage = tracked.submission->getErrorMessage()});
                            }
                            return true;
                    });
        m_submissions.erase(retainedEnd, m_submissions.end());
        return results;
    }

    std::vector<NeutralFrameSubmissionResult> NeutralFrameSubmissionTracker::drain()
    {
        requestCancellationForAll();
        for (auto const & tracked : m_submissions)
        {
            tracked.submission->wait();
        }
        return poll();
    }

    bool NeutralFrameSubmissionTracker::hasInFlightSubmission(RenderStamp const & stamp) const noexcept
    {
        return std::any_of(m_submissions.begin(),
                           m_submissions.end(),
                           [stamp](TrackedSubmission const & tracked)
                           {
                               return matches(tracked.task.stamp,
                                              stamp,
                                              RenderStampMask::displayFrame());
                           });
    }

    bool NeutralFrameSubmissionTracker::empty() const noexcept
    {
        return m_submissions.empty();
    }

    bool NeutralFrameSubmissionTracker::matchesTask(compute::RenderFrame const & frame,
                                                    RenderTaskRequest const & task) noexcept
    {
        auto const expectedEndRow = task.startLine + task.lineCount;
        return frame.isValid() && frame.width == task.width && frame.height == task.height &&
               frame.firstRow == task.startLine && frame.endRow == expectedEndRow &&
               frame.freshness.sceneGeneration == task.stamp.sceneEpoch &&
               frame.freshness.viewGeneration == task.stamp.viewEpoch &&
               frame.freshness.parameterGeneration == task.stamp.parameterEpoch;
    }

    RenderTaskResult NeutralFrameSubmissionTracker::makeTerminalResult(
      TrackedSubmission const & tracked,
      RenderTaskStatus const status,
      bool const producedDisplayFrame,
      bool const completedFrame) noexcept
    {
        auto const elapsed = std::chrono::steady_clock::now() - tracked.submittedAt;
        auto const duration = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        // GPU timestamps are the only signal that separates device work from submission overhead,
        // so the adaptive chunk controller consumes them whenever the backend can provide them.
        auto const timing = tracked.submission->getFrameTiming();
        bool const gpuTimeAvailable = timing.has_value() && timing->gpuTimestampsAvailable;
        // The tier calibration needs a step count and a device duration that describe the same
        // work; the backend reports both only for a frame submitted with metrics collection on.
        auto const metrics = tracked.submission->getFrameMetrics();
        double const busyMs = timing.has_value()
                                ? compute::canonicalGpuBusyMs(timing->gpuPassMs,
                                                              timing->gpuTimestampsAvailable,
                                                              timing->submitToWorkDoneMs)
                                : 0.0;
        auto const busyNs = busyMs > 0.0
                              ? static_cast<std::uint64_t>(busyMs * 1'000'000.0)
                              : 0u;
        auto const marchSteps = metrics.has_value()
                                  ? static_cast<std::uint64_t>(metrics->totalSteps)
                                  : 0ull;
        return RenderTaskResult{.requestId = tracked.task.requestId,
                                .type = tracked.task.type,
                                .stamp = tracked.task.stamp,
                                .status = status,
                                .durationNs = static_cast<std::uint64_t>(duration),
                                .gpuDurationNs = gpuTimeAvailable
                                                  ? static_cast<std::uint64_t>(timing->gpuPassMs * 1'000'000.0)
                                                  : 0u,
                                .gpuTimeAvailable = gpuTimeAvailable,
                                .producedDisplayFrame = producedDisplayFrame,
                                .completedFrame = completedFrame,
                                .marchSteps = marchSteps,
                                .gpuBusyNs = busyNs,
                                .gpuBusyTimeAvailable = busyNs > 0u};
    }
}
