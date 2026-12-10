#include "ship/thread/ThreadPool.h"

#include "ship/thread/OffPoolFinalizer.h"

#include <chrono>
#include <condition_variable>
#include <future>
#include <list>
#include <mutex>
#include <queue>
#include <system_error>
#include <thread>
#include <spdlog/spdlog.h>

namespace Ship {
namespace {
thread_local bool sOnFinalizer = false;
using WorkerLauncher = std::future<void> (*)(std::function<void()>);

struct FinalizerScope {
    FinalizerScope() : Previous(sOnFinalizer) {
        sOnFinalizer = true;
    }

    ~FinalizerScope() {
        sOnFinalizer = Previous;
    }

    bool Previous;
};

std::future<void> LaunchWorker(std::function<void()> work) {
    return std::async(std::launch::async, std::move(work));
}

struct PoolRetirement {
    enum class Phase { Unpublished, Idle, Pending, Stop, Finished };

    std::mutex Mutex;
    std::condition_variable Ready;
    std::condition_variable Done;
    std::thread Worker;
    BS::thread_pool* PendingPool = nullptr;
    Phase State = Phase::Unpublished;
};

void RunPoolRetirement(const std::shared_ptr<PoolRetirement>& retirement) {
    const FinalizerScope finalizerScope;
    std::unique_lock lock(retirement->Mutex);
    retirement->Ready.wait(lock, [&retirement] {
        return retirement->State == PoolRetirement::Phase::Pending || retirement->State == PoolRetirement::Phase::Stop;
    });
    const bool handedOff = retirement->State == PoolRetirement::Phase::Pending;
    auto* pool = retirement->PendingPool;
    lock.unlock();
    delete pool;
    lock.lock();
    if (handedOff) {
        // No caller can join a lane selected by the last owner on a BS worker.
        // Detach only after native join and queued-payload destruction finish.
        retirement->Worker.detach();
    }
    retirement->State = PoolRetirement::Phase::Finished;
    retirement->Done.notify_all();
}

void DeletePool(const std::shared_ptr<PoolRetirement>& retirement, BS::thread_pool* pool) noexcept {
    if (BS::this_thread::get_pool() || sOnFinalizer) {
        const std::lock_guard lock(retirement->Mutex);
        retirement->PendingPool = pool;
        retirement->State = PoolRetirement::Phase::Pending;
        retirement->Ready.notify_one();
        return;
    }

    {
        // A queued capture can release another pool while this native
        // destructor runs. Route that nested deletion to its own lane instead
        // of building a synchronous cross-pool wait cycle.
        const FinalizerScope finalizerScope;
        delete pool;
    }
    std::unique_lock lock(retirement->Mutex);
    retirement->State = PoolRetirement::Phase::Stop;
    retirement->Ready.notify_one();
    retirement->Done.wait(lock, [&retirement] { return retirement->State == PoolRetirement::Phase::Finished; });
    auto worker = std::move(retirement->Worker);
    lock.unlock();
    worker.join();
}

class ExecutorFinalizer {
  public:
    ExecutorFinalizer() {
        // Retiring a pool can release the last owner of a logging component.
        // Initialize the registry before ordinary exit callbacks are added.
        spdlog::default_logger();
    }

    ~ExecutorFinalizer() = delete;

    void RunIndependently(std::function<void()> work, WorkerLauncher launch = LaunchWorker) {
        std::list<Worker> completed;
        std::list<Worker>::iterator slot;
        {
            const std::lock_guard lock(mMutex);
            for (auto it = mIndependentTasks.begin(); it != mIndependentTasks.end();) {
                if (it->Joined.valid() && it->Joined.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    completed.splice(completed.end(), mIndependentTasks, it++);
                } else {
                    ++it;
                }
            }
            slot = mIndependentTasks.emplace(mIndependentTasks.end());
        }

        std::future<void> worker;
        try {
            worker = launch([work = std::move(work)]() mutable {
                std::function<void()> action;
                action.swap(work);
                const FinalizerScope finalizerScope;
                action();
            });
        } catch (...) {
            const std::lock_guard lock(mMutex);
            mIndependentTasks.erase(slot);
            throw;
        }
        const std::lock_guard lock(mMutex);
        slot->Joined = std::move(worker);
    }

