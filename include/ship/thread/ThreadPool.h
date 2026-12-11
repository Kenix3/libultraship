#pragma once

#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <stdint.h>
#include "ship/core/Component.h"

#define BS_THREAD_POOL_ENABLE_PRIORITY
#define BS_THREAD_POOL_ENABLE_PAUSE
#include <BS_thread_pool.hpp>

namespace Ship {

/**
 * @brief Component wrapper around a BS::thread_pool.
 *
 * ThreadPool manages a thread pool within the component system,
 * providing convenience methods for pausing and resuming pool execution.
 *
 * **Required Context children:** None — ThreadPool has no dependencies
 * on other components.
 *
 * Obtain the instance from `Context::GetChildren().GetFirst<ThreadPool>()`.
 */
class ThreadPool : public Component {
  public:
    /**
     * @brief Constructs a ThreadPool with the given number of worker threads.
     * @param threadCount The number of threads in the pool.
     */
    explicit ThreadPool(size_t threadCount);
    ~ThreadPool() override;

    /**
     * @brief Returns the underlying thread pool.
     * @return A shared pointer to the BS::thread_pool.
     */
    std::shared_ptr<BS::thread_pool> Get() const;

    /** @brief Pauses the thread pool, preventing it from picking up new tasks. */
    void Pause();

    /** @brief Unpauses the thread pool, allowing it to resume picking up tasks. */
    void Unpause();

  private:
    friend class ResourceManager;
    friend struct ThreadPoolSubmissionProbe;

    struct SubmissionQueue;
    using WorkerLauncher = std::future<void> (*)(std::function<void()>);
    void SubmitOffPool(std::function<void()> work);

    std::shared_ptr<BS::thread_pool> mThreadPool;
    const std::shared_ptr<SubmissionQueue> mSubmissions;
    WorkerLauncher mLaunchSubmissionWorker = nullptr;
};

} // namespace Ship