  private:
    struct Worker {
        std::future<void> Joined;
    };

    std::mutex mMutex;
    std::list<Worker> mIndependentTasks;
};

ExecutorFinalizer& Finalizer() {
    // Pool retirement can indirectly enqueue deferred disposal after ordinary
    // static teardown has begun. Keep the process coordinator and its worker
    // alive until the OS releases the process instead of exposing a destroyed
    // global to those late producers.
    static auto* finalizer = new ExecutorFinalizer();
    return *finalizer;
}

struct FinalizerAnchor {
    FinalizerAnchor() {
        // Initialize the immortal coordinator early enough that spdlog's
        // registry remains available to ordinary registered exit callbacks.
        (void)Finalizer();
    }
};

#if defined(_MSC_VER)
#pragma init_seg(lib)
#elif defined(__ELF__) && defined(__GNUC__)
__attribute__((init_priority(101)))
#endif
FinalizerAnchor sFinalizerAnchor;

std::shared_ptr<BS::thread_pool> CreatePool(size_t threadCount) {
    auto retirement = std::make_shared<PoolRetirement>();
    auto* pool = new BS::thread_pool(threadCount);
    try {
        retirement->Worker = std::thread(RunPoolRetirement, retirement);
    } catch (...) {
        delete pool;
        throw;
    }
    {
        const std::lock_guard lock(retirement->Mutex);
        retirement->State = PoolRetirement::Phase::Idle;
    }
    return std::shared_ptr<BS::thread_pool>(
        pool, [retirement](BS::thread_pool* pool) noexcept { DeletePool(retirement, pool); });
}
} // namespace

namespace Detail {
void RunOffPoolWorker(std::function<void()> work) {
    Finalizer().RunIndependently(std::move(work));
}

bool IsOffPoolFinalizerThread() {
    return sOnFinalizer;
}
} // namespace Detail

// Each BS executor gets at most one insertion worker. Its only jobs are to
// publish already-registered tickets. Other pools and input disposal can keep
// progressing while this worker waits for its own BS mutex.
struct ThreadPool::SubmissionQueue {
    void Stop() {
        decltype(Jobs) abandoned;
        {
            const std::lock_guard lock(Mutex);
            Stopping = true;
            abandoned.splice(abandoned.end(), Jobs);
        }
        Ready.notify_one();
    }

    void Run() {
        std::unique_lock lock(Mutex);
        for (;;) {
            Ready.wait(lock, [this] { return Stopping || !Jobs.empty(); });
            if (Stopping) {
                return;
            }
            auto work = std::move(Jobs.front());
            Jobs.pop_front();
            lock.unlock();
            try {
                work();
            } catch (...) {
                // A failed BS insertion drops its weak ticket and cancels it.
            }
            work = {};
            lock.lock();
        }
    }

    std::once_flag Start;
    std::mutex Mutex;
    std::condition_variable Ready;
    bool Stopping = false;
    std::list<std::function<void()>> Jobs;
};

ThreadPool::ThreadPool(size_t threadCount)
    : Component("ThreadPool"), mThreadPool(CreatePool(threadCount)), mSubmissions(std::make_shared<SubmissionQueue>()) {
    MarkInitialized();
}

ThreadPool::~ThreadPool() {
    mSubmissions->Stop();
}

void ThreadPool::SubmitOffPool(std::function<void()> work) {
    auto queue = mSubmissions;
    try {
        std::call_once(queue->Start, [&] {
            auto launch = mLaunchSubmissionWorker ? mLaunchSubmissionWorker : LaunchWorker;
            Finalizer().RunIndependently([queue] { queue->Run(); }, launch);
        });
    } catch (const std::system_error&) {
        // Launch never owned the request. Dropping the caller's ticket here
        // cancels the future and schedules disposal with no queue lock held.
        return;
    }
    const std::lock_guard lock(queue->Mutex);
    if (queue->Stopping) {
        return;
    }
    queue->Jobs.emplace_back();
    queue->Jobs.back().swap(work);
    queue->Ready.notify_one();
}

std::shared_ptr<BS::thread_pool> ThreadPool::Get() const {
    return mThreadPool;
}

void ThreadPool::Pause() {
    mThreadPool->pause();
}

void ThreadPool::Unpause() {
    mThreadPool->unpause();
}

} // namespace Ship
